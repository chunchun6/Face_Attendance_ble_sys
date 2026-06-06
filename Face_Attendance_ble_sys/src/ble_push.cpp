/**
 * @file ble_push.cpp
 * @brief BLE 低功耗蓝牙考勤广播实现
 *
 * 实现原理：
 *   直接操作 Linux BlueZ HCI（Host Controller Interface）层，
 *   发送 LE Advertising 命令到蓝牙控制器。
 *   无需建立连接（Connection-less），延迟极低（< 10ms 到硬件）。
 *
 * 依赖：
 *   libbluetooth-dev（BlueZ 开发库）
 *   头文件：<bluetooth/bluetooth.h> <bluetooth/hci.h> <bluetooth/hci_lib.h>
 *
 * 模拟模式（USE_MOCK_BLE）：
 *   在无蓝牙硬件的环境下，打印广播帧内容到标准输出。
 *
 * HCI 命令格式（BT Core Spec 4.0 LE 部分）：
 *   HCI_LE_Set_Advertising_Data (OGF=0x08, OCF=0x0008)
 *   HCI_LE_Set_Advertise_Enable (OGF=0x08, OCF=0x000A)
 */

#include "ble_push.h"
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <thread>
#include <chrono>

// 根据编译宏决定是否使用真实 BlueZ API
#ifndef USE_MOCK_BLE
// 真实 BlueZ 头文件（ARM 目标板环境）
extern "C" {
#include <bluetooth/bluetooth.h>
#include <bluetooth/hci.h>
#include <bluetooth/hci_lib.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <unistd.h>
}
#else
// 模拟模式：仅需 unistd.h 的 close()
#include <unistd.h>
#endif

// =============================================================================
// HCI 命令 OpCode 常量（BT Core Spec Vol4 PartE）
// =============================================================================
// OGF（Opcode Group Field）：LE Controller Commands = 0x08
#define HCI_OGF_LE_CTL              0x08

// OCF（Opcode Command Field）
#define HCI_OCF_LE_SET_ADV_PARAMS   0x0006   // 设置广播参数
#define HCI_OCF_LE_SET_ADV_DATA     0x0008   // 设置广播数据
#define HCI_OCF_LE_SET_ADV_ENABLE   0x000A   // 启用/停止广播

// 广播间隔（单位：0.625ms，0x00A0 = 100ms）
#define BLE_ADV_INTERVAL_MIN        0x00A0   // 100ms
#define BLE_ADV_INTERVAL_MAX        0x00A0   // 100ms

// 广播类型：ADV_NONCONN_IND（不可连接无定向广播）
#define BLE_ADV_TYPE_NONCONN        0x03

// 自定义厂商 ID（2字节，小端序，测试用 0xFFFF，上线时注册真实厂商 ID）
#define VENDOR_ID_LO                0xFF
#define VENDOR_ID_HI                0xFF

// 帧类型标识：0x01 = 考勤打卡
#define FRAME_TYPE_ATTENDANCE       0x01

// =============================================================================
// 构造 / 析构
// =============================================================================

BlePush::BlePush(int hciDevId)
    : m_hciDevId(hciDevId)
    , m_sockFd(-1)
{
}

BlePush::~BlePush() {
    close();
}

// =============================================================================
// 初始化 HCI Socket
// =============================================================================

