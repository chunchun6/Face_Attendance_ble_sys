/**
 * @file inference_thread.h
 * @brief ROCKX 人脸推理线程声明
 *
 * 功能：
 *   - 从 frameQueue 取出视频帧
 *   - 调用 ROCKX API 进行人脸检测 + 关键点检测 + 特征提取
 *   - 将推理结果推送到 inferQueue
 *
 * ROCKX 推理流水线（每帧执行顺序）：
 *   1. rockx_face_detect()    → 获取人脸检测框（NPU，~8ms）
 *   2. rockx_face_landmark5() → 获取5点关键点（NPU，~3ms）
 *   3. 人脸对齐（仿射变换）    → 生成112x112对齐人脸（CPU，~1ms）
 *   4. rockx_face_feature_get() → 提取512维特征（NPU，~5ms）
 *
 * RV1126 性能指标（1080P 输入，单人脸）：
 *   - NPU 总推理耗时约 16-20ms
 *   - CPU 仿射变换约 1-2ms
 *   - 合计约 17-22ms，支持约 45fps 实时推理
 */

#pragma once

#include "common.h"
#include "safe_queue.h"

/**
 * @brief 人脸推理线程类
 *
 * 内部持有三个 ROCKX 模型句柄：
 *   - m_detectHandle   : 人脸检测模型
 *   - m_landmarkHandle : 关键点检测模型
 *   - m_featureHandle  : 特征提取模型
 *
 * 每个模型独立加载，RV1126 NPU 支持多模型并发（最多 3 个上下文）。
 */
class InferenceThread {
public:
    /**
     * @brief 构造函数，初始化 ROCKX 模型
     * @param frameQueue 输入帧队列
     * @param inferQueue 输出推理结果队列
     * @throws std::runtime_error 若 ROCKX 模型加载失败
     */
    InferenceThread(SafeQueue<FrameData>&    frameQueue,
                    SafeQueue<InferResult>&  inferQueue);

    /**
     * @brief 析构函数，释放 ROCKX 模型资源
     * 调用 rockx_destroy() 释放 NPU 推理上下文
     */
    ~InferenceThread();

    /**
     * @brief 线程主函数
     *
     * 主循环：
     *   while(g_running)
     *     1. pop FrameData（阻塞等待）
     *     2. 转换为 rockx_image_t（BGR 格式）
     *     3. rockx_face_detect → 获取检测框
     *     4. 若 face_count == 0，跳过（不推送 inferQueue）
     *     5. rockx_face_landmark5 → 关键点
     *     6. alignFace → 对齐人脸
     *     7. rockx_face_feature_get → 特征向量
     *     8. 封装 InferResult，push inferQueue
     */
    void run();

private:
    /**
     * @brief 人脸对齐（仿射变换）
     *
     * 根据5个关键点，计算仿射变换矩阵，将原图中的人脸区域
     * warp 到标准112x112的正脸姿态。
     * 这一步显著提升特征提取的跨角度鲁棒性（约提升15%准确率）。
     *
     * @param srcImage   原始 BGR 图像
     * @param landmarks  5点关键点坐标
     * @param aligned    输出 112x112 对齐后的人脸图像
     */
    void alignFace(const cv::Mat& srcImage,
                   const float* lx, const float* ly,
                   cv::Mat& aligned);

    SafeQueue<FrameData>&   m_frameQueue;    ///< 输入帧队列
    SafeQueue<InferResult>& m_inferQueue;    ///< 输出结果队列

    // ROCKX 模型句柄（不透明指针，真实SDK中为 rockx_handle_t）
    void* m_detectHandle;    ///< 人脸检测模型句柄
    void* m_landmarkHandle;  ///< 关键点模型句柄
    void* m_featureHandle;   ///< 特征提取模型句柄

    uint64_t m_inferCount;   ///< 推理帧计数（统计用）
};
