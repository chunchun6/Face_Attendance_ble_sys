/**
 * @file venc_mock.h
 * @brief RV1126 VENC 硬件视频编码器接口模拟层
 *
 * 本文件模拟 Rockchip MPI（Media Process Interface）中的 VENC 编码器接口。
 * 真实 SDK 集成时：
 *   1. 移除 USE_MOCK_VENC 宏
 *   2. 包含真实 MPI 头文件：
 *      #include <rk_mpi_venc.h>
 *      #include <mpi_ctx.h>
 *   3. 链接 librkmpi.so
 *
 * 真实 RK MPI 头文件位置（RV1126 SDK）：
 *   /opt/rv1126-sdk/sysroot/usr/include/rkmedia/rk_mpi_venc.h
 *
 * RV1126 VENC 硬件特性：
 *   - 支持 H.264 / H.265 硬件编码
 *   - 最大分辨率：4K@30fps 或 1080P@60fps
 *   - 支持 NV12、NV16、YUYV 输入格式
 *   - 硬件编码延迟 < 5ms（相比软件编码降低 95%）
 *   - 支持 CBR/VBR/FIXQP 码率控制模式
 */

#pragma once

#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <vector>

// =============================================================================
// MPI 错误码
// 真实 SDK：RK_S32 类型，定义于 rk_type.h
// =============================================================================
#define RK_SUCCESS   0
#define RK_ERR_VENC_NOBUF   -1
#define RK_ERR_VENC_TIMEOUT -2

typedef int RK_S32;
typedef unsigned int RK_U32;

// =============================================================================
// 视频编码类型
// 真实 SDK：RK_CODEC_ID_E，定义于 rk_comm_codec.h
// =============================================================================
typedef enum {
    RK_VIDEO_ID_AVC  = 0,  // H.264
    RK_VIDEO_ID_HEVC = 1,  // H.265
    RK_VIDEO_ID_MJPG = 2,  // Motion JPEG
} RK_CODEC_ID_E;

// =============================================================================
// 图像像素格式
// 真实 SDK：IMAGE_TYPE_E
// =============================================================================
typedef enum {
    IMAGE_TYPE_NV12  = 0,  // YUV 4:2:0 Semi-Planar（摄像头常用格式）
    IMAGE_TYPE_NV16  = 1,  // YUV 4:2:2 Semi-Planar
    IMAGE_TYPE_BGR24 = 2,  // BGR 打包格式（OpenCV 默认）
    IMAGE_TYPE_YUYV  = 3,  // YUV 4:2:2 打包格式
} IMAGE_TYPE_E;

// =============================================================================
// CBR（固定码率）参数
// =============================================================================
typedef struct {
    RK_U32 u32Gop;         // GOP 长度（关键帧间隔），通常设为帧率的 2 倍
    RK_U32 u32BitRate;     // 目标码率（bps），如 2*1024*1024 = 2Mbps
    RK_U32 u32FrameRate;   // 帧率（fps）
    RK_U32 u32MaxBitRate;  // 最大码率上限
} VENC_H264_CBR_S;

// =============================================================================
// 编码通道属性
// 真实 SDK：VENC_CHN_ATTR_S，定义于 rk_comm_venc.h
// =============================================================================
typedef struct {
    RK_CODEC_ID_E  enType;       // 编码类型（H.264 / H.265）
    IMAGE_TYPE_E   enPixFmt;     // 输入图像格式
    RK_U32         u32Width;     // 编码宽度（像素）
    RK_U32         u32Height;    // 编码高度（像素）
    RK_U32         u32HorStride; // 水平步长（通常等于宽度，对齐到 16）
    RK_U32         u32VerStride; // 垂直步长（通常等于高度）
    VENC_H264_CBR_S stH264Cbr;  // CBR 参数
} VENC_CHN_ATTR_S;

// =============================================================================
// 输入帧（待编码的原始视频帧）
// 真实 SDK：VIDEO_FRAME_INFO_S，包含物理内存地址（DMA buffer）
// =============================================================================
typedef struct {
    uint8_t*    pVirAddr[3];  // 虚拟地址（Y/U/V 分量）
    // RK_U64   u64PhysAddr;  // 物理地址（DMA Buffer，硬件直接访问）
    RK_U32      u32Width;
    RK_U32      u32Height;
    IMAGE_TYPE_E enType;
    int64_t     s64PTS;       // 时间戳（微秒）
} VIDEO_FRAME_INFO_S;

