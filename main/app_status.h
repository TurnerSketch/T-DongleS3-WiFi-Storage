#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_MODE_BOOT = 0,  /* still starting up */
    APP_MODE_WIFI,      /* microSD mounted for the app, HTTP file server active */
    APP_MODE_USB,       /* microSD exposed to the PC as a USB flash drive */
    APP_MODE_NOSD,      /* card missing / did not initialise */
    APP_MODE_NOFS,      /* card found, but no usable FAT32 filesystem */
} app_mode_t;

typedef enum {
    STAT_UP = 0,
    STAT_DOWN,
    STAT_DEL,
    STAT_MKDIR,
    STAT_RENAME,
} app_stat_kind_t;

#define APP_EVENT_LEN 48
#define APP_DETAIL_LEN 24

typedef struct {
    app_mode_t mode;
    bool sd_ok;                 /* FAT filesystem usable by the application */
    bool card_ok;               /* SD card initialised (even if no FAT) */
    bool usb_attached;          /* USB host has enumerated the dongle */
    bool wifi_up;               /* WiFi AP started */
    char ip[16];                /* AP IP address, e.g. 192.168.4.1 */
    uint32_t clients;           /* associated WiFi stations */
    uint32_t total_kb;          /* filesystem size */
    uint32_t free_kb;           /* filesystem free space */
    uint32_t up_count;
    uint32_t down_count;
    uint32_t del_count;
    uint32_t mkdir_count;
    uint32_t rename_count;
    uint64_t up_bytes;
    uint64_t down_bytes;
    char last_event[APP_EVENT_LEN];
    char sd_detail[APP_DETAIL_LEN]; /* short SD status / error text */
    uint32_t event_seq;
    uint32_t activity_tick;
} app_status_t;

void app_status_init(void);
void app_status_get(app_status_t *out);

void app_status_set_mode(app_mode_t mode);
void app_status_set_sd(bool card_ok, bool sd_ok, const char *detail);
void app_status_set_usb(bool attached);
void app_status_set_wifi(bool up, const char *ip);
void app_status_set_clients(uint32_t clients);
void app_status_set_space(uint32_t total_kb, uint32_t free_kb);

void app_status_event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void app_status_stat(app_stat_kind_t kind, uint32_t bytes);

#ifdef __cplusplus
}
#endif
