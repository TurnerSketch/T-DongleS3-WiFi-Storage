#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Bluetooth LE (NimBLE) file upload service.
 *
 * ESP32-S3 supports Bluetooth LE only (no Classic BR/EDR), so the standard
 * Bluetooth OPP/OBEX "Send file" from a phone is not available.  Instead the
 * dongle exposes a small GATT service that a BLE client (see tools/ble_upload.py)
 * can use to upload files into the root of the microSD card:
 *
 *   Service  7d2e0001-6a4b-4c3d-9f10-54444f4e474c
 *   Control  7d2e0002-... (write text: "START <name>", "END", "ABORT")
 *   Data     7d2e0003-... (write raw file bytes)
 *   Status   7d2e0004-... (read text: IDLE / READY / RECEIVING <name> / OK <n> <name> / ERR ...)
 *
 * Device name: "TDongle-S3 BLE".  The stack is initialised lazily on first enable.
 */

/* Enable or disable the BLE service at runtime (starts NimBLE on first enable). */
esp_err_t bt_server_set_enabled(bool enable);

/* True when the service is enabled and the NimBLE stack is initialised. */
bool bt_server_is_running(void);

/* True when a BLE central is connected. */
bool bt_server_is_connected(void);

#ifdef __cplusplus
}
#endif
