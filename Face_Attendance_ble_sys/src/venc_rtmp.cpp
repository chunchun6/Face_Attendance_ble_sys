/**
 * @file venc_rtmp.cpp
 * @brief RV1126 VENC 硬件编码 + FFmpeg RTMP 推流实现
 *
 * 数据流：
 *   vencQueue (FrameData) → BGR→NV12 转换 → RK_MPI_VENC_SendFrame
 *   → RK_MPI_VENC_GetStream (H.264 NALU) → FFmpeg av_write_frame → RTMP
 *
 * 关键优化：
 *   1. NV12 格式：VENC 硬件原生支持，比 BGR 输入少一次 CPU 转换
 *   2. DMA buffer：真实环境中零拷贝，本实现用 CPU memcpy 模拟
 *   3. IDR 触发：考勤识别成功时原子标志位触发，延迟 < 1us
 *   4. FFmpeg RTMP：复用 FLV 封装，兼容 Nginx-RTMP / SRS / CDN
 */

#include "venc_rtmp.h"
#include "venc_mock.h"    // 模拟时包含，真实 SDK 替换为 <rk_mpi_venc.h>
#include <opencv2/imgproc.hpp>
#include <cstring>
#include <cstdio>
#include <thread>
#include <chrono>

// =============================================================================
// 构造函数
// =============================================================================

VencRtmp::VencRtmp(SafeQueue<FrameData>& vencQueue,
                   const std::string&    rtmpUrl)
    : m_vencQueue(vencQueue)
    , m_rtmpUrl(rtmpUrl)
    , m_vencChn(VENC_CHANNEL)
    , m_width(0)
    , m_height(0)
    , m_fps(0)
    , m_bitrate(0)
    , m_fmtCtx(nullptr)
    , m_videoStream(nullptr)
    , m_startPts(-1)
    , m_initialized(false)
    , m_requestIDR(false)
    , m_sentFrameCount(0)
{
}

VencRtmp::~VencRtmp() {
    cleanup();
}

// =============================================================================
// 初始化 VENC + FFmpeg RTMP
// =============================================================================

