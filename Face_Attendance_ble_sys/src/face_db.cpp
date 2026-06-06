/**
 * @file face_db.cpp
 * @brief SQLite3 人脸特征数据库实现
 *
 * 关键实现：
 *   1. BLOB 序列化：将 float[] 直接按内存布局存为二进制 BLOB
 *   2. 内存加速：启动时全量加载，比对时纯内存操作
 *   3. WAL 模式：并发读写不互相阻塞
 *   4. 余弦相似度：归一化后等价于点积，可用 NEON 加速
 */

#include "face_db.h"
#include <cstring>
#include <cmath>
#include <cstdio>
#include <stdexcept>

// =============================================================================
// 建表 SQL
// =============================================================================
static const char* SQL_CREATE_USERS = R"(
    CREATE TABLE IF NOT EXISTS users (
        id           INTEGER PRIMARY KEY AUTOINCREMENT,
        name         TEXT    NOT NULL,
        emp_no       TEXT    NOT NULL DEFAULT '',
        feature_blob BLOB    NOT NULL
    );
)";

static const char* SQL_CREATE_ATTENDANCE = R"(
    CREATE TABLE IF NOT EXISTS attendance (
        id         INTEGER PRIMARY KEY AUTOINCREMENT,
        user_id    INTEGER NOT NULL,
        name       TEXT    NOT NULL,
        emp_no     TEXT    NOT NULL DEFAULT '',
        timestamp  INTEGER NOT NULL,
        similarity REAL    NOT NULL
    );
    CREATE INDEX IF NOT EXISTS idx_attendance_user ON attendance(user_id);
    CREATE INDEX IF NOT EXISTS idx_attendance_ts   ON attendance(timestamp);
)";

// =============================================================================
// 构造 / 析构
// =============================================================================

FaceDB::FaceDB(const std::string& dbPath)
    : m_dbPath(dbPath), m_db(nullptr) {
}

FaceDB::~FaceDB() {
    close();
}

// =============================================================================
// 打开数据库
// =============================================================================

bool FaceDB::open() {
    // sqlite3_open_v2 支持更多选项
    // SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE：读写且自动创建
    int rc = sqlite3_open_v2(
        m_dbPath.c_str(),
        &m_db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
        nullptr
    );

    if (rc != SQLITE_OK) {
        fprintf(stderr, "[FaceDB] 打开数据库失败: %s\n", sqlite3_errmsg(m_db));
        return false;
    }

    // 启用 WAL（Write-Ahead Logging）模式
    // WAL 优势：读写不互相阻塞，写入速度更快（约提升 2~5 倍）
    // 适合场景：考勤写入频率低，推理线程读 map 不涉及 SQL
    sqlite3_exec(m_db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);

    // 设置同步模式为 NORMAL（WAL 模式下 NORMAL 已足够安全）
    sqlite3_exec(m_db, "PRAGMA synchronous=NORMAL;", nullptr, nullptr, nullptr);

    // 设置 busy 超时，避免写入时锁冲突直接报错
    sqlite3_busy_timeout(m_db, 3000);  // 3 秒超时

    // 创建 users 表
    char* errMsg = nullptr;
    rc = sqlite3_exec(m_db, SQL_CREATE_USERS, nullptr, nullptr, &errMsg);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[FaceDB] 创建 users 表失败: %s\n", errMsg);
        sqlite3_free(errMsg);
        return false;
    }

    // 创建 attendance 表和索引
    rc = sqlite3_exec(m_db, SQL_CREATE_ATTENDANCE, nullptr, nullptr, &errMsg);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[FaceDB] 创建 attendance 表失败: %s\n", errMsg);
        sqlite3_free(errMsg);
        return false;
    }

    printf("[FaceDB] 数据库打开成功: %s\n", m_dbPath.c_str());
    return true;
}

// =============================================================================
// 启动时加载所有特征到内存
// =============================================================================

