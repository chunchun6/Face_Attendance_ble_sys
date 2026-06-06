/**
 * @file attendance_thread.h
 * @brief 考勤识别线程声明
 *
 * 功能：
 *   - 从 inferQueue 取出人脸特征
 *   - 调用 FaceDB 进行内存特征比对（余弦相似度）
 *   - 识别成功（相似度 > FACE_MATCH_THRESHOLD）时：
 *     1. 检查冷却时间（同一用户 60s 内不重复打卡）
 *     2. 记录考勤到 SQLite3 数据库
 *     3. 通过 BLE 广播推送打卡结果
 *     4. 触发 VENC IDR 关键帧（可选）
 *
 * 设计要点：
 *   - 特征比对纯内存操作，每次比对耗时 < 1ms（1000人以内）
 *   - BLE 推送异步执行，不阻塞考勤判定
 */

#pragma once

#include "common.h"
#include "safe_queue.h"
#include "face_db.h"
#include "ble_push.h"
#include "venc_rtmp.h"
#include <unordered_map>

/**
 * @brief 考勤识别线程类
 */
class AttendanceThread {
public:
    /**
     * @brief 构造函数
     * @param inferQueue 输入推理结果队列
     * @param db         人脸数据库（内存特征 + SQLite3）
     * @param ble        BLE 推送对象
     * @param venc       VENC/RTMP 推流对象
     */
    AttendanceThread(SafeQueue<InferResult>& inferQueue,
                     FaceDB&                 db,
                     BlePush&                ble,
                     VencRtmp&               venc);

    ~AttendanceThread() = default;

    /**
     * @brief 线程主函数
     *
     * 主循环：
     *   while(g_running)
     *     1. pop InferResult（阻塞等待）
     *     2. 若 face_count == 0，跳过
     *     3. db.matchFeature() → 比对内存特征
     *     4. 若 similarity < FACE_MATCH_THRESHOLD，跳过
     *     5. 检查冷却时间（m_cooldownMap）
     *     6. 生成 AttendEvent
     *     7. db.recordAttendance()  → 写入数据库
     *     8. ble.sendAdv()          → BLE 广播
     *     9. venc.requestIDR()      → 触发关键帧（可选）
     *    10. 打印识别日志
     */
    void run();

    /// 获取今日总打卡次数（统计用）
    uint64_t getTotalAttendCount() const { return m_attendCount; }

private:
    /**
     * @brief 检查某用户是否在冷却期内
     * @param userId 用户ID
     * @return true 表示在冷却期内（不允许重复打卡），false 允许打卡
     */
    bool isInCooldown(int userId);

    /**
     * @brief 更新冷却时间戳
     * @param userId 用户ID（更新为当前时间）
     */
    void updateCooldown(int userId);

    SafeQueue<InferResult>& m_inferQueue;  ///< 输入推理结果队列
    FaceDB&                 m_db;          ///< 人脸数据库
    BlePush&                m_ble;         ///< BLE 推送
    VencRtmp&               m_venc;        ///< VENC/RTMP 推流

    /// 冷却时间表：user_id → 上次打卡 Unix 时间（秒）
    std::unordered_map<int, int64_t> m_cooldownMap;

    uint64_t m_attendCount;  ///< 成功打卡总计数
};