bool VencRtmp::init(int width, int height, int fps, int bitrate) {
    m_width   = width;
    m_height  = height;
    m_fps     = fps;
    m_bitrate = bitrate;

    // 预分配 NV12 格式转换缓冲区（Y平面 + UV平面 = w * h * 1.5）
    m_nv12Buf.resize(static_cast<size_t>(width * height * 3 / 2));

    // -------------------------------------------------------------------
    // 初始化 VENC 编码通道
    //
    // 真实 RK MPI 调用顺序：
    //   1. RK_MPI_SYS_Init()        全局初始化（只调用一次）
    //   2. RK_MPI_VENC_CreateChn()  创建编码通道
    //
    // VENC_CHN_ATTR_S 关键参数说明：
    //   enType:      RK_VIDEO_ID_AVC = H.264
    //   enPixFmt:    IMAGE_TYPE_NV12 （硬件最优格式）
    //   u32Width/Height: 编码分辨率
    //   u32HorStride:    水平步长，需对齐到 16（RV1126 VPU 要求）
    //   u32Gop:          关键帧间隔，fps*2 = 2 秒一个 IDR
    //   u32BitRate:      目标码率，2Mbps 适合 1080P@30fps
    // -------------------------------------------------------------------
    VENC_CHN_ATTR_S chnAttr;
    memset(&chnAttr, 0, sizeof(chnAttr));

    chnAttr.enType              = RK_VIDEO_ID_AVC;   // H.264
    chnAttr.enPixFmt            = IMAGE_TYPE_NV12;   // YUV420 Semi-Planar
    chnAttr.u32Width            = static_cast<RK_U32>(width);
    chnAttr.u32Height           = static_cast<RK_U32>(height);
    // 水平步长对齐到 16 字节（RV1126 VPU 硬件要求）
    chnAttr.u32HorStride        = static_cast<RK_U32>((width + 15) & ~15);
    chnAttr.u32VerStride        = static_cast<RK_U32>(height);
    chnAttr.stH264Cbr.u32Gop       = static_cast<RK_U32>(fps * 2);
    chnAttr.stH264Cbr.u32BitRate   = static_cast<RK_U32>(bitrate);
    chnAttr.stH264Cbr.u32FrameRate = static_cast<RK_U32>(fps);
    chnAttr.stH264Cbr.u32MaxBitRate = static_cast<RK_U32>(bitrate * 3 / 2);

    RK_S32 ret = RK_MPI_VENC_CreateChn(m_vencChn, &chnAttr);
    if (ret != RK_SUCCESS) {
        fprintf(stderr, "[VENC] RK_MPI_VENC_CreateChn 失败: %d\n", ret);
        return false;
    }

    printf("[VENC] 编码通道 %d 初始化成功: %dx%d@%dfps, %.1fMbps, H.264\n",
           m_vencChn, width, height, fps, bitrate / 1024.0f / 1024.0f);

    // -------------------------------------------------------------------
    // 初始化 FFmpeg RTMP 推流
    //
    // FFmpeg RTMP 推流完整流程：
    //   avformat_network_init()           初始化网络（全局调用一次）
    //   avformat_alloc_output_context2()  分配 FLV 格式上下文
    //   avformat_new_stream()             创建视频流
    //   avio_open()                       建立 TCP 连接到 RTMP 服务器
    //   avformat_write_header()           发送 FLV 文件头（含 onMetaData）
    //   av_interleaved_write_frame()      逐帧发送码流
    //   av_write_trailer()                关闭时发送结束标记
    // -------------------------------------------------------------------

    // FFmpeg 全局初始化（FFmpeg 4.x+ 不需要显式调用，但保留兼容性）
    avformat_network_init();

    // 分配 RTMP 输出格式上下文（FLV 容器格式）
    // rtmp:// URL 会自动选择 FLV 容器
    int ffRet = avformat_alloc_output_context2(
        &m_fmtCtx, nullptr, "flv", m_rtmpUrl.c_str());
    if (ffRet < 0 || !m_fmtCtx) {
        char errbuf[128];
        av_strerror(ffRet, errbuf, sizeof(errbuf));
        fprintf(stderr, "[RTMP] avformat_alloc_output_context2 失败: %s\n", errbuf);
        return false;
    }

    // 创建视频流（H.264 编码器参数）
    m_videoStream = avformat_new_stream(m_fmtCtx, nullptr);
    if (!m_videoStream) {
        fprintf(stderr, "[RTMP] avformat_new_stream 失败\n");
        return false;
    }

    // 设置流参数（H.264 裸流参数）
    AVCodecParameters* codecpar = m_videoStream->codecpar;
    codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    codecpar->codec_id   = AV_CODEC_ID_H264;
    codecpar->width      = width;
    codecpar->height     = height;
    codecpar->bit_rate   = bitrate;

    // 时间基：1/fps（每 tick = 1 帧时间）
    m_videoStream->time_base = AVRational{1, fps};
    m_videoStream->avg_frame_rate = AVRational{fps, 1};

    // 打印输出格式信息（调试用）
    av_dump_format(m_fmtCtx, 0, m_rtmpUrl.c_str(), 1);

    // 建立 TCP 连接到 RTMP 服务器
    // avio_open2 比 avio_open 支持更多选项（如超时时间）
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "rtmp_live", "live", 0);  // 实时推流模式

    ffRet = avio_open2(&m_fmtCtx->pb, m_rtmpUrl.c_str(),
                        AVIO_FLAG_WRITE, nullptr, &opts);
    av_dict_free(&opts);

    if (ffRet < 0) {
        char errbuf[128];
        av_strerror(ffRet, errbuf, sizeof(errbuf));
        fprintf(stderr, "[RTMP] avio_open 失败（服务器 %s 不可达?）: %s\n",
                m_rtmpUrl.c_str(), errbuf);
        // 推流失败不影响 VENC 初始化，继续运行（编码但不推流）
        // 如需强制推流成功，在此 return false
    } else {
        // 写入 FLV 文件头（onMetaData）
        ffRet = avformat_write_header(m_fmtCtx, nullptr);
        if (ffRet < 0) {
            char errbuf[128];
            av_strerror(ffRet, errbuf, sizeof(errbuf));
            fprintf(stderr, "[RTMP] avformat_write_header 失败: %s\n", errbuf);
        } else {
            printf("[RTMP] 推流连接成功: %s\n", m_rtmpUrl.c_str());
        }
    }

    m_initialized = true;
    return true;
}

