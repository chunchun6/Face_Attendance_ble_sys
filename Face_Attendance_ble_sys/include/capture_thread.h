/**
 * @file capture_thread.h
 * @brief 视频采集线程声明
 *
 * 功能：
 *   - 使用 OpenCV VideoCapture 打开摄像头（/dev/video0）
 *   - 以 TARGET_FPS 帧率持续读取视频帧
 *   - 将帧推送到 frameQueue（供推理线程使用）
 *   - 将帧推送到 vencQueue（供 VENC 硬件编码使用）
 *
 * RV1126 硬件注意：
 *   在真实 RV1126 上，推荐使用 V4L2 直接采集 NV12 格式，
 *   通过 RK MPI VI（Video Input）接口可实现零拷贝到 VENC。
 *   OpenCV 方式（BGR）会增加一次格式转换，但便于调试。
 */

#pragma once

#include "common.h"
#include "safe_queue.h"
#include <memory>

/**
 * @brief 视频采集线程类
 *
 * 线程函数设计为成员方法，通过 std::thread 启动：
 *   CaptureThread cap(frameQueue, vencQueue);
 *   std::thread t(&CaptureThread::run, &cap);
 */
class CaptureThread {
public:
    /**
     * @brief 构造函数
     * @param frameQueue 帧队列（→推理线程）
     * @param vencQueue  编码队列（→VENC推流线程）
     * @param devicePath 摄像头设备路径，默认 CAMERA_DEVICE
     */
    CaptureThread(SafeQueue<FrameData>& frameQueue,
                  SafeQueue<FrameData>& vencQueue,
                  const char* devicePath = CAMERA_DEVICE);

    ~CaptureThread() = default;

    /**
     * @brief 线程主函数（由 std::thread 调用）
     *
     * 循环执行：
     *   1. 读取摄像头帧（cv::VideoCapture::read）
     *   2. 打时间戳，构造 FrameData
     *   3. 推送到 frameQueue 和 vencQueue
     *   4. 限速到 TARGET_FPS（sleep_for）
     *   5. 检查 g_running 退出条件
     *
     * RV1126 优化建议（真实部署时）：
     *   - 改用 RK MPI VI 接口直接获取 NV12 帧（零拷贝）
     *   - 使用 DMA buffer 传递，避免 CPU 拷贝
     */
    void run();

    /// 获取总采集帧数（统计用）
    uint64_t getFrameCount() const { return m_frameCount; }

    /// 获取打开的摄像头分辨率
    int getWidth()  const { return m_width;  }
    int getHeight() const { return m_height; }

private:
    SafeQueue<FrameData>& m_frameQueue;   ///< 推理帧队列引用
    SafeQueue<FrameData>& m_vencQueue;    ///< VENC编码队列引用
    std::string           m_devicePath;   ///< 摄像头设备路径
    uint64_t              m_frameCount;   ///< 已采集帧数
    int                   m_width;        ///< 实际采集宽度
    int                   m_height;       ///< 实际采集高度
};
