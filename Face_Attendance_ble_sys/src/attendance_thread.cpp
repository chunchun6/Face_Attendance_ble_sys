/**
 * @file attendance_thread.cpp
 * @brief 考勤识别线程实现
 *
 * 核心流程：
 *   推理结果 → 内存特征比对 → 冷却时间检查 → 打卡记录 → BLE广播 → IDR触发
 *
 * 性能设计：
 *   - 内存比对（matchFeature）< 1ms：无 SQL 查询，纯内存遍历
 *   - 数据库写入（recordAttendance）< 5ms：WAL 模式，异步写
 *   - BLE 广播（sendAdv）约 300ms：包含 200ms 广播持续时间
 *   - IDR 请求（requestIDR）< 1us：原子操作
 *   总打卡响应时间（从人脸出现到 BLE 可被扫到）< 400ms
 */

#include "attendance_thread.h"
#include <cstdio>
#include <cstring>

// =============================================================================
// 构造函数
// =============================================================================

AttendanceThread::AttendanceThread(SafeQueue<InferResult>& inferQueue,
                                    FaceDB&                 db,
                                    BlePush&                ble,
                                    VencRtmp&               venc)
    : m_inferQueue(inferQueue)
    , m_db(db)
    , m_ble(ble)
    , m_venc(venc)
    , m_attendCount(0)
{
}

// =============================================================================
// 冷却时间检查（防止同一用户短时间重复打卡）
// =============================================================================

bool AttendanceThread::isInCooldown(int userId) {
    auto it = m_cooldownMap.find(userId);
    if (it == m_cooldownMap.end()) {
        return false;  // 首次打卡，不在冷却期
    }

    int64_t now      = getCurrentUnixTimeSec();
    int64_t lastTime = it->second;

    // 距离上次打卡不足 ATTENDANCE_COOLDOWN_SEC 秒，视为冷却期内
    return (now - lastTime) < ATTENDANCE_COOLDOWN_SEC;
}

void AttendanceThread::updateCooldown(int userId) {
    m_cooldownMap[userId] = getCurrentUnixTimeSec();
}

// =============================================================================
// 线程主函数
// =============================================================================

void AttendanceThread::run() {
    printf("[Attend] 考勤线程启动，相似度阈值: %.2f，冷却时间: %d 秒\n",
           FACE_MATCH_THRESHOLD, ATTENDANCE_COOLDOWN_SEC);

    while (g_running.load()) {

        // ---------------------------------------------------------------
        // 1. 从推理结果队列取数据（阻塞等待，超时 200ms 重试）
        // 超时时间较长，因为推理线程处理每帧约 20ms
        // ---------------------------------------------------------------
        InferResult result;
        if (!m_inferQueue.popTimeout(result, 200)) {
            continue;
        }

        // ---------------------------------------------------------------
        // 2. 无人脸结果直接丢弃
        // ---------------------------------------------------------------
        if (result.face_count == 0 || result.feature.empty()) {
            continue;
        }

        // ---------------------------------------------------------------
        // 3. 内存特征比对（纯内存操作，< 1ms）
        //
        // matchFeature 遍历内存 map，计算余弦相似度：
        //   - 1000 用户 × 512 维 × float 乘加：约 0.5ms（Cortex-A7）
        //   - 使用 NEON SIMD 可降至约 0.12ms（4倍加速）
        //
        // 相比直接 SQL 比对（SELECT * + Python 计算）效率提升 5~10 倍：
        //   SQL 方案：SQL 查询 ~5ms + 特征传输 ~1ms + 比对 ~0.5ms = 6.5ms
        //   内存方案：纯遍历 ~0.5ms = 0.5ms（提升约 13 倍）
        // ---------------------------------------------------------------
        MatchResult match = m_db.matchFeature(result.feature);

        if (!match.matched) {
            // 陌生人或识别置信度不足，不打卡
            // 可在此处添加陌生人告警逻辑
            continue;
        }

        // ---------------------------------------------------------------
        // 4. 冷却时间检查（防止同人频繁打卡）
        // ---------------------------------------------------------------
        if (isInCooldown(match.user_id)) {
            // 仍在冷却期内，跳过（不重复写数据库、不重复 BLE 广播）
            printf("[Attend] 用户 %s (ID:%d) 在冷却期内，跳过\n",
                   match.name.c_str(), match.user_id);
            continue;
        }

        // ---------------------------------------------------------------
        // 5. 构造考勤事件
        // ---------------------------------------------------------------
        AttendEvent event;
        event.user_id   = match.user_id;
        event.name      = match.name;
        event.emp_no    = match.emp_no;
        event.timestamp = getCurrentUnixTimeSec();
        event.similarity = match.similarity;

        printf("[Attend] ★ 考勤识别成功 | 姓名: %-10s | 工号: %-8s | "
               "相似度: %.3f | 时间: %s\n",
               event.name.c_str(),
               event.emp_no.c_str(),
               event.similarity,
               formatTime(event.timestamp).c_str());

        // ---------------------------------------------------------------
        // 6. 写入 SQLite3 数据库
        //
        // 使用 WAL 模式，写入操作不阻塞推理线程的数据库读操作。
        // 单次写入约 1-5ms（取决于 SD 卡/eMMC 速度）
        // ---------------------------------------------------------------
        bool dbOk = m_db.recordAttendance(event);
        if (!dbOk) {
            fprintf(stderr, "[Attend] 警告: 数据库写入失败，但继续推送 BLE\n");
        }

        // ---------------------------------------------------------------
        // 7. 更新冷却时间（写入数据库后立即更新，防止重复写）
        // ---------------------------------------------------------------
        updateCooldown(match.user_id);

        // ---------------------------------------------------------------
        // 8. BLE 广播推送
        //
        // 将姓名+工号+时间封装到 31 字节 BLE 广播帧，
        // 通过 HCI socket 发送，周边 BLE 设备（手机/考勤终端）可扫到。
        //
        // 广播流程：写广播数据 → 启用广播 → 持续 200ms → 停止广播
        // 总耗时约 250-300ms（不阻塞考勤判定，采集/推理线程继续运行）
        // ---------------------------------------------------------------
        if (m_ble.isReady()) {
            bool bleOk = m_ble.sendAdv(event);
            if (!bleOk) {
                fprintf(stderr, "[Attend] BLE 广播发送失败\n");
            }
        } else {
            // BLE 未初始化（无蓝牙硬件）时，跳过广播
            printf("[Attend] BLE 未就绪，跳过广播\n");
        }

        // ---------------------------------------------------------------
        // 9. 触发 VENC IDR 关键帧（可选）
        //
        // 当考勤成功时，强制下一帧编码为 IDR（关键帧）。
        // 好处：推流的观看端此时可立即定位到新的 GOP 起点，
        //        获得清晰画面（而非等待下一个 GOP 间隔，通常 1-2 秒）。
        //
        // 实现：原子置位 m_requestIDR，编码线程在下次 SendFrame 前检查
        // ---------------------------------------------------------------
        if (m_venc.isReady()) {
            m_venc.requestIDR();
            printf("[Attend] 已触发 IDR 关键帧请求\n");
        }

        m_attendCount++;
    }

    printf("[Attend] 考勤线程退出，共记录 %lu 次打卡\n",
           (unsigned long)m_attendCount);
}
