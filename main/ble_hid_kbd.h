// main/ble_hid_kbd.h —— BLE HID 键盘(HOGP,带配对绑定),给 demo_unlock 用。
//
// 板子伪装成蓝牙键盘,和 Mac 配对绑定一次后,可在锁屏界面"盲敲"输入字符串。
// 绑定信息存 NVS(CONFIG_BT_NIMBLE_NVS_PERSIST=y),重启后 Mac 能自动重连。
//
// 事实边界:
//  - macOS 锁屏/睡眠唤醒后蓝牙仍工作,能接受 HID 输入;冷启动的首个 FileVault
//    解锁界面蓝牙键盘通常还没就绪,那次要用内建键盘。
//  - 盲敲:板子不知道 Mac 当前是否在锁屏、光标在哪、是否输错。
#pragma once

#include "esp_err.h"
#include <stdbool.h>

// 初始化 NimBLE + HID 键盘服务 + 绑定存储,开始广播。幂等。
// name 为蓝牙设备名(Mac 上看到的名字)。
esp_err_t ble_hid_kbd_start(const char *name);

// 停止广播/断连并释放 NimBLE(归还 ~67KB 内存)。绑定信息保留在 NVS。
void ble_hid_kbd_stop(void);

// 已连接且链路已加密(配对完成、可安全发键)。
bool ble_hid_kbd_ready(void);

// 已连接(不一定加密)。
bool ble_hid_kbd_connected(void);

// 发送 macOS 锁屏组合键 Ctrl+Cmd+Q(一键锁屏)。未 ready 返回 ESP_ERR_INVALID_STATE。
esp_err_t ble_hid_kbd_lock_mac(void);

// 逐字符发送一个 ASCII 字符串(US 键盘映射),末尾可选回车。
// 每个字符 = 按下报告 + 释放报告 + 间隔。未 ready 返回 ESP_ERR_INVALID_STATE。
// 阻塞若干毫秒(len * ~24ms),必须在工作任务里调用,勿在按键回调/LVGL 任务里调。
esp_err_t ble_hid_kbd_type(const char *ascii, bool press_enter);

// 配对进行中需在 Mac 上输入的 6 位配对码;0 = 当前无需输入。
uint32_t ble_hid_kbd_passkey(void);

// 主动删除所有绑定(换 Mac 或重新配对时用)。
void ble_hid_kbd_forget_bonds(void);
