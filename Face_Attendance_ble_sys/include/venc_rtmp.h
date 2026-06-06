/**
 * @file venc_rtmp.h
 * @brief RV1126 VENC 硬件编码 + FFmpeg RTMP 推流声明
 *
 * 整体架构：
 *   [vencQueue] → VENC硬件编码(H.264) → FFmpeg封装 → RTMP推流
 *
 * 组件说明：
 *   VENC（Video Encoder）：RV1126 内置硬件编码器
 *     - 通过 RK MPI API 控制（rk_mpi_venc.h）
 *     - 输入：NV12 / BGR 格式原始帧
 *     - 输出：H.264 NALU 码流（SPS/PPS/IDR/P帧）
 *     - 性能：编码延迟 < 5ms，CPU 占用 < 5%
 *
 *   FFmpeg RTMP 推流：
 *     - 使用 libavformat 封装 H.264 为 FLV/RTMP 格式
 *     - 推送到 Nginx-RTMP 或 SRS 流媒体服务器
 *     - 流媒体服务器搭建：nginx + nginx-rtmp-module
 *       rtmp { server { listen 1935; application live { live on; } } }
 *
 * 推流独立于考勤流程：
 *   - VencRtmp 在独立线程中运行，消费 vencQueue
 *   - 考勤识别成功时可调用 requestIDR() 触发关键帧
 *   - requestIDR() 是线程安全的（atomic 标志位）
 */

#pragma once

#include "common.h"
#include "safe_queue.h"
#include <atomic>
#include <string>

// FFmpeg C 头文件（C++ 中需使用 extern "C"）
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/opt.h>
}

/**
 * @brief VENC + RTMP 推流类
 *
 * 包含独立线程函数 run()，由主线程通过 std::thread 启动。
 * 线程退出条件：g_running = false 且 vencQueue 被 shutdown()
 */
class VencRtmp {
public:
    /**
     * @brief 构造函数
     * @param vencQueue VENC 输入帧队列（来自采集线程）
     * @param rtmpUrl   RTMP 推流目标地址
     */
    VencRtmp(SafeQueue<FrameData>& vencQueue,
             const std::string&    rtmpUrl = RTMP_URL);

    /**
     * @brief 析构函数，释放 VENC 和 FFmpeg 资源
     */
    ~VencRtmp();

    /**
     * @brief 初始化 VENC 编码器和 FFmpeg RTMP 推流上下文
     *
     * VENC 初始化步骤：
     *   1. RK_MPI_SYS_Init()       初始化 RK MPI 系统（真实SDK）
     *   2. RK_MPI_VENC_CreateChn() 创建编码通道（配置H.264参数）
     *
     * FFmpeg RTMP 初始化步骤：
     *   1. avformat_network_init()          初始化网络模块
     *   2. avformat_alloc_output_context2() 创建 RTMP 输出上下文
     *   3. avcodec_parameters_from_context() 填充H.264流参数
     *   4. avio_open()                       连接到 RTMP 服务器
     *   5. avformat_write_header()           写 FLV 文件头
     *
     * @param width   编码宽度（需与采集分辨率一致）
     * @param height  编码高度
     * @param fps     目标帧率
     * @param bitrate 目标码率（bps）
     * @return true 初始化成功
     */
    bool init(int width = FRAME_WIDTH, int height = FRAME_HEIGHT,
              int fps = TARGET_FPS, int bitrate = VENC_BITRATE);

    /**
     * @brief 线程主函数（编码 + 推流主循环）
     *
     * 主循环：
     *   while(g_running)
     *     1. pop FrameData from vencQueue（超时100ms）
     *     2. 若 m_requestIDR，调用 RK_MPI_VENC_RequestIDR()
     *     3. 转换帧格式（BGR→NV12 或直接传 DMA buffer）
     *     4. RK_MPI_VENC_SendFrame() 送帧给硬件编码器
     *     5. RK_MPI_VENC_GetStream()  获取 H.264 码流
     *     6. sendToRtmp()             通过 FFmpeg 推送 RTMP
     *     7. RK_MPI_VENC_ReleaseStream() 归还码流 buffer
     */
    void run();

    /**
     * @brief 请求下一帧输出 IDR 关键帧（线程安全）
     *
     * 调用者（考勤线程）在识别成功后调用此方法。
     * 编码线程在下次处理帧时检查标志位，调用
     * RK_MPI_VENC_RequestIDR() 强制输出关键帧。
     *
     * 使用场景：新观看者打开推流画面时，无需等待下一个 GOP 就能显示
     */
    void requestIDR() { m_requestIDR.store(true); }

    /// VENC 和 FFmpeg 是否已成功初始化
    bool isReady() const { return m_initialized; }

    /// 获取已推送的总帧数
    uint64_t getSentFrameCount() const { return m_sentFrameCount; }

    /// 释放所有资源（析构时自动调用）
    void cleanup();

private:
    /**
     * @brief 将 OpenCV BGR 帧转换为 NV12 格式
     *
     * VENC 硬件编码器原生支持 NV12（YUV420SP），
     * 直接输入 NV12 无需格式转换，性能最优。
     * OpenCV 默认 BGR 格式需通过 cvtColor 转换。
     *
     * 转换路径：BGR → YUV420P → NV12（Y + UV交错）
     *
     * RV1126 优化：可使用 RGA（Raster Graphic Acceleration）
     * 硬件色彩空间转换，避免 CPU 格式转换开销：
     *   RGA API：rga_convert_image(src_RGB, dst_NV12, ...)
     *
     * @param bgr    输入 BGR 图像
     * @param nv12   输出 NV12 缓冲区（需预分配：w * h * 3/2 字节）
     */
    void bgrToNv12(const cv::Mat& bgr, uint8_t* nv12);

    /**
     * @brief 通过 FFmpeg 将 H.264 码流推送到 RTMP 服务器
     *
     * 核心 FFmpeg API：
     *   av_init_packet(&pkt)       初始化 AVPacket
     *   pkt.data = h264_nalu_data  指向码流数据
     *   pkt.pts / dts              设置时间戳（单位：时间基）
     *   av_interleaved_write_frame() 写入并发送到 RTMP
     *
     * @param data     H.264 NALU 数据指针
     * @param size     数据长度（字节）
     * @param pts_us   显示时间戳（微秒）
     * @param isIDR    是否为关键帧（用于设置 AV_PKT_FLAG_KEY）
     * @return true 推送成功
     */
    bool sendToRtmp(const uint8_t* data, int size,
                    int64_t pts_us, bool isIDR);

    SafeQueue<FrameData>& m_vencQueue;    ///< 输入帧队列
    std::string           m_rtmpUrl;      ///< RTMP 推流地址

    // VENC 相关
    int    m_vencChn;      ///< VENC 编码通道号
    int    m_width;        ///< 编码宽度
    int    m_height;       ///< 编码高度
    int    m_fps;          ///< 目标帧率
    int    m_bitrate;      ///< 目标码率（bps）

    // NV12 格式转换缓冲区（height * width * 1.5 字节）
    std::vector<uint8_t> m_nv12Buf;

    // FFmpeg 相关
    AVFormatContext* m_fmtCtx;    ///< FFmpeg 输出格式上下文
    AVStream*        m_videoStream; ///< RTMP 中的视频流
    int64_t          m_startPts;  ///< 推流开始时间戳（用于 PTS 计算）

    // 状态标志
    bool                 m_initialized;   ///< 初始化成功标志
    std::atomic<bool>    m_requestIDR;    ///< IDR 关键帧请求标志（考勤线程写，编码线程读）
    uint64_t             m_sentFrameCount; ///< 已推送帧数
};
