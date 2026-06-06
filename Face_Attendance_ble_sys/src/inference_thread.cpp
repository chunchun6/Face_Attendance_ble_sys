/**
 * @file inference_thread.cpp
 * @brief ROCKX 人脸推理线程实现
 *
 * 推理流水线（每帧处理步骤）：
 *   1. 从 frameQueue 取帧（阻塞等待）
 *   2. 构造 rockx_image_t（指向 cv::Mat 数据，无拷贝）
 *   3. rockx_face_detect()    → 获取人脸检测框列表
 *   4. 若无人脸，直接跳过本帧（不推送 inferQueue）
 *   5. rockx_face_landmark5() → 5 点关键点定位
 *   6. alignFace()            → 仿射变换对齐到 112x112
 *   7. rockx_face_feature_get() → 提取 512 维归一化特征
 *   8. 封装 InferResult 推送 inferQueue
 *
 * 多人脸场景：仅处理第一个检测框（置信度最高），
 * 生产环境可扩展为并行处理所有检测框。
 */

#include "inference_thread.h"
#include "rockx_mock.h"   // 模拟时包含此文件，真实 SDK 替换为 <rockx/rockx.h>
#include <opencv2/imgproc.hpp>
#include <cstdio>
#include <cstring>
#include <stdexcept>

// =============================================================================
// 构造函数：加载 ROCKX 模型
// =============================================================================

InferenceThread::InferenceThread(SafeQueue<FrameData>&   frameQueue,
                                  SafeQueue<InferResult>& inferQueue)
    : m_frameQueue(frameQueue)
    , m_inferQueue(inferQueue)
    , m_detectHandle(nullptr)
    , m_landmarkHandle(nullptr)
    , m_featureHandle(nullptr)
    , m_inferCount(0)
{
    // -----------------------------------------------------------------
    // 初始化人脸检测模型
    //
    // 真实 ROCKX SDK 中，rockx_create 第3个参数为模型配置：
    //   struct rockx_config config;
    //   config.path = "/opt/face_attendance/models/face_detection_v3.rknn";
    //   rockx_create(&m_detectHandle, ROCKX_MODULE_FACE_DETECTION,
    //                &config, sizeof(config));
    //
    // RV1126 NPU 启动时会加载 .rknn 模型文件到 NPU DDR 内存
    // 每个模型文件约 2-8MB
    // -----------------------------------------------------------------
    rockx_ret_t ret;

    ret = rockx_create(&m_detectHandle,
                        ROCKX_MODULE_FACE_DETECTION,
                        nullptr, 0);
    if (ret != ROCKX_SUCCESS) {
        throw std::runtime_error("[Infer] 人脸检测模型加载失败");
    }

    // -----------------------------------------------------------------
    // 初始化关键点检测模型
    // 真实路径示例：face_landmark5_v2.rknn
    // -----------------------------------------------------------------
    ret = rockx_create(&m_landmarkHandle,
                        ROCKX_MODULE_FACE_LANDMARK_5,
                        nullptr, 0);
    if (ret != ROCKX_SUCCESS) {
        rockx_destroy(m_detectHandle);
        throw std::runtime_error("[Infer] 关键点检测模型加载失败");
    }

    // -----------------------------------------------------------------
    // 初始化特征提取模型
    // 真实路径示例：face_recognition_arcface_v2.rknn（输出 512 维）
    // -----------------------------------------------------------------
    ret = rockx_create(&m_featureHandle,
                        ROCKX_MODULE_FACE_RECOGNITION,
                        nullptr, 0);
    if (ret != ROCKX_SUCCESS) {
        rockx_destroy(m_detectHandle);
        rockx_destroy(m_landmarkHandle);
        throw std::runtime_error("[Infer] 特征提取模型加载失败");
    }

    printf("[Infer] ROCKX 三个模型加载完成（检测/关键点/特征提取）\n");
}

// =============================================================================
// 析构函数：释放 NPU 资源
// =============================================================================

InferenceThread::~InferenceThread() {
    // rockx_destroy 释放 NPU 推理上下文和 DDR 内存
    if (m_featureHandle)  rockx_destroy(m_featureHandle);
    if (m_landmarkHandle) rockx_destroy(m_landmarkHandle);
    if (m_detectHandle)   rockx_destroy(m_detectHandle);
    printf("[Infer] ROCKX 资源已释放\n");
}