int FaceDB::loadAllFeatures() {
    if (!m_db) {
        fprintf(stderr, "[FaceDB] 数据库未打开\n");
        return -1;
    }

    m_featureMap.clear();
    m_userInfoMap.clear();

    // 查询所有注册用户的特征向量
    const char* sql = "SELECT id, name, emp_no, feature_blob FROM users;";
    sqlite3_stmt* stmt = nullptr;

    int rc = sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[FaceDB] SQL prepare 失败: %s\n", sqlite3_errmsg(m_db));
        return -1;
    }

    int count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        // 读取字段
        int         uid     = sqlite3_column_int(stmt, 0);
        const char* name    = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        const char* emp_no  = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));

        // 读取 BLOB（特征向量）
        // BLOB 存储格式：float[] 的内存直接转储（小端序）
        // 大小必须等于 FACE_FEATURE_DIM * sizeof(float)
        const void* blob     = sqlite3_column_blob(stmt, 3);
        int         blobSize = sqlite3_column_bytes(stmt, 3);

        if (!blob || blobSize != FACE_FEATURE_DIM * (int)sizeof(float)) {
            fprintf(stderr, "[FaceDB] 用户 %d (%s) 特征维度异常: %d bytes\n",
                    uid, name, blobSize);
            continue;
        }

        // 将 BLOB 反序列化为 std::vector<float>
        // memcpy 安全地从 void* 拷贝到 float*
        std::vector<float> feature(FACE_FEATURE_DIM);
        memcpy(feature.data(), blob, blobSize);

        // 存入内存 map（O(1) 插入）
        m_featureMap[uid] = std::move(feature);

        // 存储用户信息
        UserInfo info;
        info.id     = uid;
        info.name   = name   ? name   : "";
        info.emp_no = emp_no ? emp_no : "";
        m_userInfoMap[uid] = std::move(info);

        count++;
    }

    sqlite3_finalize(stmt);

    printf("[FaceDB] 成功加载 %d 个用户特征到内存\n", count);
    printf("[FaceDB] 内存占用约 %.1f KB（%d 用户 × %d 维 × 4 字节）\n",
           count * FACE_FEATURE_DIM * 4.0f / 1024.0f, count, FACE_FEATURE_DIM);
    return count;
}

// =============================================================================
// 余弦相似度（内存比对核心函数）
// =============================================================================

float FaceDB::cosineSimilarity(const std::vector<float>& a,
                                const std::vector<float>& b) {
    // 特征向量已在 ROCKX 推理时完成 L2 归一化（|a|=1, |b|=1）
    // 因此余弦相似度 = 点积（不需要除以模长，节省计算量）
    //
    // 在 RV1126 ARM Cortex-A7 上，可用 NEON SIMD 加速：
    //   float32x4_t va = vld1q_f32(a.data() + i);   // 加载4个 float
    //   float32x4_t vb = vld1q_f32(b.data() + i);
    //   float32x4_t vr = vmulq_f32(va, vb);          // 逐元素乘法
    //   sum = vaddvq_f32(vr);                         // 水平加法求和
    // 使用 NEON 可将 512 维点积计算速度提升约 4 倍

    float dot = 0.0f;
    const float* pa = a.data();
    const float* pb = b.data();

    // 循环展开（每次处理 4 个元素），利用编译器自动向量化
    size_t n = FACE_FEATURE_DIM;
    for (size_t i = 0; i < n; i++) {
        dot += pa[i] * pb[i];
    }
    return dot;
}

// =============================================================================
// 内存特征比对（考勤线程调用）
// =============================================================================

