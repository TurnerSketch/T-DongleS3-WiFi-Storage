#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * WiFi SoftAP for the T-Dongle S3.
 *
 * The SSID and WPA2 password are stored in NVS (app_config_t) and edited on
 * the /settings page of the web interface.  Defaults: AP_SSID / AP_PASSWORD.
 */

/* Create netif/WiFi driver and start the AP with the SSID/password from app_config. */
esp_err_t wifi_ap_init(void);

/* Replace the active SSID/password (hot-applies when the AP is already running).
 * The caller is responsible for persisting the values via app_config_set(). */
esp_err_t wifi_ap_set_credentials(const char *ssid, const char *password);

/* Copy the active SSID / password. */
void wifi_ap_get_ssid(char *out, size_t n);
void wifi_ap_get_password(char *out, size_t n);

/* Validate an SSID (1..32 UTF-8 bytes) or an AP passphrase (8..63 printable ASCII). */
bool wifi_ap_valid_ssid(const char *ssid);
bool wifi_ap_valid_password(const char *password);

#ifdef __cplusplus
}
#endif
