/**
 * @file main.cpp
 * @brief 人脸考勤打卡与视频推流系统主入口
 *
 * 系统架构（多线程流水线）：
 *
 *   ┌─────────────────────────────────────────────────────────────────────┐
 *   │                        多线程流水线                                  │
 *   │                                                                     │
 *   │  [摄像头] ──→ CaptureThread ──┬──→ frameQueue ──→ InferenceThread   │
 *   │                               │                       │             │
 *   │                               └──→ vencQueue          ↓            │
 *   │                                       │          inferQueue         │
 *   │                                       │               │             │
 *   │                                       ↓               ↓             │
 *   │                               VencRtmp Thread  AttendanceThread    │
 *   │                               (VENC+RTMP推流)  (SQLite+BLE推送)    │
 *   └─────────────────────────────────────────────────────────────────────┘
 *
 * 线程说明：
 *   - 采集线程（t_capture）：负责从摄像头读帧，分发到两个下游队列
 *   - 推理线程（t_infer）：  负责 ROCKX 人脸检测 + 特征提取
 *   - 考勤线程（t_attend）： 负责特征比对、记录、BLE推送
 *   - 推流线程（t_venc）：   负责 VENC 硬件编码 + RTMP 推流（与考勤并行）
 *
 * 优雅退出：
 *   接收 SIGINT / SIGTERM 信号后设置 g_running=false，
 *   所有队列 shutdown()，各线程正常退出并 join。
 */

#include "common.h"
#include "safe_queue.h"
#include "capture_thread.h"
#include "inference_thread.h"
#include "attendance_thread.h"
#include "face_db.h"
#include "ble_push.h"
#include "venc_rtmp.h"

#include <thread>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>

// =============================================================================
// 全局退出标志（各线程检查此标志决定是否退出）
// 在 capture_thread.cpp 中定义（也是第一个初始化全局量的翻译单元）
// =============================================================================
// std::atomic<bool> g_running{true};  // 已在 capture_thread.cpp 中定义

// =============================================================================
// 信号处理：优雅退出
// =============================================================================

static void signalHandler(int signo) {
    if (signo == SIGINT || signo == SIGTERM) {
        printf("\n[Main] 接收到信号 %d，准备退出...\n", signo);
        // 设置退出标志，各线程会在下次循环检查时退出
        g_running.store(false);
    }
}

// =============================================================================
// 预置演示数据（调试时注册几个测试用户）
// =============================================================================

static void seedDemoData(FaceDB& db) {
    // 若数据库已有用户，跳过预置
    if (db.getUserCount() > 0) {
        return;
    }

    printf("[Main] 注册演示用户...\n");

    // 生成随机归一化特征向量（演示用）
    auto makeFeature = [](int seed) {
        std::vector<float> feat(FACE_FEATURE_DIM);
        srand(seed);
        float norm = 0.0f;
        for (int i = 0; i < FACE_FEATURE_DIM; i++) {
            feat[i] = (float)(rand() % 1000 - 500) / 500.0f;
            norm += feat[i] * feat[i];
        }
        norm = sqrtf(norm);
        for (int i = 0; i < FACE_FEATURE_DIM; i++) feat[i] /= norm;
        return feat;
    };

    db.addUser("张三", "EMP001", makeFeature(42));
    db.addUser("李四", "EMP002", makeFeature(137));
    db.addUser("王五", "EMP003", makeFeature(256));
    db.addUser("赵六", "EMP004", makeFeature(1024));

    printf("[Main] 已注册 %zu 个演示用户\n", db.getUserCount());
}

// =============================================================================
// 打印系统信息
// =============================================================================

static void printSystemInfo() {
    printf("╔══════════════════════════════════════════════════════════════╗\n");
    printf("║        RV1126 人脸考勤打卡与视频推流系统 v1.0.0              ║\n");
    printf("╠══════════════════════════════════════════════════════════════╣\n");
    printf("║  摄像头设备: %-47s║\n", CAMERA_DEVICE);
    printf("║  采集分辨率: %dx%d @ %dfps%-26s║\n",
           FRAME_WIDTH, FRAME_HEIGHT, TARGET_FPS, "");
    printf("║  RTMP 地址:  %-47s║\n", RTMP_URL);
    printf("║  数据库路径: %-47s║\n", DB_PATH);
    printf("║  识别阈值:   %-5.2f（余弦相似度）%-31s║\n",
           FACE_MATCH_THRESHOLD, "");
    printf("║  冷却时间:   %-47s║\n", "60 秒/人");
#ifdef USE_MOCK_ROCKX
    printf("║  运行模式:   %-47s║\n", "[模拟] ROCKX/VENC/BLE 均使用模拟接口");
#else
    printf("║  运行模式:   %-47s║\n", "[真实] RV1126 硬件 NPU/VENC/BLE");
#endif
    printf("╚══════════════════════════════════════════════════════════════╝\n");
}

// =============================================================================
// 主函数
// =============================================================================