MatchResult FaceDB::matchFeature(const std::vector<float>& feature) {
    MatchResult result;

    if (m_featureMap.empty()) {
        fprintf(stderr, "[FaceDB] 内存特征库为空，请先调用 loadAllFeatures()\n");
        return result;
    }

    float maxSim     = -1.0f;
    int   bestUserId = -1;

    // 遍历所有内存中的注册特征，找最大相似度
    // 复杂度 O(N)，N=用户数，无 SQL 开销，延迟 < 1ms（1000人以内）
    for (const auto& kv : m_featureMap) {
        float sim = cosineSimilarity(feature, kv.second);
        if (sim > maxSim) {
            maxSim     = sim;
            bestUserId = kv.first;
        }
    }

    result.similarity = maxSim;

    // 阈值判断：相似度 >= FACE_MATCH_THRESHOLD 才视为识别成功
    if (maxSim >= FACE_MATCH_THRESHOLD && bestUserId >= 0) {
        result.matched   = true;
        result.user_id   = bestUserId;

        auto it = m_userInfoMap.find(bestUserId);
        if (it != m_userInfoMap.end()) {
            result.name   = it->second.name;
            result.emp_no = it->second.emp_no;
        }
    }

    return result;
}

// =============================================================================
// 记录考勤到 SQLite3
// =============================================================================

bool FaceDB::recordAttendance(const AttendEvent& event) {
    if (!m_db) return false;

    const char* sql = R"(
        INSERT INTO attendance (user_id, name, emp_no, timestamp, similarity)
        VALUES (?, ?, ?, ?, ?);
    )";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[FaceDB] recordAttendance prepare 失败: %s\n",
                sqlite3_errmsg(m_db));
        return false;
    }

    // 绑定参数（使用 ? 占位符，防止 SQL 注入）
    sqlite3_bind_int(stmt,  1, event.user_id);
    sqlite3_bind_text(stmt, 2, event.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, event.emp_no.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, event.timestamp);
    sqlite3_bind_double(stmt, 5, static_cast<double>(event.similarity));

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        fprintf(stderr, "[FaceDB] 写入考勤记录失败: %s\n", sqlite3_errmsg(m_db));
        return false;
    }

    return true;
}

// =============================================================================
// 注册新用户
// =============================================================================

int FaceDB::addUser(const std::string& name,
                     const std::string& emp_no,
                     const std::vector<float>& feature) {
    if (!m_db) return -1;

    if ((int)feature.size() != FACE_FEATURE_DIM) {
        fprintf(stderr, "[FaceDB] 特征维度错误: 期望 %d，实际 %zu\n",
                FACE_FEATURE_DIM, feature.size());
        return -1;
    }

    const char* sql = R"(
        INSERT INTO users (name, emp_no, feature_blob) VALUES (?, ?, ?);
    )";

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[FaceDB] addUser prepare 失败: %s\n", sqlite3_errmsg(m_db));
        return -1;
    }

    sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, emp_no.c_str(), -1, SQLITE_TRANSIENT);

    // 将 float[] 序列化为 BLOB：直接按内存布局存储
    // 大小 = FACE_FEATURE_DIM * sizeof(float) = 512 * 4 = 2048 字节
    sqlite3_bind_blob(stmt, 3,
                      feature.data(),
                      FACE_FEATURE_DIM * sizeof(float),
                      SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        fprintf(stderr, "[FaceDB] 插入用户失败: %s\n", sqlite3_errmsg(m_db));
        return -1;
    }

    // 获取新插入行的 rowid（即 user_id）
    int newId = static_cast<int>(sqlite3_last_insert_rowid(m_db));

    // 同步更新内存 map，注册后立即可用于比对
    m_featureMap[newId] = feature;

    UserInfo info;
    info.id     = newId;
    info.name   = name;
    info.emp_no = emp_no;
    m_userInfoMap[newId] = std::move(info);

    printf("[FaceDB] 新用户注册成功: id=%d, name=%s, emp_no=%s\n",
           newId, name.c_str(), emp_no.c_str());
    return newId;
}

// =============================================================================
// 关闭数据库
// =============================================================================

void FaceDB::close() {
    if (m_db) {
        // WAL 模式下关闭前执行 checkpoint，将 WAL 文件合并到主数据库
        sqlite3_exec(m_db, "PRAGMA wal_checkpoint(FULL);", nullptr, nullptr, nullptr);
        sqlite3_close(m_db);
        m_db = nullptr;
        printf("[FaceDB] 数据库已关闭\n");
    }
}
