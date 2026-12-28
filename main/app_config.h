#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CFG_LANG_EN         0
#define CFG_LANG_RU         1

#define CFG_BOOT_WIFI       0
#define CFG_BOOT_USB        1

#define CFG_SSID_MAX        32
#define CFG_PASS_MIN        8
#define CFG_PASS_MAX        63

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint8_t lang;           /* CFG_LANG_EN / CFG_LANG_RU */
    uint8_t boot_mode;      /* CFG_BOOT_WIFI / CFG_BOOT_USB */
    uint8_t webdav_enabled; /* 0 / 1 */
    uint8_t ftp_enabled;    /* 0 / 1 */
    uint8_t bt_enabled;     /* 0 / 1: BLE file upload service */
    uint8_t reserved[2];
    char ssid[CFG_SSID_MAX + 1]; /* WiFi AP SSID, UTF-8, 1..32 bytes */
    char wifi_pass[CFG_PASS_MAX + 1]; /* WPA2 password, 8..63 printable ASCII */
} app_config_t;

/* Load settings from NVS (namespace "appcfg") or fall back to defaults. Call after nvs_flash_init(). */
esp_err_t app_config_init(void);

/* Thread-safe snapshot of the current settings. */
void app_config_get(app_config_t *out);

/* Validate, apply in RAM and persist to NVS. Language and server switches apply immediately;
 * boot_mode is used on the next boot. */
esp_err_t app_config_set(const app_config_t *cfg);

/* Defaults: EN, WiFi boot, WebDAV on, FTP on, BLE off, default SSID/password. */
void app_config_defaults(app_config_t *out);

/* SSID validation: 1..32 bytes of valid UTF-8, no control characters, no spaces at the ends. */
bool app_config_valid_ssid(const char *ssid);

/* WiFi password validation: 8..63 printable ASCII, no spaces at the ends. */
bool app_config_valid_wifi_pass(const char *password);

bool lang_is_ru(void);

/* Select a string for the active interface language. */
const char *tr(const char *en, const char *ru);

#define T(en, ru) tr((en), (ru))

#ifdef __cplusplus
}
#endif
