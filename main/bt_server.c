#include "bt_server.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_err.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_hs_mbuf.h"
#include "host/ble_gap.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "app_config.h"
#include "app_status.h"
#include "board.h"
#include "storage.h"

static const char *TAG = "bt";

#define BT_DEVICE_NAME "TDongle-S3 BLE"
#define BT_STATUS_LEN  320
#define BT_DATA_MAX    512

/* 128-bit UUIDs: 7d2e000X-6a4b-4c3d-9f10-54444f4e474c (little-endian byte order below). */
#define BT_UUID_BYTES(n) \
    0x4c, 0x47, 0x4e, 0x4f, 0x44, 0x54, 0x10, 0x9f, 0x3d, 0x4c, 0x4b, 0x6a, (n), 0x00, 0x2e, 0x7d

static const ble_uuid128_t s_svc_uuid = BLE_UUID128_INIT(BT_UUID_BYTES(0x01));
static const ble_uuid128_t s_ctl_uuid = BLE_UUID128_INIT(BT_UUID_BYTES(0x02));
static const ble_uuid128_t s_data_uuid = BLE_UUID128_INIT(BT_UUID_BYTES(0x03));
static const ble_uuid128_t s_stat_uuid = BLE_UUID128_INIT(BT_UUID_BYTES(0x04));

static uint16_t s_ctl_handle;
static uint16_t s_data_handle;
static uint16_t s_stat_handle;

static volatile bool s_enabled;
static bool s_stack_inited;
static volatile bool s_synced;
static volatile bool s_adv_active;
static uint8_t s_own_addr_type;
static volatile uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;

static FILE *s_file;
static char s_full_path[256];
static char s_status[BT_STATUS_LEN] = "IDLE";
static uint64_t s_written;
static bool s_write_err;
static uint8_t s_data_buf[BT_DATA_MAX];

static int gap_event(struct ble_gap_event *event, void *arg);

static void set_status(const char *text)
{
    snprintf(s_status, sizeof(s_status), "%s", text ? text : "");
}

static bool bt_valid_name(const char *name)
{
    if (!name || !name[0]) {
        return false;
    }
    size_t len = strlen(name);
    if (len > 200) {
        return false;
    }
    if (name[0] == ' ' || name[len - 1] == ' ' || name[len - 1] == '.') {
        return false;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (*p < 0x20 || *p == 0x7f) {
            return false;
        }
        switch (*p) {
        case '/': case '\\': case ':': case '*': case '?': case '"': case '<': case '>': case '|':
            return false;
        default:
            break;
        }
    }
    return true;
}

/* Close the open file. discard=true deletes the partially received file. */
static bool close_file(bool discard)
{
    if (!s_file) {
        return true;
    }
    bool ok = !discard && !s_write_err;
    bool locked = storage_fs_lock(1000);
    if (fclose(s_file) != 0) {
        ok = false;
    }
    s_file = NULL;
    if (!ok && locked) {
        remove(s_full_path);
    } else if (!ok) {
        remove(s_full_path);
    }
    if (locked) {
        storage_fs_unlock();
    }
    return ok;
}

static void start_file(const char *name)
{
    if (s_file) {
        set_status("ERR busy (send END or ABORT first)");
        return;
    }
    if (storage_is_usb_mode()) {
        set_status("ERR USB mode");
        return;
    }
    if (!storage_app_ready()) {
        set_status("ERR no SD card");
        return;
    }
    if (!bt_valid_name(name)) {
        set_status("ERR invalid file name");
        return;
    }
    int w = snprintf(s_full_path, sizeof(s_full_path), "%s/%s", STORAGE_MOUNT, name);
    if (w <= 0 || (size_t)w >= sizeof(s_full_path)) {
        set_status("ERR path too long");
        return;
    }
    if (!storage_fs_lock(1000)) {
        set_status("ERR storage busy");
        return;
    }
    s_file = fopen(s_full_path, "wb");
    storage_fs_unlock();
    if (!s_file) {
        set_status("ERR cannot create file");
        return;
    }
    s_written = 0;
    s_write_err = false;
    ESP_LOGI(TAG, "Receiving file over BLE: %s", s_full_path);
    set_status("READY");
}

static void finish_file(void)
{
    if (!s_file) {
        set_status("ERR no active file");
        return;
    }
    uint64_t written = s_written;
    char name[256];
    const char *base = strrchr(s_full_path, '/');
    snprintf(name, sizeof(name), "%.255s", base ? base + 1 : s_full_path);
    bool ok = close_file(false);
    if (!ok) {
        set_status("ERR write failed (card full?)");
        app_status_event(T("BT up failed", "BT: ошибка"));
        return;
    }
    char msg[BT_STATUS_LEN];
    snprintf(msg, sizeof(msg), "OK %llu %s", (unsigned long long)written, name);
    set_status(msg);
    app_status_stat(STAT_UP, (uint32_t)written);
    app_status_event(T("BT up: %s", "BT загр: %s"), name);
    ESP_LOGI(TAG, "Received %llu bytes over BLE: %s", (unsigned long long)written, s_full_path);
    storage_refresh_space();
}

static void abort_file(void)
{
    if (!s_file) {
        set_status("IDLE");
        return;
    }
    close_file(true);
    set_status("ABORTED");
    ESP_LOGW(TAG, "BLE upload aborted: %s", s_full_path);
}