// =============================================================================
// 人脸对齐（仿射变换）
// =============================================================================

void InferenceThread::alignFace(const cv::Mat& srcImage,
                                  const float* lx, const float* ly,
                                  cv::Mat& aligned) {
    // -----------------------------------------------------------------
    // 人脸对齐原理：
    //   使用5个关键点（双眼、鼻尖、双嘴角）和对应的标准正脸模板点
    //   计算仿射变换矩阵，将原图中的人脸旋转/缩放/平移到标准位置。
    //
    //   标准模板（112x112 图像中的位置）：
    //     左眼:  (38.29, 51.69)
    //     右眼:  (73.53, 51.50)
    //     鼻尖:  (56.02, 71.74)
    //     左嘴:  (41.55, 92.37)
    //     右嘴:  (70.73, 92.20)
    //
    //   此标准来自 InsightFace/ArcFace 论文，是业界通用的对齐规范。
    //   对齐后的人脸图像作为特征提取模型的输入（112x112 BGR）
    // -----------------------------------------------------------------

    // 标准正脸5点模板坐标（相对于 112x112 输出图像）
    static const float dst_pts[5][2] = {
        {38.29f, 51.69f},   // 左眼中心
        {73.53f, 51.50f},   // 右眼中心
        {56.02f, 71.74f},   // 鼻尖
        {41.55f, 92.37f},   // 左嘴角
        {70.73f, 92.20f}    // 右嘴角
    };

    // 构造源点和目标点（OpenCV 仿射变换用 2D 点数组）
    std::vector<cv::Point2f> srcPts(5), dstPts(5);
    for (int i = 0; i < 5; i++) {
        srcPts[i] = cv::Point2f(lx[i], ly[i]);
        dstPts[i] = cv::Point2f(dst_pts[i][0], dst_pts[i][1]);
    }

    // 使用 RANSAC 估计仿射变换矩阵（对噪声关键点鲁棒）
    // cv::estimateAffinePartial2D 求最优的旋转+缩放+平移（4自由度）
    cv::Mat M = cv::estimateAffinePartial2D(srcPts, dstPts,
                                              cv::noArray(),
                                              cv::RANSAC);

    if (M.empty()) {
        // 变换矩阵求解失败（关键点误差过大），直接 resize
        cv::resize(srcImage, aligned, cv::Size(112, 112));
        return;
    }

    // 仿射变换：将原图人脸 warp 到 112x112 标准坐标系
    cv::warpAffine(srcImage, aligned, M, cv::Size(112, 112),
                   cv::INTER_LINEAR,
                   cv::BORDER_CONSTANT,
                   cv::Scalar(0, 0, 0));
}

// =============================================================================
// 线程主函数
// =============================================================================

