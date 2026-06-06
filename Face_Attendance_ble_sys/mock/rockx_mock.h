/**
 * @file rockx_mock.h
 * @brief ROCKX SDK 硬件接口模拟层
 *
 * 本文件提供 ROCKX SDK 的模拟实现，用于在没有真实 RV1126 硬件的环境中
 * 进行逻辑开发和调试。真实 SDK 集成时只需：
 *   1. 移除 USE_MOCK_ROCKX 宏定义
 *   2. 包含真实 SDK 头文件：#include <rockx/rockx.h>
 *   3. 链接 librockx.so
 *
 * 真实 ROCKX SDK 头文件路径（RV1126 SDK）：
 *   /opt/rv1126-sdk/external/rockx/include/rockx/rockx.h
 *
 * 真实 API 文档参考：
 *   https://github.com/rockchip-linux/rockx
 */

#pragma once

#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <vector>

// =============================================================================
// ROCKX 错误码定义
// 真实 SDK 中定义于 rockx/rockx.h
// =============================================================================
typedef enum {
    ROCKX_SUCCESS           = 0,   // 成功
    ROCKX_ERROR_FAIL        = -1,  // 通用错误
    ROCKX_ERROR_INVALID_ARG = -2,  // 非法参数
    ROCKX_ERROR_NOMEM       = -3,  // 内存不足
} rockx_ret_t;

// =============================================================================
// ROCKX 模型类型枚举
// 真实 SDK：ROCKX_MODULE_FACE_DETECTION_V3_LARGE 等
// =============================================================================
typedef enum {
    ROCKX_MODULE_FACE_DETECTION    = 0,  // 人脸检测模型
    ROCKX_MODULE_FACE_LANDMARK_5   = 1,  // 人脸5点关键点检测
    ROCKX_MODULE_FACE_RECOGNITION  = 2,  // 人脸特征提取（512维）
} rockx_module_t;

// =============================================================================
// ROCKX 句柄（真实 SDK 中为不透明指针）
// =============================================================================
typedef void* rockx_handle_t;

// =============================================================================
// 图像数据结构
// 真实 SDK 中包含 image_format（NV12/RGB/BGR等）、宽高、数据指针
// =============================================================================
typedef struct {
    uint8_t*    data;          // 图像数据指针（BGR/NV12）
    int         width;         // 图像宽度（像素）
    int         height;        // 图像高度（像素）
    int         channels;      // 通道数
    int         pixel_format;  // 像素格式：0=BGR, 1=NV12, 2=RGB
} rockx_image_t;

// =============================================================================
// 人脸检测结果：包含检测框和置信度
// 真实 SDK：rockx_object_t / rockx_face_t
// =============================================================================
typedef struct {
    int   left;       // 检测框左边界（像素）
    int   top;        // 检测框上边界
    int   right;      // 检测框右边界
    int   bottom;     // 检测框下边界
    float score;      // 检测置信度 [0.0, 1.0]
    int   id;         // 目标追踪ID（连续帧场景）
} rockx_face_t;

// =============================================================================
// 人脸检测结果数组
// 真实 SDK：rockx_object_array_t
// =============================================================================
#define ROCKX_MAX_FACE_COUNT 32
typedef struct {
    int           count;                       // 检测到的人脸数量
    rockx_face_t  faces[ROCKX_MAX_FACE_COUNT]; // 人脸检测结果数组
} rockx_face_array_t;

// =============================================================================
// 人脸关键点（5点：左眼、右眼、鼻尖、左嘴角、右嘴角）
// 真实 SDK：rockx_face_landmark_t
// =============================================================================
typedef struct {
    float x[5];  // 关键点 x 坐标
    float y[5];  // 关键点 y 坐标
} rockx_face_landmark_t;

// =============================================================================
// 人脸特征向量（512维浮点数组）
// 真实 SDK 中特征维度由模型决定，RV1126 ROCKX 人脸识别模型输出 512 维
// =============================================================================
#define ROCKX_FACE_FEATURE_DIM 512
typedef struct {
    float values[ROCKX_FACE_FEATURE_DIM];  // 特征向量
} rockx_face_feature_t;

// =============================================================================
// 模拟 API 实现
// =============================================================================

#ifdef USE_MOCK_ROCKX

/**
 * @brief 初始化 ROCKX 模型
 *
 * 真实 API：rockx_ret_t rockx_create(rockx_handle_t *handle,
 *               rockx_module_t module, void *config, size_t config_size);
 *
 * 在 RV1126 上调用此接口会：
 *   1. 加载 NPU 驱动（/dev/rknpu）
 *   2. 将模型文件（.rknn）上传到 NPU 内存
 *   3. 分配 NPU 推理上下文
 *
 * @param handle   输出句柄，后续所有 API 使用此句柄
 * @param module   要加载的模型类型
 * @param config   模型配置（模型文件路径等），NULL 使用默认
 * @param config_size 配置结构体大小
 * @return ROCKX_SUCCESS 或错误码
 */
static inline rockx_ret_t rockx_create(rockx_handle_t* handle,
                                        rockx_module_t  module,
                                        void*           config,
                                        size_t          config_size) {
    (void)module; (void)config; (void)config_size;
    // 模拟：分配一个非空句柄
    *handle = malloc(1);
    printf("[MOCK ROCKX] rockx_create: module=%d, handle=%p\n", module, *handle);
    return ROCKX_SUCCESS;
}

