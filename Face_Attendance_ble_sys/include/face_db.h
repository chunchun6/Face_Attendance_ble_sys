/**
 * @file face_db.h
 * @brief SQLite3 人脸特征数据库声明
 *
 * 数据库表结构：
 *
 *   CREATE TABLE users (
 *     id           INTEGER PRIMARY KEY AUTOINCREMENT,
 *     name         TEXT    NOT NULL,         -- 姓名
 *     emp_no       TEXT    NOT NULL,         -- 工号
 *     feature_blob BLOB    NOT NULL          -- 512维特征向量（二进制）
 *   );
 *
 *   CREATE TABLE attendance (
 *     id        INTEGER PRIMARY KEY AUTOINCREMENT,
 *     user_id   INTEGER  NOT NULL,            -- 关联 users.id
 *     name      TEXT     NOT NULL,            -- 冗余存储，查询方便
 *     emp_no    TEXT     NOT NULL,
 *     timestamp INTEGER  NOT NULL,            -- Unix 时间戳（秒）
 *     similarity REAL    NOT NULL             -- 识别相似度
 *   );
 *
 * 高效比对原理：
 *   系统启动时调用 loadAllFeatures()，将 users 表所有特征向量
 *   反序列化后存入内存 map（m_featureMap）。
 *   实时比对时仅遍历内存 map，无需 SQL 查询，延迟 < 1ms（1000人）。
 *   相比每次 SQL 查询，内存比对效率提升 5~10 倍。
 */

#pragma once

#include "common.h"
#include <string>
#include <vector>
#include <unordered_map>
#include <sqlite3.h>

/**
 * @brief 用户信息（内存缓存结构）
 */
struct UserInfo {
    int         id;      ///< 数据库主键
    std::string name;    ///< 姓名
    std::string emp_no;  ///< 工号
};

/**
 * @brief 特征比对结果
 */
struct MatchResult {
    bool        matched;     ///< 是否找到匹配用户
    int         user_id;     ///< 匹配用户 ID（-1 表示未匹配）
    std::string name;        ///< 匹配用户姓名
    std::string emp_no;      ///< 工号
    float       similarity;  ///< 最大相似度值

    MatchResult() : matched(false), user_id(-1), similarity(0.0f) {}
};

/**
 * @brief 人脸特征数据库类
 *
 * 线程安全说明：
 *   - loadAllFeatures / matchFeature 可在推理线程中调用（只读）
 *   - recordAttendance 在考勤线程中调用（写入），使用 SQLite3 WAL 模式
 *   - 注册接口（addUser）应在系统初始化阶段调用，不支持并发写注册
 */
class FaceDB {
public:
    explicit FaceDB(const std::string& dbPath = DB_PATH);
    ~FaceDB();

    /**
     * @brief 打开数据库并创建表（若不存在）
     * @return true 成功，false 失败
     */
    bool open();

    /**
     * @brief 启动时加载所有用户特征到内存
     *
     * 执行 SQL：SELECT id, name, emp_no, feature_blob FROM users
     * 将 feature_blob（BLOB）反序列化为 std::vector<float>
     * 存入 m_featureMap[user_id] 和 m_userInfoMap[user_id]
     *
     * 性能：1000 用户约需 50ms（特征数据 1000 * 512 * 4 = 2MB）
     *
     * @return 加载的用户数量
     */
    int loadAllFeatures();

    /**
     * @brief 在内存中比对人脸特征（余弦相似度）
     *
     * 遍历 m_featureMap，计算输入特征与所有注册特征的余弦相似度：
     *   similarity = dot(a, b) / (|a| * |b|)
     * 返回相似度最高的用户。若最高相似度 < FACE_MATCH_THRESHOLD，
     * 则认为未识别（陌生人）。
     *
     * 复杂度：O(N * D)，N=用户数，D=特征维度（512）
     * 1000人 * 512维：约 0.5ms（ARM Cortex-A7，可用 NEON 加速）
     *
     * @param feature 待比对的 512 维特征向量（必须 L2 归一化）
     * @return 比对结果
     */
    MatchResult matchFeature(const std::vector<float>& feature);

    /**
     * @brief 记录考勤打卡到数据库
     *
     * 插入到 attendance 表：
     *   INSERT INTO attendance (user_id, name, emp_no, timestamp, similarity)
     *   VALUES (?, ?, ?, ?, ?)
     *
     * 使用 SQLite3 WAL（Write-Ahead Logging）模式，写入速度更快，
     * 不阻塞同时进行的读操作。
     *
     * @param event 考勤事件（来自 AttendanceThread）
     * @return true 写入成功
     */
    bool recordAttendance(const AttendEvent& event);

    /**
     * @brief 注册新用户（添加到 users 表 + 内存 map）
     *
     * 将 std::vector<float> 特征序列化为 BLOB 存入数据库。
     * 同时更新内存 m_featureMap，注册后立即生效。
     *
     * @param name    用户姓名
     * @param emp_no  工号
     * @param feature 512 维特征向量
     * @return 新用户的 ID（>0），失败返回 -1
     */
    int addUser(const std::string& name,
                const std::string& emp_no,
                const std::vector<float>& feature);

    /// 获取当前内存中已加载的用户数
    size_t getUserCount() const { return m_featureMap.size(); }

    /// 关闭数据库连接
    void close();

private:
    /**
     * @brief 余弦相似度计算（内联优化）
     *
     * 由于特征向量已 L2 归一化，余弦相似度 = 点积。
     * 在 RV1126 上可使用 ARM NEON 指令加速：
     *   vld1q_f32 / vmulq_f32 / vpaddq_f32
     *
     * @param a 特征向量 A（已归一化，长度 FACE_FEATURE_DIM）
     * @param b 特征向量 B（已归一化）
     * @return 余弦相似度 [-1.0, 1.0]（归一化后等于点积）
     */
    float cosineSimilarity(const std::vector<float>& a,
                           const std::vector<float>& b);

    std::string m_dbPath;   ///< 数据库文件路径
    sqlite3*    m_db;       ///< SQLite3 连接句柄

    /// 内存特征表：user_id → 特征向量（核心加速结构）
    std::unordered_map<int, std::vector<float>> m_featureMap;

    /// 用户信息表：user_id → UserInfo
    std::unordered_map<int, UserInfo> m_userInfoMap;
};
