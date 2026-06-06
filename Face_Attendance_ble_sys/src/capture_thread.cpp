/**
 * @file capture_thread.cpp
 * @brief 视频采集线程实现
 *
 * 采集策略：
 *   - 使用 OpenCV VideoCapture（V4L2 后端）读取摄像头帧
 *   - 每帧同时推送到 frameQueue（推理）和 vencQueue（编码）
 *   - 采用帧率限速（目标 TARGET_FPS），避免推理线程过载
 *   - 帧队列满时，SafeQueue 自动丢弃最旧帧（背压机制）
 *
 * RV1126 真实部署建议：
 *   使用 RK MPI VI（Video Input）接口代替 OpenCV VideoCapture：
 *   - RK_MPI_VI_GetChnFrame() 直接获取 DMA buffer（NV12 格式）
 *   - 零拷贝传递到 VENC（共享同一块物理内存）
 *   - V4L2 路径：/dev/video11（ISP 后端）或 /dev/video0（RAW）
 */

#include "capture_thread.h"
#include <opencv2/videoio.hpp>
#include <opencv2/imgproc.hpp>
#include <thread>
#include <chrono>
#include <cstdio>

// 全局退出标志（main.cpp 中定义）
std::atomic<bool> g_running{true};

// =============================================================================
// 构造函数
// =============================================================================

CaptureThread::CaptureThread(SafeQueue<FrameData>& frameQueue,
                              SafeQueue<FrameData>& vencQueue,
                              const char* devicePath)
    : m_frameQueue(frameQueue)
    , m_vencQueue(vencQueue)
    , m_devicePath(devicePath)
    , m_frameCount(0)
    , m_width(0)
    , m_height(0)
{
}

// =============================================================================
// 线程主函数
// =============================================================================

void CaptureThread::run() {
    printf("[Capture] 采集线程启动，设备: %s\n", m_devicePath.c_str());

    // -----------------------------------------------------------------
    // 打开摄像头
    // OpenCV 在 Linux 上默认使用 V4L2 后端（CAP_V4L2）
    //
    // RV1126 真实部署时，若使用 ISP 摄像头，需要：
    //   1. 先启动 ISP 服务：rkisp_demo --fps 30 &
    //   2. 使用设备节点 /dev/video11（ISP 输出口）
    //   3. 或使用 RK MPI VI 接口（性能更好）
    // -----------------------------------------------------------------
    cv::VideoCapture cap;

#ifdef USE_MOCK_ROCKX
    // 模拟模式：使用摄像头索引 0 或视频文件
    // 若系统没有摄像头，可改用：cap.open("test.mp4")
    cap.open(0, cv::CAP_V4L2);
    if (!cap.isOpened()) {
        // 摄像头不可用时，生成黑色测试帧继续运行
        printf("[Capture] 警告: 摄像头不可用，使用黑色测试帧\n");
    }
#else
    cap.open(m_devicePath, cv::CAP_V4L2);
#endif

    if (cap.isOpened()) {
        // 设置采集分辨率和帧率
        // V4L2 会尝试设置，实际分辨率可能不同（取决于摄像头支持）
        cap.set(cv::CAP_PROP_FRAME_WIDTH,  FRAME_WIDTH);
        cap.set(cv::CAP_PROP_FRAME_HEIGHT, FRAME_HEIGHT);
        cap.set(cv::CAP_PROP_FPS, TARGET_FPS);

        // 读取实际设置的参数
        m_width  = static_cast<int>(cap.get(cv::CAP_PROP_FRAME_WIDTH));
        m_height = static_cast<int>(cap.get(cv::CAP_PROP_FRAME_HEIGHT));
        double actualFps = cap.get(cv::CAP_PROP_FPS);

        printf("[Capture] 摄像头参数: %dx%d @ %.1ffps\n",
               m_width, m_height, actualFps);
    } else {
        // 使用默认分辨率（生成测试帧）
        m_width  = FRAME_WIDTH;
        m_height = FRAME_HEIGHT;
    }

    // 帧间隔时间（用于限速）
    // 例如 30fps → 帧间隔 33333 微秒
    const auto frameInterval = std::chrono::microseconds(1000000 / TARGET_FPS);

    auto lastFrameTime = std::chrono::steady_clock::now();

    // =================================================================
    // 采集主循环
    // =================================================================
    while (g_running.load()) {

        cv::Mat frame;
        bool grabbed = false;

        if (cap.isOpened()) {
            // -------------------------------------------------------
            // 读取一帧（OpenCV VideoCapture 内部使用 V4L2 异步采集）
            //
            // 真实 RV1126 优化（使用 RK MPI VI）：
            //   VIDEO_FRAME_INFO_S stFrameInfo;
            //   RK_MPI_VI_GetChnFrame(viChn, &stFrameInfo, timeout_ms);
            //   // stFrameInfo.stVFrame.pVirAddr[0] 为 Y 平面地址（NV12）
            //   // 直接传给 VENC 无需拷贝（共享 DMA buffer）
            // -------------------------------------------------------
            grabbed = cap.read(frame);
        } else {
            // 模拟帧：生成渐变色测试图像
            frame = cv::Mat(m_height, m_width, CV_8UC3,
                            cv::Scalar(
                                (m_frameCount * 3) % 255,
                                (m_frameCount * 5) % 255,
                                (m_frameCount * 7) % 255
                            ));
            grabbed = true;
        }

        if (!grabbed || frame.empty()) {
            fprintf(stderr, "[Capture] 读帧失败，重试...\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        // 获取当前时间戳（微秒）
        int64_t ts = getCurrentTimestampUs();

        // 构造帧数据
        // frame.clone() 确保数据所有权（V4L2 buffer 释放后数据仍有效）
        FrameData fd(frame, ts, static_cast<uint32_t>(m_frameCount));

        // -------------------------------------------------------
        // 推送到推理队列（frameQueue）
        // 推理线程从此队列取帧进行人脸检测 + 特征提取
        // SafeQueue 满时自动丢弃最旧帧，保持实时性
        // -------------------------------------------------------
        m_frameQueue.push(FrameData(frame, ts, static_cast<uint32_t>(m_frameCount)));

        // -------------------------------------------------------
        // 推送到编码队列（vencQueue）
        // VENC 线程从此队列取帧进行硬件 H.264 编码
        // 编码队列容量更大（VENC_QUEUE_MAX_SIZE=8），避免关键帧丢失
        // -------------------------------------------------------
        m_vencQueue.push(std::move(fd));

        m_frameCount++;

        // -------------------------------------------------------
        // 帧率限速：确保不超过 TARGET_FPS
        // 若采集过快（高速摄像头），则 sleep 补足帧间隔
        // -------------------------------------------------------
        auto now    = std::chrono::steady_clock::now();
        auto elapsed = now - lastFrameTime;
        if (elapsed < frameInterval) {
            std::this_thread::sleep_for(frameInterval - elapsed);
        }
        lastFrameTime = std::chrono::steady_clock::now();

        // 每 300 帧打印一次统计信息（约每 10 秒）
        if (m_frameCount % 300 == 0) {
            printf("[Capture] 已采集 %lu 帧，帧丢弃率: %.1f%%\n",
                   (unsigned long)m_frameCount,
                   m_frameQueue.getDroppedCount() * 100.0 / m_frameCount);
        }
    }

    // 退出时通知下游队列关闭（让阻塞的 pop 返回 false）
    m_frameQueue.shutdown();
    m_vencQueue.shutdown();

    cap.release();
    printf("[Capture] 采集线程退出，共采集 %lu 帧\n",
           (unsigned long)m_frameCount);
}
