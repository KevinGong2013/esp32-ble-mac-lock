// main/ble_hid_kbd.c —— NimBLE HID 键盘(HOGP)+ 配对绑定。设计见头文件。
#include "ble_hid_kbd.h"
#include "hid_ascii_map.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/util/util.h"
#include "esp_random.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include <string.h>

static const char *TAG = "ble_kbd";

void ble_store_config_init(void);   // NimBLE 自带的 NVS 绑定存储(NVS_PERSIST=y 时可用)

static bool s_inited, s_synced, s_connected, s_encrypted, s_subscribed;
static uint8_t s_own_addr_type;
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_input_handle;
static char s_name[32] = "kevin-key";

// 标准 8 字节键盘报告:1 modifier + 1 reserved + 6 keycode
static const uint8_t s_report_map[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,             // 8 个 modifier 位
    0x75, 0x08, 0x95, 0x01, 0x81, 0x01,             // 1 保留字节
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65,
    0x75, 0x08, 0x95, 0x06, 0x81, 0x00,             // 6 个 keycode
    0xC0,
};
static const uint8_t s_hid_info[] = { 0x11, 0x01, 0x00, 0x02 };  // bcdHID 1.11, flags: normally connectable
static uint8_t s_cur_report[8];
static volatile uint32_t s_passkey;   // 配对时显示的 6 位码,0=无

static int chr_cb(uint16_t c, uint16_t a, struct ble_gatt_access_ctxt *ctxt, void *arg) {
    (void)c; (void)a; (void)arg;
    uint16_t u = ctxt->chr->uuid->type == BLE_UUID_TYPE_16 ? ble_uuid_u16(ctxt->chr->uuid) : 0;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return u == 0x2A4C ? 0 : BLE_ATT_ERR_UNLIKELY;   // 0x2A4C HID Control Point 只写,忽略
    }
    switch (u) {
    case 0x2A4B: return os_mbuf_append(ctxt->om, s_report_map, sizeof(s_report_map)) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    case 0x2A4D: return os_mbuf_append(ctxt->om, s_cur_report, sizeof(s_cur_report)) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    case 0x2A4A: return os_mbuf_append(ctxt->om, s_hid_info, sizeof(s_hid_info)) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    case 0x2A4E: { uint8_t m = 1; return os_mbuf_append(ctxt->om, &m, 1) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0; }
    }
    return BLE_ATT_ERR_UNLIKELY;
}

// Report Reference descriptor(0x2908):Report ID 0 + Input(0x01)
static const uint8_t s_report_ref[] = { 0x00, 0x01 };
static int dsc_cb(uint16_t c, uint16_t a, struct ble_gatt_access_ctxt *ctxt, void *arg) {
    (void)c; (void)a; (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_DSC)
        return os_mbuf_append(ctxt->om, s_report_ref, sizeof(s_report_ref)) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x1812),                       // HID Service
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = BLE_UUID16_DECLARE(0x2A4A), .access_cb = chr_cb, .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC },  // HID Info
            { .uuid = BLE_UUID16_DECLARE(0x2A4B), .access_cb = chr_cb, .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC },  // Report Map
            {                                                                                                                     // Input Report
                .uuid = BLE_UUID16_DECLARE(0x2A4D),
                .access_cb = chr_cb,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_input_handle,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    { .uuid = BLE_UUID16_DECLARE(0x2908), .access_cb = dsc_cb, .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC },
                    { 0 }
                },
            },
            { .uuid = BLE_UUID16_DECLARE(0x2A4E), .access_cb = chr_cb, .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP },  // Protocol Mode
            { .uuid = BLE_UUID16_DECLARE(0x2A4C), .access_cb = chr_cb, .flags = BLE_GATT_CHR_F_WRITE_NO_RSP },                        // HID Control Point
            { 0 }
        },
    },
    {   // Device Information(部分 host 要求)
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180A),
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = BLE_UUID16_DECLARE(0x2A29), .access_cb = chr_cb, .flags = BLE_GATT_CHR_F_READ },  // Manufacturer(读走 default,返回空也可)
            { 0 }
        },
    },
    { 0 },
};