// =============================================================================
// BGR → NV12 格式转换
// =============================================================================

void VencRtmp::bgrToNv12(const cv::Mat& bgr, uint8_t* nv12) {
    // -------------------------------------------------------------------
    // NV12 格式结构（YUV 4:2:0 Semi-Planar）：
    //   Y 平面：width * height 字节（每像素 1 字节亮度）
    //   UV 平面：width * height/2 字节（U/V 交错，每 2x2 像素共享一对 U/V）
    //
    // RV1126 真实优化：使用 RGA 硬件做色彩空间转换，CPU 占用 ~0%：
    //   #include <rga/rga.h>
    //   rga_buffer_t src = wrapbuffer_virtualaddr(bgr.data, w, h, RK_FORMAT_BGR_888);
    //   rga_buffer_t dst = wrapbuffer_virtualaddr(nv12, w, h, RK_FORMAT_YCbCr_420_SP);
    //   imcvtcolor(src, dst, RK_FORMAT_BGR_888, RK_FORMAT_YCbCr_420_SP);
    //
    // 当前实现：OpenCV cvtColor（CPU，约 5ms/帧 @ 1080P Cortex-A7）
    // -------------------------------------------------------------------

    int w = bgr.cols;
    int h = bgr.rows;

    // BGR → YUV420P（OpenCV 中间格式）
    cv::Mat yuv420p;
    cv::cvtColor(bgr, yuv420p, cv::COLOR_BGR2YUV_I420);

    // YUV420P → NV12（UV 交错：UVUVUV → NV12 要求）
    // YUV420P 格式：Y连续 + U平面 + V平面（分离）
    // NV12 格式：Y连续 + UV交错（合并）
    const uint8_t* yPlane = yuv420p.data;
    const uint8_t* uPlane = yPlane + w * h;
    const uint8_t* vPlane = uPlane + w * h / 4;

    // 复制 Y 平面（完全相同）
    memcpy(nv12, yPlane, w * h);

    // 合并 UV 平面（交错排列）
    uint8_t* uvDst = nv12 + w * h;
    for (int i = 0; i < w * h / 4; i++) {
        uvDst[i * 2]     = uPlane[i];  // U 分量
        uvDst[i * 2 + 1] = vPlane[i];  // V 分量
    }
}

// =============================================================================
// FFmpeg RTMP 推流单帧
// =============================================================================