int main(int argc, char* argv[]) {
    (void)argc; (void)argv;

    printSystemInfo();

    // 注册信号处理（CTRL+C 优雅退出）
    signal(SIGINT,  signalHandler);
    signal(SIGTERM, signalHandler);

    // =========================================================================
    // 1. 初始化人脸数据库
    // =========================================================================
    printf("\n[Main] 初始化人脸数据库...\n");

    FaceDB faceDb(DB_PATH);
    if (!faceDb.open()) {
        fprintf(stderr, "[Main] 数据库打开失败，退出\n");
        return 1;
    }

    // 预置演示数据（真实部署时删除此调用）
    seedDemoData(faceDb);

    // 启动时一次性加载所有特征到内存
    // 此操作约 50ms（1000 用户），在线程启动前完成
    int userCount = faceDb.loadAllFeatures();
    if (userCount < 0) {
        fprintf(stderr, "[Main] 特征加载失败，退出\n");
        return 1;
    }
    printf("[Main] 内存特征库就绪，共 %d 个注册用户\n", userCount);

    // =========================================================================
    // 2. 初始化 BLE
    // =========================================================================
    printf("[Main] 初始化 BLE 广播...\n");

    BlePush ble(0);  // hci0
    bool bleOk = ble.init();
    if (!bleOk) {
        // BLE 初始化失败不影响系统运行，仅跳过广播
        fprintf(stderr, "[Main] 警告: BLE 初始化失败，广播功能不可用\n");
    }

    // =========================================================================
    // 3. 创建线程间队列
    // =========================================================================
    printf("[Main] 创建线程间队列...\n");

    // 帧队列：采集线程 → 推理线程
    SafeQueue<FrameData>   frameQueue(FRAME_QUEUE_MAX_SIZE);

    // 推理结果队列：推理线程 → 考勤线程
    SafeQueue<InferResult> inferQueue(INFER_QUEUE_MAX_SIZE);

    // 编码队列：采集线程 → VENC 推流线程
    SafeQueue<FrameData>   vencQueue(VENC_QUEUE_MAX_SIZE);

    printf("[Main] 队列创建完成（帧:%zu 推理:%zu 编码:%zu）\n",
           FRAME_QUEUE_MAX_SIZE, INFER_QUEUE_MAX_SIZE, VENC_QUEUE_MAX_SIZE);

    // =========================================================================
    // 4. 初始化 VENC + RTMP 推流
    // =========================================================================
    printf("[Main] 初始化 VENC 编码器和 RTMP 推流...\n");

    VencRtmp venc(vencQueue, RTMP_URL);
    bool vencOk = venc.init(FRAME_WIDTH, FRAME_HEIGHT, TARGET_FPS, VENC_BITRATE);
    if (!vencOk) {
        fprintf(stderr, "[Main] 警告: VENC/RTMP 初始化失败，推流功能不可用\n");
        // 推流失败不影响考勤，继续运行
    }

    // =========================================================================
    // 5. 初始化推理线程
    //    推理线程在构造时加载 ROCKX 模型（约 500ms-2s，取决于 NPU 速度）
    // =========================================================================
    printf("[Main] 加载 ROCKX 推理模型...\n");

    InferenceThread inferThread(frameQueue, inferQueue);
    printf("[Main] ROCKX 模型加载完成\n");

    // =========================================================================
    // 6. 创建各线程对象
    // =========================================================================
    CaptureThread    captureThread(frameQueue, vencQueue);
    AttendanceThread attendThread(inferQueue, faceDb, ble, venc);

    // =========================================================================
    // 7. 启动所有线程
    //
    // 启动顺序：先下游，后上游（避免上游产生数据时下游未就绪）
    //   1. 考勤线程（最下游）
    //   2. 推流线程（独立下游）
    //   3. 推理线程（中游）
    //   4. 采集线程（最上游，启动后开始产生数据）
    // =========================================================================
    printf("[Main] 启动所有线程...\n");

    std::thread t_attend([&attendThread]() {
        attendThread.run();
    });

    std::thread t_venc([&venc]() {
        venc.run();
    });

    std::thread t_infer([&inferThread]() {
        inferThread.run();
    });

    // 采集线程最后启动（触发整条流水线开始运行）
    std::thread t_capture([&captureThread]() {
        captureThread.run();
    });

    printf("[Main] 所有线程启动完成\n");
    printf("[Main] 系统运行中，按 Ctrl+C 退出...\n\n");

    // =========================================================================
    // 8. 主线程等待退出信号
    //    每隔 5 秒打印一次统计信息
    // =========================================================================
    while (g_running.load()) {
        std::this_thread::sleep_for(std::chrono::seconds(5));

        if (g_running.load()) {
            printf("[Main] 运行统计 | 采集: %lu帧 | 推理队列: %zu | "
                   "考勤: %lu次 | 推流: %lu帧\n",
                   captureThread.getFrameCount(),
                   inferQueue.size(),
                   attendThread.getTotalAttendCount(),
                   venc.getSentFrameCount());
        }
    }

    // =========================================================================
    // 9. 优雅退出
    //    队列 shutdown 后，阻塞在 pop() 的线程会立即返回 false 并退出循环
    //    各线程在检测到 g_running=false 后主动退出
    // =========================================================================
    printf("[Main] 正在等待各线程退出...\n");

    // 队列已由各线程自行 shutdown，主线程只需 join
    if (t_capture.joinable()) t_capture.join();
    if (t_infer.joinable())   t_infer.join();
    if (t_attend.joinable())  t_attend.join();
    if (t_venc.joinable())    t_venc.join();

    // =========================================================================
    // 10. 清理资源
    // =========================================================================
    ble.close();
    faceDb.close();

    printf("[Main] 系统退出完成，共打卡 %lu 次，推流 %lu 帧\n",
           attendThread.getTotalAttendCount(),
           venc.getSentFrameCount());

    return 0;
}