static void append_data(struct os_mbuf *om)
{
    uint16_t len = 0;
    uint16_t total = OS_MBUF_PKTLEN(om);
    if (!s_file) {
        set_status("ERR no active file");
        return;
    }
    if (total > sizeof(s_data_buf)) {
        s_write_err = true;
        set_status("ERR chunk too large");
        return;
    }
    if (ble_hs_mbuf_to_flat(om, s_data_buf, sizeof(s_data_buf), &len) != 0 || len == 0) {
        return;
    }
    if (!storage_fs_lock(1000)) {
        s_write_err = true;
        return;
    }
    size_t n = fwrite(s_data_buf, 1, len, s_file);
    storage_fs_unlock();
    if (n != len) {
        s_write_err = true;
        set_status("ERR write failed");
        return;
    }
    s_written += len;
    char msg[BT_STATUS_LEN];
    snprintf(msg, sizeof(msg), "RECEIVING %llu", (unsigned long long)s_written);
    set_status(msg);
}

static void handle_control(struct os_mbuf *om)
{
    char cmd[256];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(om, cmd, sizeof(cmd) - 1, &len) != 0) {
        set_status("ERR command too long");
        return;
    }
    cmd[len] = '\0';
    while (len > 0 && (cmd[len - 1] == '\r' || cmd[len - 1] == '\n')) {
        cmd[--len] = '\0';
    }
    ESP_LOGI(TAG, "BLE control: %s", cmd);

    if (strcmp(cmd, "END") == 0) {
        finish_file();
    } else if (strcmp(cmd, "ABORT") == 0) {
        abort_file();
    } else if (strncmp(cmd, "START ", 6) == 0) {
        const char *name = cmd + 6;
        while (*name == ' ') {
            name++;
        }
        start_file(name);
    } else {
        set_status("ERR unknown command");
    }
}

static int chr_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)arg;

    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
        if (attr_handle == s_stat_handle) {
            int rc = os_mbuf_append(ctxt->om, s_status, strlen(s_status));
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        return BLE_ATT_ERR_UNLIKELY;

    case BLE_GATT_ACCESS_OP_WRITE_CHR:
        if (attr_handle == s_ctl_handle) {
            handle_control(ctxt->om);
            return 0;
        }
        if (attr_handle == s_data_handle) {
            append_data(ctxt->om);
            return 0;
        }
        return BLE_ATT_ERR_UNLIKELY;

    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &s_ctl_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
                .val_handle = &s_ctl_handle,
            },
            {
                .uuid = &s_data_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
                .val_handle = &s_data_handle,
            },
            {
                .uuid = &s_stat_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_READ,
                .val_handle = &s_stat_handle,
            },
            {0},
        },
    },
    {0},
};

static void start_advertising(void)
{
    if (!s_enabled || !s_synced || s_adv_active || s_conn != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (const uint8_t *)BT_DEVICE_NAME;
    fields.name_len = strlen(BT_DEVICE_NAME);
    fields.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gap_adv_set_fields failed: %d", rc);
        return;
    }

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc == 0) {
        s_adv_active = true;
        ESP_LOGI(TAG, "BLE advertising as \"%s\"", BT_DEVICE_NAME);
    } else if (rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "ble_gap_adv_start failed: %d", rc);
    } else {
        s_adv_active = true;
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        s_adv_active = false;
        if (event->connect.status == 0) {
            s_conn = event->connect.conn_handle;
            set_status("IDLE");
            ESP_LOGI(TAG, "BLE connected (handle %u)", (unsigned)s_conn);
            app_status_event(T("BT connected", "BT подключён"));
        } else {
            ESP_LOGW(TAG, "BLE connect failed: %d", event->connect.status);
            s_conn = BLE_HS_CONN_HANDLE_NONE;
            start_advertising();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "BLE disconnected (reason %d)", event->disconnect.reason);
        close_file(true);
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        s_adv_active = false;
        set_status("IDLE");
        app_status_event(T("BT disconnected", "BT отключён"));
        start_advertising();
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        s_adv_active = false;
        start_advertising();
        return 0;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "BLE MTU updated: %d", event->mtu.value);
        return 0;

    default:
        return 0;
    }
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE host reset: %d", reason);
    s_synced = false;
    s_adv_active = false;
    s_conn = BLE_HS_CONN_HANDLE_NONE;
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_util_ensure_addr failed: %d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_id_infer_auto failed: %d", rc);
        return;
    }
    s_synced = true;
    ESP_LOGI(TAG, "NimBLE host synced");
    start_advertising();
}

static void host_task(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "NimBLE host task started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static esp_err_t bt_init_stack(void)
{
    if (s_stack_inited) {
        return ESP_OK;
    }
    esp_err_t ret = nimble_port_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(s_svcs);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(s_svcs);
    }
    if (rc == 0) {
        rc = ble_svc_gap_device_name_set(BT_DEVICE_NAME);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "NimBLE GATT/GAP setup failed: %d", rc);
        nimble_port_deinit();
        return ESP_FAIL;
    }
    s_stack_inited = true;
    nimble_port_freertos_init(host_task);
    return ESP_OK;
}

esp_err_t bt_server_set_enabled(bool enable)
{
    s_enabled = enable;
    if (!enable) {
        if (s_stack_inited) {
            uint16_t conn = s_conn;
            if (conn != BLE_HS_CONN_HANDLE_NONE) {
                ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
            }
            if (s_adv_active) {
                ble_gap_adv_stop();
                s_adv_active = false;
            }
        }
        ESP_LOGI(TAG, "BLE service disabled");
        return ESP_OK;
    }

    esp_err_t ret = bt_init_stack();
    if (ret != ESP_OK) {
        s_enabled = false;
        return ret;
    }
    if (s_synced) {
        start_advertising();
    }
    ESP_LOGI(TAG, "BLE service enabled (%s)", BT_DEVICE_NAME);
    return ESP_OK;
}

bool bt_server_is_running(void)
{
    return s_enabled && s_stack_inited;
}

bool bt_server_is_connected(void)
{
    return s_conn != BLE_HS_CONN_HANDLE_NONE;
}
