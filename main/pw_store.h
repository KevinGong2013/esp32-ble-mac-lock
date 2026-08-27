// pw_store.h —— 解锁密码的本地存储(NVS 命名空间 "unlock",键 "pw")。
//
// 安全说明(用户已知并接受):本工程未开启 Flash 加密,密码在 NVS 里是明文,
// 板子被物理拆解读 Flash 可提取。仅用于"自己的板子 + 自己的 Mac 锁屏便利解锁"。
// 密码只由用户通过串口(unlock_console)灌入,不进源码、不进固件二进制。
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>

#define UNLOCK_PW_MAX 63

// 写入/清除密码。set 传空串等于 clear。
esp_err_t unlock_pw_set(const char *pw);
esp_err_t unlock_pw_clear(void);

// 是否已设置密码;out_len 可为 NULL,否则写入长度(不泄露内容)。
bool unlock_pw_is_set(size_t *out_len);

// 取密码到 buf(至少 UNLOCK_PW_MAX+1 字节)。成功返回 ESP_OK 且 buf 是 C 串;
// 未设置返回 ESP_ERR_NVS_NOT_FOUND。用完请 memset 清零 buf。
esp_err_t unlock_pw_get(char *buf, size_t bufsz);
