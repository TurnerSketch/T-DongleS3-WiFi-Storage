#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WEBDAV_PORT 8080

/* Start (enable=true) or stop the WebDAV server on port 8080.
 * It shares the microSD filesystem with the web UI and is available only while
 * the storage is mounted in WiFi mode. */
esp_err_t webdav_server_set_enabled(bool enable);

bool webdav_server_is_running(void);

#ifdef __cplusplus
}
#endif
