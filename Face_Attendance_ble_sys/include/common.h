/**
 * @file common.h
 * @brief 公共数据结构、类型定义和全局常量
 *
 * 定义了三个线程间传递数据的核心结构体：
 *   FrameData    - 采集线程 → 推理线程（原始视频帧）
 *   InferResult  - 推理线程 → 考勤线程（人脸检测+特征提取结果）
 *   AttendEvent  - 考勤线程内部使用（识别成功后的考勤事件）
 *
 * 线程流水线：
 *   [摄像头] → CaptureThread → frameQueue → InferenceThread
 *           → inferQueue → AttendanceThread → [SQLite/BLE/VENC]
 *   [摄像头] → CaptureThread → vencQueue → VencRtmp（并行推流）
 */

#pragma once

#include <string>
#include <vector>
#include <memory>
#include <cstdint>
#include <opencv2/core/mat.hpp>

// =============================================================================
// 系统配置常量
// =============================================================================

/// 摄像头设备节点（V4L2，RV1126 上通常为 /dev/video0 或 /dev/video11）
constexpr const char* CAMERA_DEVICE   = "/dev/video0";

/// 采集分辨率
constexpr int FRAME_WIDTH  = 1920;
constexpr int FRAME_HEIGHT = 1080;

/// 目标帧率（fps）
constexpr int TARGET_FPS = 30;

/// 线程队列最大缓冲深度（背压控制，防止内存溢出）
constexpr size_t FRAME_QUEUE_MAX_SIZE  = 4;   // 帧队列：限制4帧，约133ms缓冲
constexpr size_t INFER_QUEUE_MAX_SIZE  = 4;   // 推理结果队列
constexpr size_t VENC_QUEUE_MAX_SIZE   = 8;   // 编码队列：稍大，编码有突发

/// 人脸特征向量维度（与 ROCKX 人脸识别模型一致）
constexpr int FACE_FEATURE_DIM = 512;

/// 人脸识别相似度阈值（余弦相似度，超过此值视为同一人）
/// 范围 [0, 1]，值越高越严格。0.85 为工业推荐值
constexpr float FACE_MATCH_THRESHOLD = 0.85f;

/// 考勤冷却时间（秒）：同一用户在此时间内不重复打卡
constexpr int ATTENDANCE_COOLDOWN_SEC = 60;

/// SQLite3 数据库文件路径
constexpr const char* DB_PATH = "/opt/face_attendance/attendance.db";

/// RTMP 推流地址（根据实际流媒体服务器修改）
constexpr const char* RTMP_URL = "rtmp://127.0.0.1:1935/live/room1";

/// VENC 编码通道号（RV1126 支持 0~3 共4路）
constexpr int VENC_CHANNEL = 0;

/// 视频编码码率（bps），2Mbps 适合 1080P 考勤场景
constexpr int VENC_BITRATE = 2 * 1024 * 1024;

// =============================================================================
// 线程间传递的数据结构
// =============================================================================

/**
 * @brief 视频帧数据（采集线程 → 推理线程 / VENC线程）
 *
 * 注意：cv::Mat 使用引用计数共享内存，多线程场景下通过 shared_ptr
 * 确保生命周期安全，避免不必要的深拷贝。
 */
struct FrameData {
    cv::Mat  frame;       ///< BGR 格式图像帧（OpenCV 默认格式）
    int64_t  timestamp;   ///< 采集时间戳（Unix 时间，微秒）
    uint32_t frame_id;    ///< 帧序号（单调递增）

    FrameData() : timestamp(0), frame_id(0) {}

    FrameData(const cv::Mat& f, int64_t ts, uint32_t id)
        : frame(f.clone()), timestamp(ts), frame_id(id) {}
};

/**
 * @brief 推理线程输出结果（推理线程 → 考勤线程）
 *
 * 包含检测到的第一个人脸的特征向量及检测框位置。
 * 若 face_count == 0 表示本帧未检测到人脸（考勤线程丢弃）。
 */
struct InferResult {
    int                  face_count;  ///< 检测到的人脸数量（0 表示无人脸）
    std::vector<float>   feature;     ///< 人脸特征向量（FACE_FEATURE_DIM 维）
    cv::Rect             bbox;        ///< 人脸检测框（在原图中的坐标）
    float                det_score;   ///< 检测置信度 [0.0, 1.0]
    int64_t              timestamp;   ///< 对应帧的时间戳（微秒）
    uint32_t             frame_id;    ///< 对应帧序号

    InferResult()
        : face_count(0), det_score(0.0f), timestamp(0), frame_id(0) {
        feature.reserve(FACE_FEATURE_DIM);
    }
};

/**
 * @brief 考勤事件（识别成功后生成，用于 SQLite3 记录和 BLE 推送）
 */
struct AttendEvent {
    int         user_id;    ///< 数据库中的用户 ID
    std::string name;       ///< 用户姓名
    std::string emp_no;     ///< 工号（如 "EMP001"）
    int64_t     timestamp;  ///< 打卡时间（Unix 时间，秒）
    float       similarity; ///< 比对相似度

    AttendEvent()
        : user_id(-1), timestamp(0), similarity(0.0f) {}
};

// =============================================================================
// 工具函数：获取当前时间戳
// =============================================================================

#include <chrono>

/// 获取当前时间戳（微秒级，单调时钟）
static inline int64_t getCurrentTimestampUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(
        steady_clock::now().time_since_epoch()
    ).count();
}

/// 获取当前 Unix 时间戳（秒）
static inline int64_t getCurrentUnixTimeSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(
        system_clock::now().time_since_epoch()
    ).count();
}

/// 将 Unix 时间戳格式化为字符串（如 "2026-05-06 10:30:00"）
#include <ctime>
#include <cstdio>
static inline std::string formatTime(int64_t unix_ts_sec) {
    time_t t = static_cast<time_t>(unix_ts_sec);
    struct tm tm_info;
    // Linux 线程安全版本
    localtime_r(&t, &tm_info);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_info);
    return std::string(buf);
}

// =============================================================================
// 运行状态标志（全局，线程通过 atomic 共享）
// =============================================================================
#include <atomic>

/// 全局退出标志：设为 true 时所有线程安全退出
extern std::atomic<bool> g_running;
