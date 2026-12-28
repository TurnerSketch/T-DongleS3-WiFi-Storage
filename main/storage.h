#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * microSD + TinyUSB MSC storage manager.
 *
 * The card is owned either by the application (FAT mounted at /sdcard, WiFi mode)
 * or by the USB host (mass-storage device). TinyUSB automatic remounting is
 * disabled; switching is explicit through storage_enter_usb()/storage_enter_wifi().
 */

/* Install MSC driver (auto-mount off), probe SDMMC 4-bit card and create storage (app mount). */
esp_err_t storage_init(void);

/* True when storage is currently handed over to the USB host. */
bool storage_is_usb_mode(void);

/* True when FAT is mounted at /sdcard and accessible by the application. */
bool storage_app_ready(void);

/* True when the card was initialised successfully (even without a FAT filesystem). */
bool storage_card_ok(void);

/* Human readable SD state/error text ("ok", "no card", "not FAT32", ...). */
const char *storage_sd_detail(void);

/* Hand the card over to the USB host (requires a card; unmounts /sdcard). */
esp_err_t storage_enter_usb(void);

/* Take the card back from the USB host and mount /sdcard (returns ESP_ERR_NOT_FOUND if no FAT). */
esp_err_t storage_enter_wifi(void);

/* Format the card as FAT32 from WiFi/app mode and mount it at /sdcard.
 * Updates app_status (card/fs/space/detail). Requires card present and not USB mode. */
esp_err_t storage_format_fat32(void);

/* Re-initialise the card and (re)mount it for the application. Leaves USB mode. */
esp_err_t storage_rescan(void);

/* Refresh free/total space in app_status (takes the FS lock with a short timeout). */
esp_err_t storage_refresh_space(void);

/* Recursive filesystem lock shared between HTTP handlers and mode switching. */
bool storage_fs_lock(uint32_t timeout_ms);
void storage_fs_unlock(void);

#ifdef __cplusplus
}
#endif
