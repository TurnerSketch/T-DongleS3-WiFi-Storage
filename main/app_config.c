#include "app_config.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"

#include "board.h"

static const char *TAG = "appcfg";

#define CFG_MAGIC   0x54444346u /* "TDCF" */
#define CFG_VERSION 2
#define CFG_NVS_NS  "appcfg"
#define CFG_NVS_KEY "cfg"

/* Version 1 record (before SSID/password/BLE were moved into NVS). */
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint8_t lang;
    uint8_t boot_mode;
    uint8_t webdav_enabled;
    uint8_t ftp_enabled;
    uint8_t reserved[2];
} app_config_v1_t;

static app_config_t s_cfg;
static portMUX_TYPE s_cfg_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_ready;

bool app_config_valid_wifi_pass(const char *password)
{
    if (!password) {
        return false;
    }
    size_t len = strlen(password);
    if (len < CFG_PASS_MIN || len > CFG_PASS_MAX) {
        return false;
    }
    if (password[0] == ' ' || password[0] == '\t' ||
        password[len - 1] == ' ' || password[len - 1] == '\t') {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)password; *p; p++) {
        if (*p < 0x20 || *p > 0x7E) {
            return false;
        }
    }
    return true;
}

/* Strict enough UTF-8 check for an SSID (no control chars, no overlong/surrogate forms). */
static bool valid_utf8_text(const char *s, size_t n)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0;
    while (i < n) {
        unsigned char c = p[i];
        if (c < 0x80) {
            if (c < 0x20 || c == 0x7F) {
                return false;
            }
            i++;
        } else if (c >= 0xC2 && c <= 0xDF) {
            if (i + 1 >= n || (p[i + 1] & 0xC0) != 0x80) {
                return false;
            }
            i += 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            if (i + 2 >= n || (p[i + 1] & 0xC0) != 0x80 || (p[i + 2] & 0xC0) != 0x80) {
                return false;
            }
            if ((c == 0xE0 && p[i + 1] < 0xA0) || (c == 0xED && p[i + 1] >= 0xA0)) {
                return false;
            }
            i += 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            if (i + 3 >= n || (p[i + 1] & 0xC0) != 0x80 || (p[i + 2] & 0xC0) != 0x80 ||
                (p[i + 3] & 0xC0) != 0x80) {
                return false;
            }
            if ((c == 0xF0 && p[i + 1] < 0x90) || (c == 0xF4 && p[i + 1] >= 0x90)) {
                return false;
            }
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

bool app_config_valid_ssid(const char *ssid)
{
    if (!ssid) {
        return false;
    }
    size_t len = strlen(ssid);
    if (len < 1 || len > CFG_SSID_MAX) {
        return false;
    }
    if (ssid[0] == ' ' || ssid[len - 1] == ' ') {
        return false;
    }
    return valid_utf8_text(ssid, len);
}

void app_config_defaults(app_config_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->magic = CFG_MAGIC;
    out->version = CFG_VERSION;
    out->lang = CFG_LANG_EN;
    out->boot_mode = CFG_BOOT_WIFI;
    out->webdav_enabled = 1;
    out->ftp_enabled = 1;
    out->bt_enabled = 0;
    strlcpy(out->ssid, AP_SSID, sizeof(out->ssid));
    strlcpy(out->wifi_pass, AP_PASSWORD, sizeof(out->wifi_pass));
}

static void sanitize(app_config_t *c)
{
    c->magic = CFG_MAGIC;
    c->version = CFG_VERSION;
    if (c->lang != CFG_LANG_EN && c->lang != CFG_LANG_RU) {
        c->lang = CFG_LANG_EN;
    }
    if (c->boot_mode != CFG_BOOT_WIFI && c->boot_mode != CFG_BOOT_USB) {
        c->boot_mode = CFG_BOOT_WIFI;
    }
    c->webdav_enabled = c->webdav_enabled ? 1 : 0;
    c->ftp_enabled = c->ftp_enabled ? 1 : 0;
    c->bt_enabled = c->bt_enabled ? 1 : 0;
    c->reserved[0] = 0;
    c->reserved[1] = 0;
    c->ssid[CFG_SSID_MAX] = '\0';
    c->wifi_pass[CFG_PASS_MAX] = '\0';
    if (!app_config_valid_ssid(c->ssid)) {
        strlcpy(c->ssid, AP_SSID, sizeof(c->ssid));
    }
    if (!app_config_valid_wifi_pass(c->wifi_pass)) {
        strlcpy(c->wifi_pass, AP_PASSWORD, sizeof(c->wifi_pass));
    }
}

esp_err_t app_config_init(void)
{
    app_config_t cfg;
    app_config_defaults(&cfg);

    nvs_handle_t h;
    esp_err_t err = nvs_open(CFG_NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        union {
            app_config_t v2;
            app_config_v1_t v1;
            uint8_t raw[sizeof(app_config_t)];
        } buf;
        size_t len = sizeof(buf.raw);
        memset(&buf, 0, sizeof(buf));
        err = nvs_get_blob(h, CFG_NVS_KEY, &buf, &len);
        nvs_close(h);
        if (err == ESP_OK && len == sizeof(app_config_t) &&
            buf.v2.magic == CFG_MAGIC && buf.v2.version == CFG_VERSION) {
            sanitize(&buf.v2);
            cfg = buf.v2;
        } else if (err == ESP_OK && len == sizeof(app_config_v1_t) &&
                   buf.v1.magic == CFG_MAGIC && buf.v1.version == 1) {
            /* Migrate v1 settings; SSID/password/BT keep their defaults. */
            cfg.lang = buf.v1.lang;
            cfg.boot_mode = buf.v1.boot_mode;
            cfg.webdav_enabled = buf.v1.webdav_enabled;
            cfg.ftp_enabled = buf.v1.ftp_enabled;
            sanitize(&cfg);
            ESP_LOGI(TAG, "Migrated settings from v1 record");
        } else {
            err = ESP_OK; /* no valid record: defaults */
        }
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }

    portENTER_CRITICAL(&s_cfg_lock);
    s_cfg = cfg;
    s_ready = true;
    portEXIT_CRITICAL(&s_cfg_lock);

    ESP_LOGI(TAG, "Settings loaded: lang=%s boot=%s webdav=%d ftp=%d bt=%d ssid=%s",
             cfg.lang == CFG_LANG_RU ? "RU" : "EN",
             cfg.boot_mode == CFG_BOOT_USB ? "USB" : "WiFi",
             cfg.webdav_enabled, cfg.ftp_enabled, cfg.bt_enabled, cfg.ssid);
    return err;
}

void app_config_get(app_config_t *out)
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_cfg_lock);
    if (!s_ready) {
        app_config_defaults(&s_cfg);
        s_ready = true;
    }
    *out = s_cfg;
    portEXIT_CRITICAL(&s_cfg_lock);
}

esp_err_t app_config_set(const app_config_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    app_config_t c = *cfg;
    sanitize(&c);

    portENTER_CRITICAL(&s_cfg_lock);
    s_cfg = c;
    s_ready = true;
    portEXIT_CRITICAL(&s_cfg_lock);

    nvs_handle_t h;
    esp_err_t err = nvs_open(CFG_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return err;
    }
    err = nvs_set_blob(h, CFG_NVS_KEY, &c, sizeof(c));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "saving settings failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Settings saved: lang=%s boot=%s webdav=%d ftp=%d bt=%d ssid=%s",
                 c.lang == CFG_LANG_RU ? "RU" : "EN",
                 c.boot_mode == CFG_BOOT_USB ? "USB" : "WiFi",
                 c.webdav_enabled, c.ftp_enabled, c.bt_enabled, c.ssid);
    }
    return err;
}

bool lang_is_ru(void)
{
    app_config_t c;
    app_config_get(&c);
    return c.lang == CFG_LANG_RU;
}

const char *tr(const char *en, const char *ru)
{
    return lang_is_ru() ? ru : en;
}