// =============================================================================
// 编码输出码流包
// 真实 SDK：VENC_STREAM_S
// =============================================================================
#define VENC_MAX_PACK_INFO_NUM 8
typedef struct {
    uint8_t*  pu8Addr;      // 码流数据指针
    RK_U32    u32Len;       // 码流长度（字节）
    int64_t   s64PTS;       // 时间戳（微秒）
    int       bIDRFrame;    // 是否为 IDR（关键帧）：1=IDR, 0=P/B帧
} VENC_PACK_S;

typedef struct {
    VENC_PACK_S  pstPack[VENC_MAX_PACK_INFO_NUM]; // 码流包数组（一帧可能拆成多包）
    RK_U32       u32PackCount;                    // 有效包数量
} VENC_STREAM_S;

// =============================================================================
// 编码通道号类型
// =============================================================================
typedef int VENC_CHN;

// =============================================================================
// 模拟 API 实现
// =============================================================================

#ifdef USE_MOCK_VENC

// 模拟码流缓冲区（实际 SDK 使用 DMA 内存池）
static uint8_t  g_mock_venc_buf[512 * 1024] = {0};  // 512KB 模拟码流缓冲
static RK_U32   g_mock_frame_count = 0;
static int      g_mock_force_idr   = 0;

/**
 * @brief 创建并初始化 VENC 编码通道
 *
 * 真实 API：RK_S32 RK_MPI_VENC_CreateChn(VENC_CHN VencChn,
 *               const VENC_CHN_ATTR_S *pstAttr);
 *
 * 硬件操作：
 *   1. 向内核 VENC 驱动申请编码通道（/dev/rkvenc）
 *   2. 按分辨率和码率分配 DMA 内存池（输入/输出 buffer）
 *   3. 配置 H.264 编码参数（SPS/PPS 生成）
 *   4. 启动编码器硬件
 *
 * @param VencChn  通道号 [0, VENC_MAX_CHN_NUM-1]，通常最多 4 路并发
 * @param pstAttr  编码通道属性（分辨率、码率、格式等）
 * @return RK_SUCCESS 或错误码
 */
static inline RK_S32 RK_MPI_VENC_CreateChn(VENC_CHN VencChn,
                                              const VENC_CHN_ATTR_S* pstAttr) {
    printf("[MOCK VENC] RK_MPI_VENC_CreateChn: chn=%d, %dx%d, type=%d, bitrate=%u bps\n",
           VencChn, pstAttr->u32Width, pstAttr->u32Height,
           pstAttr->enType, pstAttr->stH264Cbr.u32BitRate);
    g_mock_frame_count = 0;
    g_mock_force_idr   = 0;
    return RK_SUCCESS;
}

/**
 * @brief 向 VENC 通道发送一帧待编码数据
 *
 * 真实 API：RK_S32 RK_MPI_VENC_SendFrame(VENC_CHN VencChn,
 *               const VIDEO_FRAME_INFO_S *pstFrame, RK_S32 s32MilliSec);
 *
 * 硬件操作：
 *   - 将帧数据地址（DMA buffer fd）传递给 VENC 硬件
 *   - 硬件通过 DMA 读取 NV12/BGR 数据，无需 CPU 拷贝（零拷贝）
 *   - NV12 格式可直接从摄像头 V4L2 buffer 传递，延迟最低
 *
 * @param VencChn     通道号
 * @param pstFrame    输入帧信息
 * @param s32MilliSec 超时毫秒数（-1=阻塞等待，0=立即返回）
 */
static inline RK_S32 RK_MPI_VENC_SendFrame(VENC_CHN VencChn,
                                              const VIDEO_FRAME_INFO_S* pstFrame,
                                              RK_S32 s32MilliSec) {
    (void)s32MilliSec;
    // 模拟：简单打印帧信息（实际硬件会将 DMA buffer 提交给 VENC IP）
    if (g_mock_frame_count % 30 == 0) {
        printf("[MOCK VENC] chn=%d, frame=%u, %dx%d, PTS=%.3fs\n",
               VencChn, g_mock_frame_count,
               pstFrame->u32Width, pstFrame->u32Height,
               pstFrame->s64PTS / 1000000.0);
    }
    return RK_SUCCESS;
}