static int gap_cb(struct ble_gap_event *ev, void *arg);

static void advertise(void) {
    if (!s_synced) return;
    struct ble_hs_adv_fields f = { 0 };
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.name = (const uint8_t *)s_name;
    f.name_len = strlen(s_name);
    f.name_is_complete = 1;
    f.appearance = 0x03C1;              // HID Keyboard
    f.appearance_is_present = 1;
    static const ble_uuid16_t hid = BLE_UUID16_INIT(0x1812);
    f.uuids16 = &hid;
    f.num_uuids16 = 1;
    f.uuids16_is_complete = 1;
    if (ble_gap_adv_set_fields(&f) != 0) { ESP_LOGE(TAG, "adv fields"); return; }
    struct ble_gap_adv_params p = { .conn_mode = BLE_GAP_CONN_MODE_UND, .disc_mode = BLE_GAP_DISC_MODE_GEN };
    int rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_cb, NULL);
    if (rc && rc != BLE_HS_EALREADY) ESP_LOGE(TAG, "adv start rc=%d", rc);
    else ESP_LOGI(TAG, "advertising as %s", s_name);
}

static int gap_cb(struct ble_gap_event *ev, void *arg) {
    (void)arg;
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status == 0) {
            s_conn = ev->connect.conn_handle;
            s_connected = true;
            s_encrypted = false;
            ESP_LOGI(TAG, "connected; requesting encryption");
            ble_gap_security_initiate(s_conn);      // 主动发起配对/加密(已绑定则直接加密)
        } else {
            advertise();
        }
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected reason=%d", ev->disconnect.reason);
        s_connected = s_encrypted = s_subscribed = false;
        s_passkey = 0;
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        advertise();
        return 0;
    case BLE_GAP_EVENT_ENC_CHANGE:
        s_encrypted = (ev->enc_change.status == 0);
        s_passkey = 0;                                       // 配对结束,撤下配对码
        ESP_LOGI(TAG, "encryption %s (status=%d)", s_encrypted ? "on" : "failed", ev->enc_change.status);
        return 0;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (ev->passkey.params.action == BLE_SM_IOACT_DISP) {
            struct ble_sm_io pk = { 0 };
            pk.action = BLE_SM_IOACT_DISP;
            pk.passkey = (esp_random() % 900000) + 100000;   // 6 位
            s_passkey = pk.passkey;
            ESP_LOGI(TAG, "PAIR CODE: %06u (在 Mac 上输入)", (unsigned)pk.passkey);
            ble_sm_inject_io(ev->passkey.conn_handle, &pk);
        }
        return 0;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (ev->subscribe.attr_handle == s_input_handle) s_subscribed = ev->subscribe.cur_notify;
        return 0;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        // 已有旧绑定又来配对:删旧的,允许重配(换了 Mac 或 Mac 删过设备)
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d) == 0) ble_store_util_delete_peer(&d.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        return 0;
    default:
        return 0;
    }
}

static void on_sync(void) {
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &s_own_addr_type);
    s_synced = true;
    ESP_LOGI(TAG, "synced, free heap %lu", (unsigned long)esp_get_free_heap_size());
    advertise();
}
static void on_reset(int reason) { ESP_LOGW(TAG, "reset %d", reason); s_synced = false; }
static void host_task(void *arg) { (void)arg; nimble_port_run(); nimble_port_freertos_deinit(); }