bool BlePush::init() {
#ifdef USE_MOCK_BLE
    // 模拟模式：直接标记为就绪（sockFd 设为 0 表示模拟）
    m_sockFd = 0;
    printf("[BLE] 模拟模式：BLE 广播初始化成功（hci%d）\n", m_hciDevId);
    return true;
#else
    // -------------------------------------------------------------------
    // 真实 BlueZ 实现
    //
    // 1. 打开 HCI RAW socket（需要 root 权限或 CAP_NET_RAW capability）
    //    在 RV1126 上需要：sudo setcap cap_net_raw+eip /opt/face_attendance/bin/face_attendance
    //    或以 root 运行
    // -------------------------------------------------------------------
    m_sockFd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (m_sockFd < 0) {
        perror("[BLE] socket(AF_BLUETOOTH) 失败");
        return false;
    }

    // 2. 绑定到指定 HCI 设备（hci0 或 hci1）
    struct sockaddr_hci addr;
    memset(&addr, 0, sizeof(addr));
    addr.hci_family  = AF_BLUETOOTH;
    addr.hci_dev     = m_hciDevId;
    addr.hci_channel = HCI_CHANNEL_RAW;

    if (bind(m_sockFd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("[BLE] bind HCI socket 失败");
        ::close(m_sockFd);
        m_sockFd = -1;
        return false;
    }

    // 3. 设置 BLE 广播参数
    //    参数格式参考 BT Core Spec Vol4 PartE Section 7.8.5
    struct {
        uint16_t interval_min;   // 最小广播间隔
        uint16_t interval_max;   // 最大广播间隔
        uint8_t  type;           // 广播类型（ADV_NONCONN_IND）
        uint8_t  own_addr_type;  // 本机地址类型（0=公共地址）
        uint8_t  peer_addr_type; // 对端地址类型（未使用）
        uint8_t  peer_addr[6];   // 对端地址（未使用）
        uint8_t  channel_map;    // 广播信道映射（0x07=三个信道都用）
        uint8_t  filter;         // 过滤策略（0=不过滤）
    } adv_params = {
        htobs(BLE_ADV_INTERVAL_MIN),
        htobs(BLE_ADV_INTERVAL_MAX),
        BLE_ADV_TYPE_NONCONN,
        0x00, 0x00,
        {0, 0, 0, 0, 0, 0},
        0x07, 0x00
    };

    if (hciSendCmd(HCI_OGF_LE_CTL, HCI_OCF_LE_SET_ADV_PARAMS,
                    sizeof(adv_params), &adv_params) < 0) {
        fprintf(stderr, "[BLE] 设置广播参数失败\n");
        ::close(m_sockFd);
        m_sockFd = -1;
        return false;
    }

    printf("[BLE] 初始化成功，设备 hci%d，广播间隔 %dms\n",
           m_hciDevId, BLE_ADV_INTERVAL_MIN * 625 / 1000);
    return true;
#endif
}

// =============================================================================
// 封装广播数据帧（31字节）
// =============================================================================

BleAdvFrame BlePush::packAdvFrame(const AttendEvent& event) {
    BleAdvFrame frame;
    uint8_t* d = frame.data;
    int pos = 0;

    // -------------------------------------------------------------------
    // BLE 广播帧结构（AD Structure）：
    //   每个 AD 单元：[长度(1B)] [类型(1B)] [数据(长度-1 字节)]
    //
    // 本实现使用一个 Manufacturer Specific Data（type=0xFF）AD 单元
    // -------------------------------------------------------------------

    // 预留 length 字节（[pos=0]）
    int lenPos = pos++;

    // AD Type = 0xFF（厂商自定义数据，最通用）
    d[pos++] = 0xFF;

    // 厂商 ID（2字节小端序）
    d[pos++] = VENDOR_ID_LO;  // 低字节
    d[pos++] = VENDOR_ID_HI;  // 高字节

    // 帧类型（1字节）
    d[pos++] = FRAME_TYPE_ATTENDANCE;

    // user_id（4字节小端序）
    uint32_t uid = static_cast<uint32_t>(event.user_id);
    d[pos++] = (uid >>  0) & 0xFF;
    d[pos++] = (uid >>  8) & 0xFF;
    d[pos++] = (uid >> 16) & 0xFF;
    d[pos++] = (uid >> 24) & 0xFF;

    // 时间戳低32位（4字节小端序）
    // 低32位对应约 136 年周期，2026年内不会溢出
    uint32_t ts = static_cast<uint32_t>(event.timestamp & 0xFFFFFFFF);
    d[pos++] = (ts >>  0) & 0xFF;
    d[pos++] = (ts >>  8) & 0xFF;
    d[pos++] = (ts >> 16) & 0xFF;
    d[pos++] = (ts >> 24) & 0xFF;

    // 姓名（UTF-8，最多填满 31 字节帧）
    // 31字节总帧 - 已使用(pos=10) - length字节(1) = 最多20字节名字
    // 中文3字节/字，最多填 6 个汉字
    int nameMaxLen = 31 - pos - 1;  // 留1字节给 length 字段本身
    const std::string& name = event.name;
    int nameCopy = (int)name.size() < nameMaxLen ? (int)name.size() : nameMaxLen;
    memcpy(d + pos, name.c_str(), nameCopy);
    pos += nameCopy;

    // 回填长度字段（AD 单元总长度 = 类型+数据，不含 length 字节本身）
    d[lenPos] = static_cast<uint8_t>(pos - lenPos - 1);

    frame.length = static_cast<uint8_t>(pos);

    return frame;
}

// =============================================================================
// 发送 HCI 命令
// =============================================================================

int BlePush::hciSendCmd(uint16_t ogf, uint16_t ocf,
                         uint8_t plen, const void* param) {
#ifdef USE_MOCK_BLE
    // 模拟模式：打印命令信息
    printf("[BLE] HCI cmd: OGF=0x%02X OCF=0x%04X len=%d\n", ogf, ocf, plen);
    return 0;
#else
    // -------------------------------------------------------------------
    // 真实 BlueZ API：
    //   hci_send_cmd(int dd, uint16_t ogf, uint16_t ocf,
    //                uint8_t plen, void *param)
    //
    // 等价于直接写 HCI 命令帧到 socket：
    //   [4字节HCI头: type(1)+opcode(2)+plen(1)] + [参数]
    //
    // 参考：bluez/lib/hci.c hci_send_cmd()
    // -------------------------------------------------------------------
    return hci_send_cmd(m_sockFd, ogf, ocf, plen, (void*)param);
#endif
}

// =============================================================================
// 发送 BLE 广播
// =============================================================================

bool BlePush::sendAdv(const AttendEvent& event) {
    // 封装广播帧
    BleAdvFrame frame = packAdvFrame(event);

#ifdef USE_MOCK_BLE
    // -------------------------------------------------------------------
    // 模拟模式：打印广播帧内容
    // -------------------------------------------------------------------
    printf("[BLE] 发送广播帧 (user=%d, name=%s, ts=%lld, len=%d)\n",
           event.user_id, event.name.c_str(),
           (long long)event.timestamp, frame.length);
    printf("[BLE] 帧内容(HEX): ");
    for (int i = 0; i < frame.length; i++) {
        printf("%02X ", frame.data[i]);
    }
    printf("\n");

    // 模拟广播等待时间（200ms）
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    return true;
#else
    // -------------------------------------------------------------------
    // 真实 BlueZ 实现
    // -------------------------------------------------------------------

    // 1. 构造 HCI LE Set Advertising Data 命令参数（39字节固定格式）
    //    参考 BT Core Spec Vol4 PartE Section 7.8.7
    struct {
        uint8_t length;         // 广播数据长度（0-31）
        uint8_t data[31];       // 广播数据
    } adv_data_param;

    memset(&adv_data_param, 0, sizeof(adv_data_param));
    adv_data_param.length = frame.length;
    memcpy(adv_data_param.data, frame.data, frame.length);

    // 2. 设置广播数据
    if (hciSendCmd(HCI_OGF_LE_CTL, HCI_OCF_LE_SET_ADV_DATA,
                    sizeof(adv_data_param), &adv_data_param) < 0) {
        perror("[BLE] HCI_LE_SET_ADV_DATA 失败");
        return false;
    }

    // 3. 启动广播（enable = 0x01）
    uint8_t enable = 0x01;
    if (hciSendCmd(HCI_OGF_LE_CTL, HCI_OCF_LE_SET_ADV_ENABLE,
                    1, &enable) < 0) {
        perror("[BLE] HCI_LE_SET_ADV_ENABLE(1) 失败");
        return false;
    }

    // 4. 持续广播 200ms（确保周边设备在扫描窗口内至少收到 1 次广播）
    //    广播间隔 100ms，200ms = 2 个广播周期
    //    考勤线程在此期间阻塞，但采集/推理线程不受影响（独立线程）
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // 5. 停止广播（enable = 0x00）
    enable = 0x00;
    if (hciSendCmd(HCI_OGF_LE_CTL, HCI_OCF_LE_SET_ADV_ENABLE,
                    1, &enable) < 0) {
        perror("[BLE] HCI_LE_SET_ADV_ENABLE(0) 失败");
        return false;
    }

    printf("[BLE] 广播完成: user=%d, name=%s\n",
           event.user_id, event.name.c_str());
    return true;
#endif
}

// =============================================================================
// 关闭 HCI Socket
// =============================================================================

void BlePush::close() {
#ifndef USE_MOCK_BLE
    if (m_sockFd > 0) {
        ::close(m_sockFd);
    }
#endif
    m_sockFd = -1;
}