bool VencRtmp::sendToRtmp(const uint8_t* data, int size,
                            int64_t pts_us, bool isIDR) {
    if (!m_fmtCtx || !m_fmtCtx->pb) {
        return false;  // 推流未连接
    }

    // 记录推流起始时间（第一帧时初始化）
    if (m_startPts < 0) {
        m_startPts = pts_us;
    }

    // -------------------------------------------------------------------
    // 构造 AVPacket（H.264 NALU 数据包）
    //
    // av_packet_alloc() / av_packet_free() 是 FFmpeg 4.x 推荐方式
    // 旧版 av_init_packet(&pkt) 在 FFmpeg 5.x 已废弃
    // -------------------------------------------------------------------
    AVPacket* pkt = av_packet_alloc();
    if (!pkt) return false;

    // 指向 VENC 输出的码流数据
    pkt->data = const_cast<uint8_t*>(data);
    pkt->size = size;

    // 时间戳转换：微秒 → 时间基单位（1/fps）
    // PTS 计算：(pts_us - startPts) / 1e6 * fps
    int64_t pts_ticks = (pts_us - m_startPts) * m_fps / 1000000LL;
    pkt->pts          = pts_ticks;
    pkt->dts          = pts_ticks;  // H.264 只有 IDR 时 DTS=PTS，P 帧可能不同
    pkt->duration     = 1;          // 每帧持续 1 tick
    pkt->stream_index = m_videoStream->index;

    // 标记关键帧（FLV 播放器用此标志定位 GOP 起点）
    if (isIDR) {
        pkt->flags |= AV_PKT_FLAG_KEY;
    }

    // 重新缩放时间戳（从帧率时间基转换到流时间基）
    av_packet_rescale_ts(pkt,
                          AVRational{1, m_fps},
                          m_videoStream->time_base);

    // 写入数据包（av_interleaved_write_frame 内部做 DTS 排序）
    int ret = av_interleaved_write_frame(m_fmtCtx, pkt);

    // pkt->data 指向外部 buffer，不需要 av_packet_unref 释放数据
    pkt->data = nullptr;
    pkt->size = 0;
    av_packet_free(&pkt);

    if (ret < 0) {
        char errbuf[128];
        av_strerror(ret, errbuf, sizeof(errbuf));
        fprintf(stderr, "[RTMP] 推帧失败: %s\n", errbuf);
        return false;
    }

    return true;
}

// =============================================================================
// 线程主函数（编码 + 推流循环）
// =============================================================================

