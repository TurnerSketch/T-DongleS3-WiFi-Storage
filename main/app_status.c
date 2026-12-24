#include "app_status.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static app_status_t s_status;
static StaticSemaphore_t s_mutex_buf;
static SemaphoreHandle_t s_mutex;

static void status_lock(void)
{
    if (s_mutex) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
    }
}

static void status_unlock(void)
{
    if (s_mutex) {
        xSemaphoreGive(s_mutex);
    }
}

void app_status_init(void)
{
    s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_buf);
    memset(&s_status, 0, sizeof(s_status));
    s_status.mode = APP_MODE_BOOT;
    snprintf(s_status.ip, sizeof(s_status.ip), "192.168.4.1");
    snprintf(s_status.last_event, sizeof(s_status.last_event), "Booting...");
    snprintf(s_status.sd_detail, sizeof(s_status.sd_detail), "init");
}

void app_status_get(app_status_t *out)
{
    if (!out) {
        return;
    }
    status_lock();
    *out = s_status;
    status_unlock();
}

void app_status_set_mode(app_mode_t mode)
{
    status_lock();
    s_status.mode = mode;
    status_unlock();
}

void app_status_set_sd(bool card_ok, bool sd_ok, const char *detail)
{
    status_lock();
    s_status.card_ok = card_ok;
    s_status.sd_ok = sd_ok;
    if (detail) {
        snprintf(s_status.sd_detail, sizeof(s_status.sd_detail), "%s", detail);
    }
    status_unlock();
}

void app_status_set_usb(bool attached)
{
    status_lock();
    s_status.usb_attached = attached;
    status_unlock();
}

void app_status_set_wifi(bool up, const char *ip)
{
    status_lock();
    s_status.wifi_up = up;
    if (ip && ip[0]) {
        snprintf(s_status.ip, sizeof(s_status.ip), "%s", ip);
    }
    status_unlock();
}

void app_status_set_clients(uint32_t clients)
{
    status_lock();
    s_status.clients = clients;
    status_unlock();
}

void app_status_set_space(uint32_t total_kb, uint32_t free_kb)
{
    status_lock();
    s_status.total_kb = total_kb;
    s_status.free_kb = free_kb;
    status_unlock();
}

void app_status_event(const char *fmt, ...)
{
    char tmp[APP_EVENT_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);

    /* Keep valid UTF-8 (ASCII + Cyrillic names in events); replace control bytes
     * and malformed sequences with '?', and truncate only at whole characters. */
    char sanitized[APP_EVENT_LEN];
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)tmp;
    while (*p && o + 1 < sizeof(sanitized)) {
        unsigned char c = *p;
        if (c < 0x80) {
            sanitized[o++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
            p++;
            continue;
        }
        size_t need = 0;
        if (c >= 0xC2 && c <= 0xDF) {
            need = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 2;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3;
        }
        bool ok = need > 0;
        for (size_t i = 1; ok && i <= need; i++) {
            if ((p[i] & 0xC0) != 0x80) {
                ok = false;
            }
        }
        if (!ok) {
            sanitized[o++] = '?';
            p++;
            continue;
        }
        if (o + need + 1 >= sizeof(sanitized)) {
            break; /* no room for the whole character */
        }
        for (size_t i = 0; i <= need; i++) {
            sanitized[o++] = (char)p[i];
        }
        p += need + 1;
    }
    sanitized[o] = '\0';

    status_lock();
    memcpy(s_status.last_event, sanitized, o + 1);
    s_status.event_seq++;
    s_status.activity_tick = (uint32_t)xTaskGetTickCount();
    status_unlock();
}

void app_status_stat(app_stat_kind_t kind, uint32_t bytes)
{
    status_lock();
    switch (kind) {
    case STAT_UP:
        s_status.up_count++;
        s_status.up_bytes += bytes;
        break;
    case STAT_DOWN:
        s_status.down_count++;
        s_status.down_bytes += bytes;
        break;
    case STAT_DEL:
        s_status.del_count++;
        break;
    case STAT_MKDIR:
        s_status.mkdir_count++;
        break;
    case STAT_RENAME:
        s_status.rename_count++;
        break;
    default:
        break;
    }
    status_unlock();
}