/**
 * @brief 执行人脸检测
 *
 * 真实 API：rockx_ret_t rockx_face_detect(rockx_handle_t handle,
 *               rockx_image_t *image, rockx_object_array_t *array,
 *               rockx_async_callback *callback);
 *
 * RV1126 NPU 调用：
 *   - 图像预处理（resize/normalize）在 RKNPU 驱动中完成
 *   - 检测模型运行于 NPU，延迟约 8-15ms（1080P 输入）
 *   - 支持 NV12 格式直接输入，避免 CPU 格式转换
 *
 * @param handle  由 rockx_create 返回的句柄
 * @param image   输入图像（BGR 或 NV12 格式）
 * @param result  输出检测结果数组
 * @return ROCKX_SUCCESS 或错误码
 */
static inline rockx_ret_t rockx_face_detect(rockx_handle_t    handle,
                                              rockx_image_t*    image,
                                              rockx_face_array_t* result) {
    (void)handle; (void)image;
    // 模拟：随机生成 1 个人脸检测框
    result->count = 1;
    result->faces[0].left   = 100;
    result->faces[0].top    = 80;
    result->faces[0].right  = 220;
    result->faces[0].bottom = 240;
    result->faces[0].score  = 0.97f;
    result->faces[0].id     = 1;
    return ROCKX_SUCCESS;
}

/**
 * @brief 提取人脸区域的5点关键点（用于对齐）
 *
 * 真实 API：rockx_ret_t rockx_face_landmark5(rockx_handle_t handle,
 *               rockx_image_t *image, rockx_face_t *face,
 *               rockx_face_landmark_t *landmark);
 *
 * 关键点顺序：左眼中心 → 右眼中心 → 鼻尖 → 左嘴角 → 右嘴角
 * 用于人脸对齐（仿射变换），提升特征提取精度约 15%
 *
 * @param handle    ROCKX 句柄
 * @param image     原始输入图像
 * @param face      人脸检测框（来自 rockx_face_detect 结果）
 * @param landmark  输出5点关键点坐标
 */
static inline rockx_ret_t rockx_face_landmark5(rockx_handle_t      handle,
                                                 rockx_image_t*      image,
                                                 rockx_face_t*       face,
                                                 rockx_face_landmark_t* landmark) {
    (void)handle; (void)image; (void)face;
    // 模拟：在检测框内设置固定关键点
    float cx = (face->left + face->right) / 2.0f;
    float cy = (face->top  + face->bottom) / 2.0f;
    landmark->x[0] = cx - 20; landmark->y[0] = cy - 15; // 左眼
    landmark->x[1] = cx + 20; landmark->y[1] = cy - 15; // 右眼
    landmark->x[2] = cx;      landmark->y[2] = cy;       // 鼻尖
    landmark->x[3] = cx - 15; landmark->y[3] = cy + 20; // 左嘴角
    landmark->x[4] = cx + 15; landmark->y[4] = cy + 20; // 右嘴角
    return ROCKX_SUCCESS;
}

/**
 * @brief 提取人脸特征向量（512维）
 *
 * 真实 API：rockx_ret_t rockx_face_feature_get(rockx_handle_t handle,
 *               rockx_image_t *aligned_image,
 *               rockx_face_feature_t *feature);
 *
 * 说明：
 *   - 输入为经过关键点对齐后的 112x112 人脸图像
 *   - NPU 运行 MobileFaceNet 或 ArcFace 模型，输出 512 维特征向量
 *   - 特征向量已归一化（L2 norm = 1.0），可直接用余弦相似度比对
 *   - RV1126 NPU 推理延迟约 5-10ms
 *
 * @param handle   ROCKX 句柄
 * @param image    对齐后的人脸图像（112x112 BGR）
 * @param feature  输出 512 维特征向量（已归一化）
 */
static inline rockx_ret_t rockx_face_feature_get(rockx_handle_t      handle,
                                                   rockx_image_t*      image,
                                                   rockx_face_feature_t* feature) {
    (void)handle; (void)image;
    // 模拟：生成随机归一化特征向量
    float norm = 0.0f;
    for (int i = 0; i < ROCKX_FACE_FEATURE_DIM; i++) {
        feature->values[i] = (float)(rand() % 1000 - 500) / 500.0f;
        norm += feature->values[i] * feature->values[i];
    }
    norm = sqrtf(norm);
    // L2 归一化（确保余弦相似度计算正确）
    for (int i = 0; i < ROCKX_FACE_FEATURE_DIM; i++) {
        feature->values[i] /= norm;
    }
    return ROCKX_SUCCESS;
}

/**
 * @brief 释放 ROCKX 资源
 *
 * 真实 API：rockx_ret_t rockx_destroy(rockx_handle_t handle);
 * 作用：释放 NPU 推理上下文、卸载模型、归还 NPU 内存
 */
static inline rockx_ret_t rockx_destroy(rockx_handle_t handle) {
    if (handle) {
        free(handle);
        printf("[MOCK ROCKX] rockx_destroy: handle freed\n");
    }
    return ROCKX_SUCCESS;
}

#else
// 真实 SDK 时包含官方头文件
#include <rockx/rockx.h>
#endif // USE_MOCK_ROCKX
