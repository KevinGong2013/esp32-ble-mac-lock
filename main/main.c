// esp32-ble-mac-lock — turn any BLE-capable ESP32 into a one-tap Mac lock / unlock key.
//
// The board pretends to be a Bluetooth (BLE HID) keyboard. Once paired to your Mac:
//   * LOCK   -> sends Ctrl+Cmd+Q  (macOS lock screen)
//   * UNLOCK -> blind-types your stored login password + Enter
//
// Triggers (either works, no display needed):
//   * Serial console:  lock | unlock | setpass <pw> | clearpass | status | forget | help
//   * Optional GPIO buttons: set the pins in `idf.py menuconfig` -> "Mac Lock".
//
// The password is set over serial and stored in NVS. It never lives in the source or
// the firmware image. Flash encryption is OFF by default: treat the board as a key.
#include "ble_hid_kbd.h"
#include "pw_store.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "maclock";

// Work requests. Typing/lock are blocking BLE ops, so they run in a worker task,
// never in the console/GPIO context.
static volatile bool s_do_lock, s_do_unlock;

static void do_unlock(void) {
    if (!ble_hid_kbd_ready()) { printf("[maclock] not connected/paired\n"); return; }
    char pw[UNLOCK_PW_MAX + 1] = { 0 };
    if (unlock_pw_get(pw, sizeof(pw)) != ESP_OK) { printf("[maclock] no password (use: setpass <pw>)\n"); return; }
    esp_err_t e = ble_hid_kbd_type(pw, true);        // password + Enter
    memset(pw, 0, sizeof(pw));                        // wipe plaintext
    printf(e == ESP_OK ? "[maclock] unlock sent\n" : "[maclock] unlock failed\n");
}

static void do_lock(void) {
    esp_err_t e = ble_hid_kbd_lock_mac();             // Ctrl+Cmd+Q
    printf(e == ESP_OK ? "[maclock] lock sent\n" :
           e == ESP_ERR_INVALID_STATE ? "[maclock] not connected/paired\n" : "[maclock] lock failed\n");
}

static void worker_task(void *arg) {
    (void)arg;
    uint32_t last_pk = 0;
    for (;;) {
        // Surface the pairing passkey (no display): print it so you can read it off serial.
        uint32_t pk = ble_hid_kbd_passkey();
        if (pk && pk != last_pk) printf("\n[maclock] >>> PAIRING CODE: %06u  (type it on the Mac + Enter) <<<\n", (unsigned)pk);
        last_pk = pk;

        if (s_do_lock)   { s_do_lock = false;   do_lock(); }
        if (s_do_unlock) { s_do_unlock = false; do_unlock(); }
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}

// ---------------- serial console ----------------
static void handle_line(char *line) {
    size_t n = strlen(line);
    while (n && (line[n-1] == '\r' || line[n-1] == '\n')) line[--n] = 0;
    if (n == 0) return;

    if (strcmp(line, "lock") == 0)              { s_do_lock = true; }
    else if (strcmp(line, "unlock") == 0)       { s_do_unlock = true; }
    else if (strncmp(line, "setpass ", 8) == 0) {
        const char *pw = line + 8;
        int len = (int)strlen(pw);
        esp_err_t e = unlock_pw_set(pw);
        memset(line, 0, n);                      // wipe plaintext from RAM
        printf(e == ESP_OK ? "[maclock] password saved (%d chars)\n" : "[maclock] save failed\n", len);
    }
    else if (strcmp(line, "clearpass") == 0)    { printf(unlock_pw_clear() == ESP_OK ? "[maclock] password cleared\n" : "[maclock] clear failed\n"); }
    else if (strcmp(line, "forget") == 0)       { ble_hid_kbd_forget_bonds(); printf("[maclock] BLE pairings forgotten\n"); }
    else if (strcmp(line, "status") == 0) {
        size_t len = 0;
        printf("[maclock] ble=%s  password=%s\n",
               ble_hid_kbd_ready() ? "paired/ready" : ble_hid_kbd_connected() ? "connected" : "advertising",
               unlock_pw_is_set(&len) ? "set" : "none");
    }
    else if (strcmp(line, "help") == 0) {
        printf("[maclock] commands: lock | unlock | setpass <pw> | clearpass | status | forget | help\n");
    }
    else { printf("[maclock] unknown; try: help\n"); }
}

static void console_task(void *arg) {
    (void)arg;
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) { vTaskDelete(NULL); return; }
    usb_serial_jtag_vfs_use_driver();
    setvbuf(stdin, NULL, _IONBF, 0);
    printf("[maclock] console ready: lock | unlock | setpass <pw> | status | help\n");
    char line[96]; int len = 0;
    for (;;) {
        int c = fgetc(stdin);
        if (c < 0) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        if (c == '\n' || c == '\r') { line[len] = 0; handle_line(line); memset(line, 0, sizeof(line)); len = 0; }
        else if (len < (int)sizeof(line) - 1) line[len++] = (char)c;
    }
}

// ---------------- optional GPIO buttons ----------------
#if CONFIG_MACLOCK_LOCK_GPIO >= 0 || CONFIG_MACLOCK_UNLOCK_GPIO >= 0
static void buttons_task(void *arg) {
    (void)arg;
    const int lock_pin = CONFIG_MACLOCK_LOCK_GPIO, unlock_pin = CONFIG_MACLOCK_UNLOCK_GPIO;
    uint64_t mask = 0;
    if (lock_pin   >= 0) mask |= 1ULL << lock_pin;
    if (unlock_pin >= 0) mask |= 1ULL << unlock_pin;
    gpio_config_t io = { .pin_bit_mask = mask, .mode = GPIO_MODE_INPUT,
                         .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
                         .intr_type = GPIO_INTR_DISABLE };
    gpio_config(&io);
    bool lp = false, up = false;                 // previous (pressed) state
    for (;;) {
        if (lock_pin >= 0) { bool p = gpio_get_level(lock_pin) == 0; if (p && !lp) s_do_lock = true; lp = p; }
        if (unlock_pin >= 0) { bool p = gpio_get_level(unlock_pin) == 0; if (p && !up) s_do_unlock = true; up = p; }
        vTaskDelay(pdMS_TO_TICKS(30));           // debounce / poll
    }
}
#endif

void app_main(void) {
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) { nvs_flash_erase(); nvs_flash_init(); }

    ble_hid_kbd_start(CONFIG_MACLOCK_KBD_NAME);   // advertise as a BLE keyboard
    ESP_LOGI(TAG, "advertising as \"%s\" — pair it from the Mac's Bluetooth settings", CONFIG_MACLOCK_KBD_NAME);

    xTaskCreate(worker_task,  "maclock_wrk", 4096, NULL, 4, NULL);
    xTaskCreate(console_task, "maclock_con", 4096, NULL, 3, NULL);
#if CONFIG_MACLOCK_LOCK_GPIO >= 0 || CONFIG_MACLOCK_UNLOCK_GPIO >= 0
    xTaskCreate(buttons_task, "maclock_btn", 2048, NULL, 3, NULL);
#endif
}
