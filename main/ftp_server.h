#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FTP_PORT 21

/* Enable/disable the built-in FTP server (passive mode, anonymous login).
 * The worker task is created on first enable and stays alive afterwards. */
esp_err_t ftp_server_set_enabled(bool enable);

bool ftp_server_is_running(void);

#ifdef __cplusplus
}
#endif