void InferenceThread::run() {
    printf("[Infer] 推理线程启动\n");

    while (g_running.load()) {

        // -----------------------------------------------------------
        // 1. 从帧队列取帧（阻塞等待，超时 100ms 重试）
        // -----------------------------------------------------------
        FrameData fd;
        if (!m_frameQueue.popTimeout(fd, 100)) {
            continue;  // 超时或队列已关闭，继续检查 g_running
        }

        if (fd.frame.empty()) continue;

        // -----------------------------------------------------------
        // 2. 构造 rockx_image_t（BGR 格式）
        //
        // 真实 RV1126 优化：
        //   若摄像头输出 NV12，可直接设置 pixel_format=1（NV12）
        //   避免 BGR → NV12 的格式转换，节省约 2ms CPU 时间
        //   (pixel_format 0=BGR, 1=NV12, 2=RGB)
        // -----------------------------------------------------------
        rockx_image_t img;
        img.data         = fd.frame.data;
        img.width        = fd.frame.cols;
        img.height       = fd.frame.rows;
        img.channels     = fd.frame.channels();
        img.pixel_format = 0;  // BGR

        // -----------------------------------------------------------
        // 3. 人脸检测
        //
        // 真实 ROCKX API：
        //   rockx_face_detect(m_detectHandle, &img, &faceArray, nullptr)
        //
        // RV1126 NPU 执行此推理约需 8-15ms（FACE_DETECTION_V3_LARGE 模型）
        // 输入分辨率影响耗时（1080P > 720P > 480P）
        // 建议推理线程使用降采样图（如 640x480）以提升帧率
        // -----------------------------------------------------------
        rockx_face_array_t faceArray;
        memset(&faceArray, 0, sizeof(faceArray));

        rockx_ret_t ret = rockx_face_detect(m_detectHandle, &img, &faceArray);
        if (ret != ROCKX_SUCCESS) {
            fprintf(stderr, "[Infer] 人脸检测 API 失败: %d\n", ret);
            continue;
        }

        // 无人脸：丢弃本帧，不推入 inferQueue（减少后续无效比对）
        if (faceArray.count == 0) {
            continue;
        }

        // 取置信度最高的人脸（检测结果通常按置信度降序排列）
        rockx_face_t& bestFace = faceArray.faces[0];

        // -----------------------------------------------------------
        // 4. 关键点检测（5点）
        //
        // 真实 ROCKX API：
        //   rockx_face_landmark5(m_landmarkHandle, &img,
        //                        &bestFace, &landmark)
        //
        // 耗时约 3ms（NPU）
        // -----------------------------------------------------------
        rockx_face_landmark_t landmark;
        memset(&landmark, 0, sizeof(landmark));

        ret = rockx_face_landmark5(m_landmarkHandle, &img,
                                    &bestFace, &landmark);
        if (ret != ROCKX_SUCCESS) {
            fprintf(stderr, "[Infer] 关键点检测失败: %d\n", ret);
            continue;
        }

        // -----------------------------------------------------------
        // 5. 人脸对齐（CPU 仿射变换）
        // 使用5点关键点计算仿射矩阵，将人脸 warp 到标准112x112
        // -----------------------------------------------------------
        cv::Mat alignedFace;
        alignFace(fd.frame, landmark.x, landmark.y, alignedFace);

        // -----------------------------------------------------------
        // 6. 特征提取（512 维）
        //
        // 真实 ROCKX API：
        //   rockx_face_feature_get(m_featureHandle, &alignedImg, &feature)
        //
        // 输入为对齐后的 112x112 BGR 图像
        // NPU 推理耗时约 5-10ms（MobileFaceNet / ArcFace 模型）
        // 输出已 L2 归一化（模长 = 1.0）
        // -----------------------------------------------------------
        rockx_image_t alignedImg;
        alignedImg.data         = alignedFace.data;
        alignedImg.width        = 112;
        alignedImg.height       = 112;
        alignedImg.channels     = 3;
        alignedImg.pixel_format = 0;  // BGR

        rockx_face_feature_t feature;
        ret = rockx_face_feature_get(m_featureHandle, &alignedImg, &feature);
        if (ret != ROCKX_SUCCESS) {
            fprintf(stderr, "[Infer] 特征提取失败: %d\n", ret);
            continue;
        }

        // -----------------------------------------------------------
        // 7. 封装 InferResult，推入 inferQueue
        // -----------------------------------------------------------
        InferResult result;
        result.face_count = faceArray.count;
        result.det_score  = bestFace.score;
        result.bbox       = cv::Rect(bestFace.left, bestFace.top,
                                      bestFace.right  - bestFace.left,
                                      bestFace.bottom - bestFace.top);
        result.timestamp  = fd.timestamp;
        result.frame_id   = fd.frame_id;

        // 将 C 数组拷贝到 std::vector<float>
        result.feature.assign(feature.values,
                               feature.values + ROCKX_FACE_FEATURE_DIM);

        m_inferQueue.push(std::move(result));
        m_inferCount++;

        // 每 100 次推理打印统计信息
        if (m_inferCount % 100 == 0) {
            printf("[Infer] 已推理 %lu 帧，当前检测到 %d 张人脸\n",
                   (unsigned long)m_inferCount, faceArray.count);
        }
    }

    // 通知下游考勤线程退出
    m_inferQueue.shutdown();
    printf("[Infer] 推理线程退出，共推理 %lu 帧\n",
           (unsigned long)m_inferCount);
}
