#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * WiFi SoftAP for the T-Dongle S3.
 *
 * SSID is fixed (AP_SSID).  The WPA2 password defaults to AP_PASSWORD, but can
 * be overridden by a plain-text file "passwd.txt" in the root of the microSD
 * card (first line, 8..63 printable ASCII characters, CR/LF/whitespace around
 * it is ignored).  An invalid or missing file falls back to AP_PASSWORD.
 */

/* Create netif/WiFi driver, start the AP using the currently cached password. */
esp_err_t wifi_ap_init(void);

/* Read passwd.txt from the microSD card root and apply the password (hot if the AP is running).
 * Returns ESP_ERR_NOT_FOUND / ESP_ERR_INVALID_STATE when the card is not mounted (password unchanged). */
esp_err_t wifi_ap_reload_password_from_sd(void);

/* Write passwd.txt to the microSD card root (requires mounted card in WiFi mode). */
esp_err_t wifi_ap_save_password_to_sd(const char *password);

/* Validate an AP passphrase: 8..63 printable ASCII, no leading/trailing whitespace. */
bool wifi_ap_valid_password(const char *password);

/* Copy the current active password and report whether it came from passwd.txt. */
void wifi_ap_get_password(char *out, size_t n);
bool wifi_ap_using_custom_password(void);

#ifdef __cplusplus
}
#endif
