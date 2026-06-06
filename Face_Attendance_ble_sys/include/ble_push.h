/**
 * @file ble_push.h
 * @brief BLE 低功耗蓝牙考勤结果推送声明
 *
 * 实现原理：
 *   使用 Linux BlueZ 协议栈，通过 HCI（Host Controller Interface）Socket
 *   直接发送 BLE 广播数据帧（LE Advertising Data），无需配对连接。
 *
 *   BLE 广播 vs 经典蓝牙对比：
 *   ┌──────────────┬─────────────────┬──────────────────┐
 *   │ 指标         │ 经典蓝牙(BR/EDR) │ BLE 广播         │
 *   ├──────────────┼─────────────────┼──────────────────┤
 *   │ 连接延迟     │ 100~500ms        │ 无需连接，0ms    │
 *   │ 广播延迟     │ 不支持免连接广播  │ <10ms            │
 *   │ 功耗         │ ~30mA           │ ~0.1-3mA         │
 *   │ 有效载荷     │ 任意             │ 最大 31 字节      │
 *   └──────────────┴─────────────────┴──────────────────┘
 *
 * 自定义广播数据帧格式（31字节内）：
 *   Byte 0:     数据总长度
 *   Byte 1:     AD Type = 0xFF（厂商自定义数据）
 *   Byte 2-3:   厂商 ID（如 0xFFFF 测试用）
 *   Byte 4:     帧类型（0x01 = 考勤打卡）
 *   Byte 5-8:   工号（4字节，ASCII 或整型）
 *   Byte 9-12:  时间戳（4字节，Unix时间低32位）
 *   Byte 13-N:  姓名（UTF-8，最多 17 字节）
 *
 * BlueZ hcitool 等价命令（调试时使用）：
 *   sudo hcitool -i hci0 cmd 0x08 0x0008 1E FF FF FF 01 ...
 *   sudo hciconfig hci0 leadv 3
 *
 * 真实 API 说明：
 *   BlueZ >= 5.x 提供两种方式：
 *   1. 直接 HCI socket（本文件使用）：性能最优，延迟最低
 *   2. D-Bus API（bluez.GattManager）：更高层，但延迟略高
 */

#pragma once

#include "common.h"
#include <string>
#include <cstdint>

/**
 * @brief BLE 广播数据帧（最大 31 字节）
 */
struct BleAdvFrame {
    uint8_t data[31];  ///< 广播原始数据
    uint8_t length;    ///< 有效数据长度

    BleAdvFrame() : length(0) { memset(data, 0, sizeof(data)); }
};

/**
 * @brief BLE 广播推送类
 *
 * 使用 Linux HCI RAW Socket 与蓝牙硬件通信。
 * RV1126 板卡需连接 USB BLE 模块或板载 BT 芯片（如 AP6255）。
 */
class BlePush {
public:
    /**
     * @brief 构造函数
     * @param hciDevId HCI 设备编号，通常 hci0 对应 0
     */
    explicit BlePush(int hciDevId = 0);

    /**
     * @brief 析构函数，关闭 HCI Socket
     */
    ~BlePush();

    /**
     * @brief 初始化 HCI Socket 并使能 BLE 广播模式
     *
     * 执行步骤：
     *   1. socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI) 创建 HCI socket
     *   2. hci_get_route() 获取 HCI 设备地址
     *   3. bind() 绑定到指定 hci 设备
     *   4. 发送 HCI_LE_SET_ADV_PARAMETERS 命令（广播间隔100ms，非定向广播）
     *
     * 真实 BlueZ API：
     *   #include <bluetooth/bluetooth.h>
     *   #include <bluetooth/hci.h>
     *   #include <bluetooth/hci_lib.h>
     *
     * @return true 初始化成功
     */
    bool init();

    /**
     * @brief 发送 BLE 考勤广播帧
     *
     * 执行步骤：
     *   1. packAdvFrame() 封装考勤数据到 31 字节广播帧
     *   2. HCI_LE_SET_ADV_DATA 命令写入广播数据
     *   3. HCI_LE_SET_ADVERTISE_ENABLE(1) 启动广播
     *   4. 延迟 200ms（保证周边设备能扫到）
     *   5. HCI_LE_SET_ADVERTISE_ENABLE(0) 停止广播
     *
     * 延迟分析：
     *   广播间隔 = 100ms（ADV_NONCONN_IND 类型）
     *   单次广播持续时间约 200ms（确保覆盖 2 个广播周期）
     *   总延迟 < 300ms（相比经典蓝牙连接 500ms，延迟降低 90%）
     *
     * @param event 考勤事件（含姓名、工号、时间戳）
     * @return true 发送成功（Socket 写入成功，不保证被接收）
     */
    bool sendAdv(const AttendEvent& event);

    /// 是否已成功初始化
    bool isReady() const { return m_sockFd >= 0; }

    /// 关闭 HCI Socket
    void close();

private:
    /**
     * @brief 将考勤事件封装为 BLE 广播数据帧（31字节）
     *
     * 帧格式：
     *   [0]      = 总长度（后续字节数）
     *   [1]      = 0xFF（Manufacturer Specific Data）
     *   [2-3]    = 0xFF 0xFF（厂商 ID，测试用）
     *   [4]      = 0x01（帧类型：考勤）
     *   [5-8]    = user_id（4字节小端序）
     *   [9-12]   = timestamp（4字节小端序）
     *   [13-N]   = name（UTF-8，最长17字节，超出截断）
     *
     * @param event 考勤事件
     * @return 封装好的广播帧
     */
    BleAdvFrame packAdvFrame(const AttendEvent& event);

    /**
     * @brief 发送 HCI 命令并等待响应
     *
     * 真实 BlueZ 实现：
     *   hci_send_cmd(sockFd, OGF_LE_CTL, OCF_LE_SET_ADV_DATA, ...)
     *   或直接 write(sockFd, hci_cmd_buf, len)
     *
     * @param ogf     操作组字段（OpCode Group Field）
     * @param ocf     操作码字段（OpCode Command Field）
     * @param plen    参数长度
     * @param param   参数数据
     */
    int hciSendCmd(uint16_t ogf, uint16_t ocf,
                   uint8_t plen, const void* param);

    int m_hciDevId;   ///< HCI 设备ID（0=hci0）
    int m_sockFd;     ///< HCI RAW socket 文件描述符（-1 表示未打开）
};
