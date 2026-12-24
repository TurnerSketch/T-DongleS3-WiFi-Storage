#include "app_config.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"

static const char *TAG = "appcfg";

#define CFG_MAGIC   0x54444346u /* "TDCF" */
#define CFG_VERSION 1
#define CFG_NVS_NS  "appcfg"
#define CFG_NVS_KEY "cfg"

static app_config_t s_cfg;
static portMUX_TYPE s_cfg_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_ready;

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
    c->reserved[0] = 0;
    c->reserved[1] = 0;
}

esp_err_t app_config_init(void)
{
    app_config_t cfg;
    app_config_defaults(&cfg);

    nvs_handle_t h;
    esp_err_t err = nvs_open(CFG_NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        app_config_t stored;
        size_t len = sizeof(stored);
        err = nvs_get_blob(h, CFG_NVS_KEY, &stored, &len);
        nvs_close(h);
        if (err == ESP_OK && len == sizeof(stored) &&
            stored.magic == CFG_MAGIC && stored.version == CFG_VERSION) {
            sanitize(&stored);
            cfg = stored;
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

    ESP_LOGI(TAG, "Settings loaded: lang=%s boot=%s webdav=%d ftp=%d",
             cfg.lang == CFG_LANG_RU ? "RU" : "EN",
             cfg.boot_mode == CFG_BOOT_USB ? "USB" : "WiFi",
             cfg.webdav_enabled, cfg.ftp_enabled);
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
        ESP_LOGI(TAG, "Settings saved: lang=%s boot=%s webdav=%d ftp=%d",
                 c.lang == CFG_LANG_RU ? "RU" : "EN",
                 c.boot_mode == CFG_BOOT_USB ? "USB" : "WiFi",
                 c.webdav_enabled, c.ftp_enabled);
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