/**
 * @brief 从 VENC 通道获取编码完成的码流
 *
 * 真实 API：RK_S32 RK_MPI_VENC_GetStream(VENC_CHN VencChn,
 *               VENC_STREAM_S *pstStream, RK_S32 s32MilliSec);
 *
 * 硬件操作：
 *   - 阻塞等待 VENC 硬件编码完成（通常 < 5ms）
 *   - 返回的码流数据在 DMA 输出 buffer 中（无需 CPU 拷贝）
 *   - 自动检测 IDR 帧（由 GOP 控制或强制 IDR 请求触发）
 *
 * @param VencChn     通道号
 * @param pstStream   输出码流（包含 H.264 NALU 数据）
 * @param s32MilliSec 超时毫秒数
 */
static inline RK_S32 RK_MPI_VENC_GetStream(VENC_CHN VencChn,
                                              VENC_STREAM_S* pstStream,
                                              RK_S32 s32MilliSec) {
    (void)VencChn; (void)s32MilliSec;

    // 模拟：生成伪 H.264 NALU 起始码 + 数据
    const uint8_t start_code[4] = {0x00, 0x00, 0x00, 0x01};

    // 判断是否为 IDR 帧（每隔 GOP=25 帧一次，或强制 IDR）
    int is_idr = (g_mock_frame_count % 25 == 0) || g_mock_force_idr;
    g_mock_force_idr = 0;

    // 构造模拟 NALU（实际硬件输出真实 H.264 码流）
    memcpy(g_mock_venc_buf, start_code, 4);
    // IDR: nal_unit_type=5, P帧: nal_unit_type=1
    g_mock_venc_buf[4] = is_idr ? 0x65 : 0x41;
    // 填充伪码流数据（模拟 1KB/帧的码流大小）
    size_t fake_size = 1024;
    memset(g_mock_venc_buf + 5, 0xAB, fake_size - 5);

    pstStream->u32PackCount = 1;
    pstStream->pstPack[0].pu8Addr   = g_mock_venc_buf;
    pstStream->pstPack[0].u32Len    = (RK_U32)fake_size;
    pstStream->pstPack[0].s64PTS    = (int64_t)g_mock_frame_count * 33333; // 30fps
    pstStream->pstPack[0].bIDRFrame = is_idr ? 1 : 0;

    g_mock_frame_count++;
    return RK_SUCCESS;
}

/**
 * @brief 释放已获取的码流 buffer（归还给 VENC 驱动）
 *
 * 真实 API：RK_S32 RK_MPI_VENC_ReleaseStream(VENC_CHN VencChn,
 *               VENC_STREAM_S *pstStream);
 *
 * 注意：必须在调用 GetStream 后及时调用 ReleaseStream，否则
 * 输出 buffer 池耗尽后 SendFrame 会阻塞！
 */
static inline RK_S32 RK_MPI_VENC_ReleaseStream(VENC_CHN VencChn,
                                                  VENC_STREAM_S* pstStream) {
    (void)VencChn; (void)pstStream;
    // 模拟：无需操作（真实 SDK 会归还 DMA buffer 到池中）
    return RK_SUCCESS;
}

/**
 * @brief 请求编码器立即输出一个 IDR 关键帧
 *
 * 真实 API：RK_S32 RK_MPI_VENC_RequestIDR(VENC_CHN VencChn,
 *               RK_BOOL bInstant);
 *
 * 使用场景：
 *   - 考勤识别成功时触发，让推流接收端快速定位画面
 *   - 新观看者加入推流时强制刷新关键帧
 *
 * @param VencChn  通道号
 * @param bInstant 是否立即生效（TRUE=下一帧强制IDR）
 */
static inline RK_S32 RK_MPI_VENC_RequestIDR(VENC_CHN VencChn, int bInstant) {
    (void)VencChn; (void)bInstant;
    g_mock_force_idr = 1;
    printf("[MOCK VENC] RequestIDR: 下一帧将输出 IDR 关键帧\n");
    return RK_SUCCESS;
}

/**
 * @brief 销毁 VENC 编码通道，释放硬件资源
 *
 * 真实 API：RK_S32 RK_MPI_VENC_DestroyChn(VENC_CHN VencChn);
 */
static inline RK_S32 RK_MPI_VENC_DestroyChn(VENC_CHN VencChn) {
    printf("[MOCK VENC] RK_MPI_VENC_DestroyChn: chn=%d\n", VencChn);
    return RK_SUCCESS;
}

#else
// 真实环境包含 RK MPI 官方头文件
#include <rk_mpi_venc.h>
#endif // USE_MOCK_VENC
