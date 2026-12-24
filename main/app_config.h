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

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint8_t lang;           /* CFG_LANG_EN / CFG_LANG_RU */
    uint8_t boot_mode;      /* CFG_BOOT_WIFI / CFG_BOOT_USB */
    uint8_t webdav_enabled; /* 0 / 1 */
    uint8_t ftp_enabled;    /* 0 / 1 */
    uint8_t reserved[2];
} app_config_t;

/* Load settings from NVS (namespace "appcfg") or fall back to defaults. Call after nvs_flash_init(). */
esp_err_t app_config_init(void);

/* Thread-safe snapshot of the current settings. */
void app_config_get(app_config_t *out);

/* Validate, apply in RAM and persist to NVS. Language and server switches apply immediately;
 * boot_mode is used on the next boot. */
esp_err_t app_config_set(const app_config_t *cfg);

/* Defaults: EN, WiFi boot, WebDAV on, FTP on. */
void app_config_defaults(app_config_t *out);

bool lang_is_ru(void);

/* Select a string for the active interface language. */
const char *tr(const char *en, const char *ru);

#define T(en, ru) tr((en), (ru))

#ifdef __cplusplus
}
#endif