void VencRtmp::run() {
    if (!m_initialized) {
        fprintf(stderr, "[VENC] 未初始化，推流线程退出\n");
        return;
    }

    printf("[VENC] 推流线程启动，目标: %s\n", m_rtmpUrl.c_str());

    while (g_running.load()) {

        // ---------------------------------------------------------------
        // 1. 从编码队列取帧（超时 100ms 重试）
        // 编码不能丢帧（会导致码流时间戳不连续），超时后继续等待
        // ---------------------------------------------------------------
        FrameData fd;
        if (!m_vencQueue.popTimeout(fd, 100)) {
            continue;
        }

        if (fd.frame.empty()) continue;

        // ---------------------------------------------------------------
        // 2. 检查 IDR 请求（考勤线程设置的原子标志）
        // 使用 exchange(false) 原子地清除标志，确保只触发一次
        // ---------------------------------------------------------------
        bool wantIDR = m_requestIDR.exchange(false);
        if (wantIDR) {
            // 通知 VENC 硬件下一帧输出 IDR
            // 真实 API：RK_MPI_VENC_RequestIDR(m_vencChn, RK_TRUE)
            RK_MPI_VENC_RequestIDR(m_vencChn, 1);
        }

        // ---------------------------------------------------------------
        // 3. BGR → NV12 格式转换
        //
        // VENC 硬件原生处理 NV12，此转换是必要步骤。
        // RV1126 真实优化：
        //   若摄像头直接输出 NV12（V4L2 YUYV 或 ISP NV12），
        //   可跳过此步骤，直接用 DMA buffer 传递给 VENC，真正零拷贝。
        // ---------------------------------------------------------------
        bgrToNv12(fd.frame, m_nv12Buf.data());

        // ---------------------------------------------------------------
        // 4. 构造 VIDEO_FRAME_INFO_S，送帧给 VENC 硬件
        //
        // 真实 SDK 中，VIDEO_FRAME_INFO_S 的 u64PhysAddr 字段需要
        // DMA 物理地址（通过 drm_mmap 或 rk_mpi_mb_handle 获取）。
        // 本实现使用虚拟地址（模拟环境）。
        // ---------------------------------------------------------------
        VIDEO_FRAME_INFO_S frameInfo;
        memset(&frameInfo, 0, sizeof(frameInfo));
        frameInfo.pVirAddr[0] = m_nv12Buf.data();           // Y 平面
        frameInfo.pVirAddr[1] = m_nv12Buf.data() +          // UV 平面
                                 m_width * m_height;
        frameInfo.u32Width    = static_cast<RK_U32>(m_width);
        frameInfo.u32Height   = static_cast<RK_U32>(m_height);
        frameInfo.enType      = IMAGE_TYPE_NV12;
        frameInfo.s64PTS      = fd.timestamp;

        // 送帧给硬件编码器（-1 = 阻塞等待 buffer 可用）
        RK_S32 ret = RK_MPI_VENC_SendFrame(m_vencChn, &frameInfo, -1);
        if (ret != RK_SUCCESS) {
            fprintf(stderr, "[VENC] SendFrame 失败: %d\n", ret);
            continue;
        }

        // ---------------------------------------------------------------
        // 5. 获取编码完成的 H.264 码流
        //
        // 真实 SDK：阻塞等待 VENC 硬件完成编码（通常 < 5ms）
        // 返回的 VENC_STREAM_S 包含一个或多个 NALU 包
        // ---------------------------------------------------------------
        VENC_STREAM_S stream;
        memset(&stream, 0, sizeof(stream));

        ret = RK_MPI_VENC_GetStream(m_vencChn, &stream, 2000);  // 2s 超时
        if (ret != RK_SUCCESS) {
            fprintf(stderr, "[VENC] GetStream 超时: %d\n", ret);
            continue;
        }

        // ---------------------------------------------------------------
        // 6. 推送 H.264 码流到 RTMP
        // 遍历所有码流包（通常一帧 = 一包，特殊情况可能分多包）
        // ---------------------------------------------------------------
        for (RK_U32 i = 0; i < stream.u32PackCount; i++) {
            VENC_PACK_S& pack = stream.pstPack[i];
            if (!pack.pu8Addr || pack.u32Len == 0) continue;

            bool isIDRPack = (pack.bIDRFrame != 0);

            bool rtmpOk = sendToRtmp(pack.pu8Addr, pack.u32Len,
                                      pack.s64PTS, isIDRPack);
            if (!rtmpOk) {
                // 推流断线时，每 100 帧打印一次错误（避免刷屏）
                if (m_sentFrameCount % 100 == 0) {
                    fprintf(stderr, "[RTMP] 推流失败，尝试中...\n");
                }
            }
        }

        // ---------------------------------------------------------------
        // 7. 归还码流 buffer 给 VENC 驱动
        // 必须调用，否则输出 buffer 池耗尽后 SendFrame 会永久阻塞
        // ---------------------------------------------------------------
        RK_MPI_VENC_ReleaseStream(m_vencChn, &stream);

        m_sentFrameCount++;

        // 每 300 帧打印统计（约 10 秒）
        if (m_sentFrameCount % 300 == 0) {
            printf("[VENC] 已推流 %lu 帧\n", (unsigned long)m_sentFrameCount);
        }
    }

    printf("[VENC] 推流线程退出，共推送 %lu 帧\n",
           (unsigned long)m_sentFrameCount);
}

// =============================================================================
// 释放资源
// =============================================================================

void VencRtmp::cleanup() {
    if (!m_initialized) return;
    m_initialized = false;

    // 销毁 VENC 编码通道
    RK_MPI_VENC_DestroyChn(m_vencChn);

    // 写 RTMP 尾部并关闭连接
    if (m_fmtCtx) {
        if (m_fmtCtx->pb) {
            av_write_trailer(m_fmtCtx);
            avio_closep(&m_fmtCtx->pb);
        }
        avformat_free_context(m_fmtCtx);
        m_fmtCtx = nullptr;
    }

    printf("[VENC] VENC + RTMP 资源已释放\n");
}