esp_err_t ble_hid_kbd_start(const char *name) {
    if (name && name[0]) { strlcpy(s_name, name, sizeof(s_name)); }
    if (s_inited) return ESP_OK;
    esp_err_t e = nimble_port_init();
    if (e != ESP_OK) { ESP_LOGE(TAG, "port_init %s", esp_err_to_name(e)); return e; }

    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(s_svcs);
    if (rc == 0) rc = ble_gatts_add_svcs(s_svcs);
    if (rc != 0) { ESP_LOGE(TAG, "gatts rc=%d", rc); return ESP_FAIL; }
    ble_svc_gap_device_name_set(s_name);
    ble_svc_gap_device_appearance_set(0x03C1);

    // 绑定 + Secure Connections:Mac 要求加密链路才收 HID
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_mitm = 1;                                  // macOS 对键盘要求 MITM 配对码
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_ONLY;           // 板子显示 6 位码,Mac 上输入
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_store_config_init();                                 // NVS 绑定存储

    nimble_port_freertos_init(host_task);
    s_inited = true;
    ESP_LOGI(TAG, "HID keyboard started");
    return ESP_OK;
}

void ble_hid_kbd_stop(void) {
    if (!s_inited) return;
    ble_gap_adv_stop();
    if (s_connected) ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    if (nimble_port_stop() == 0) { nimble_port_deinit(); s_inited = false; s_synced = false; }
    s_connected = s_encrypted = s_subscribed = false;
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    ESP_LOGI(TAG, "HID keyboard stopped");
}

bool ble_hid_kbd_ready(void)     { return s_inited && s_connected && s_encrypted && s_subscribed; }
bool ble_hid_kbd_connected(void) { return s_inited && s_connected; }

uint32_t ble_hid_kbd_passkey(void) { return s_passkey; }

void ble_hid_kbd_forget_bonds(void) {
    int rc;
    ble_addr_t addrs[8];
    int count = 0;
    rc = ble_store_util_bonded_peers(addrs, &count, sizeof(addrs) / sizeof(addrs[0]));
    if (rc == 0) for (int i = 0; i < count; i++) ble_store_util_delete_peer(&addrs[i]);
    ESP_LOGI(TAG, "forgot %d bond(s)", count);
}

static int send_report(uint8_t mod, uint8_t key) {
    uint8_t r[8] = { mod, 0, key, 0, 0, 0, 0, 0 };
    memcpy(s_cur_report, r, 8);
    struct os_mbuf *om = ble_hs_mbuf_from_flat(r, 8);
    if (!om) return -1;
    return ble_gatts_notify_custom(s_conn, s_input_handle, om);
}

esp_err_t ble_hid_kbd_lock_mac(void) {
    if (!ble_hid_kbd_ready()) return ESP_ERR_INVALID_STATE;
    // macOS 锁屏:Ctrl(0x01)+LeftGUI/Cmd(0x08) 同时按 Q(0x14)
    if (send_report(0x09, 0x14) != 0) return ESP_FAIL;
    vTaskDelay(pdMS_TO_TICKS(30));
    send_report(0, 0);                 // 全部释放
    vTaskDelay(pdMS_TO_TICKS(12));
    return ESP_OK;
}

esp_err_t ble_hid_kbd_type(const char *ascii, bool press_enter) {
    if (!ble_hid_kbd_ready()) return ESP_ERR_INVALID_STATE;
    for (const char *p = ascii; *p; p++) {
        uint8_t c = (uint8_t)*p;
        if (c < 0x20 || c > 0x7E) continue;
        hid_keystroke_t k = HID_ASCII[c - 0x20];
        if (k.key == 0) continue;
        if (send_report(k.mod, k.key) != 0) return ESP_FAIL;   // 按下
        vTaskDelay(pdMS_TO_TICKS(12));
        send_report(0, 0);                                     // 释放
        vTaskDelay(pdMS_TO_TICKS(12));
    }
    if (press_enter) {
        send_report(0, 0x28);
        vTaskDelay(pdMS_TO_TICKS(12));
        send_report(0, 0);
        vTaskDelay(pdMS_TO_TICKS(12));
    }
    return ESP_OK;
}
