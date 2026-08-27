// pw_store.c —— 解锁密码 NVS 存储实现。
#include "pw_store.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <string.h>

#define NS  "unlock"
#define KEY "pw"

static esp_err_t open_nvs(nvs_open_mode_t mode, nvs_handle_t *h) {
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    if (e != ESP_OK) return e;
    return nvs_open(NS, mode, h);
}

esp_err_t unlock_pw_set(const char *pw) {
    if (!pw || !pw[0]) return unlock_pw_clear();
    if (strlen(pw) > UNLOCK_PW_MAX) return ESP_ERR_INVALID_SIZE;
    nvs_handle_t h;
    esp_err_t e = open_nvs(NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_set_str(h, KEY, pw);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

esp_err_t unlock_pw_clear(void) {
    nvs_handle_t h;
    esp_err_t e = open_nvs(NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_erase_key(h, KEY);
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

bool unlock_pw_is_set(size_t *out_len) {
    nvs_handle_t h;
    if (open_nvs(NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = 0;
    esp_err_t e = nvs_get_str(h, KEY, NULL, &len);
    nvs_close(h);
    if (e != ESP_OK || len <= 1) return false;
    if (out_len) *out_len = len - 1;   // 不含结尾 '\0'
    return true;
}

esp_err_t unlock_pw_get(char *buf, size_t bufsz) {
    if (!buf || bufsz == 0) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t e = open_nvs(NVS_READONLY, &h);
    if (e != ESP_OK) return e;
    size_t len = bufsz;
    e = nvs_get_str(h, KEY, buf, &len);
    nvs_close(h);
    return e;
}
