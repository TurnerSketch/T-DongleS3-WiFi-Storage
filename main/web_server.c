#include "web_server.h"

#include <ctype.h>
#include <dirent.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"

#include "app_config.h"
#include "app_status.h"
#include "board.h"
#include "bt_server.h"
#include "ftp_server.h"
#include "storage.h"
#include "webdav_server.h"
#include "wifi_ap.h"

static const char *TAG = "web";

#define REL_MAX   224
#define FULL_MAX  256
#define Q_MAX     720
#define RAW_MAX   720

#define CSS_STR \
    "*{box-sizing:border-box}" \
    "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,Arial,sans-serif;margin:0;background:#0f1522;color:#e7edf5}" \
    ".wrap{max-width:920px;margin:0 auto;padding:14px}" \
    ".top{display:flex;flex-wrap:wrap;align-items:center;gap:8px;margin-bottom:10px}" \
    ".top h1{font-size:18px;margin:0;flex:1}" \
    ".badge{font-size:12px;padding:3px 8px;border-radius:99px;background:#1c7d4d;color:#fff;white-space:nowrap}" \
    ".badge.usb{background:#c56a12}.badge.err{background:#b3261e}" \
    ".meta{width:100%;font-size:12px;color:#93a4b8}" \
    ".card{background:#172033;border:1px solid #243350;border-radius:10px;padding:12px;margin-bottom:12px}" \
    ".crumb{font-size:14px;margin-bottom:10px;word-break:break-all}" \
    "a{color:#6cc7ff;text-decoration:none}a:hover{text-decoration:underline}" \
    "form{display:inline}" \
    "input[type=text],input[type=file]{background:#0f1522;border:1px solid #2d3f61;color:#e7edf5;padding:7px;border-radius:6px;max-width:100%}" \
    "button,.btn{background:#2563eb;border:0;color:#fff;padding:7px 11px;border-radius:6px;cursor:pointer;font-size:13px;text-decoration:none;display:inline-block}" \
    "button:hover,.btn:hover{background:#1d4ed8;text-decoration:none}" \
    "button.del{background:#b3261e}button.del:hover{background:#8c1d18}" \
    "button.gray{background:#334155}button.gray:hover{background:#475569}" \
    "table{width:100%;border-collapse:collapse;font-size:14px}" \
    "th,td{padding:7px 6px;border-bottom:1px solid #243350;text-align:left;vertical-align:middle}" \
    "th{color:#93a4b8;font-weight:600;font-size:12px}" \
    "td.sz{text-align:right;white-space:nowrap;color:#a8b7ca}" \
    "td.act{white-space:nowrap}" \
    "td.act form input[type=text]{width:112px;padding:4px 6px;font-size:12px}" \
    "td.act form button{padding:4px 7px;font-size:12px}" \
    ".msg{padding:8px 10px;border-radius:8px;margin-bottom:10px;font-size:13px}" \
    ".msg.ok{background:#123d2a;color:#8ff0b5}.msg.err{background:#4a1a17;color:#ffb4ae}" \
    ".row{display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin-top:8px}" \
    ".foot{font-size:11px;color:#607089;text-align:center;margin:14px 0}" \
    "h2{font-size:16px;margin:0 0 8px}" \
    "select,input[type=password]{background:#0f1522;border:1px solid #2d3f61;color:#e7edf5;padding:7px;border-radius:6px;max-width:100%}" \
    ".setrow{display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin:8px 0}" \
    ".setrow label{min-width:180px;font-size:13px;color:#c5d2e2}" \
    ".opt{display:block;margin:6px 0;font-size:14px}" \
    ".hint{font-size:12px;color:#93a4b8;margin:6px 0 0}" \
    ".drop{border:2px dashed #2d3f61;border-radius:10px;padding:12px;text-align:center;transition:border-color .15s,background .15s}" \
    ".drop.over{border-color:#6cc7ff;background:#13233d}" \
    ".drop p{margin:0 0 8px;font-size:13px;color:#93a4b8}" \
    ".drop .row{justify-content:center;margin-top:0}" \
    ".prog{display:none;height:8px;background:#0f1522;border-radius:99px;overflow:hidden;margin-top:10px}" \
    ".prog i{display:block;height:100%;width:0;background:#2563eb;transition:width .1s linear}" \
    ".prog.err i{background:#b3261e}" \
    ".ptxt{font-size:12px;color:#93a4b8;margin-top:4px;min-height:15px}" \
    ".btstate{font-size:13px;color:#93a4b8}" \
    "@media (max-width:600px){td.act{white-space:normal}td.act form input[type=text]{width:90px}th,td{padding:6px 3px}}"

/* ------------------------------------------------------------------------- */
/* Small string helpers                                                       */
/* ------------------------------------------------------------------------- */

static const char *base_name(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') {
            b = p + 1;
        }
    }
    return b;
}

static int ci_cmp(const char *a, const char *b)
{
    for (;;) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca + 32);
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb + 32);
        }
        if (ca != cb || ca == 0) {
            return (int)ca - (int)cb;
        }
    }
}

static const char *ci_strstr(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    if (nl == 0) {
        return hay;
    }
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nl) {
            return p;
        }
    }
    return NULL;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    c = tolower(c);
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

static void url_encode(const char *src, char *dst, size_t n)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    if (n == 0) {
        return;
    }
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        unsigned char c = *p;
        bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_' || c == '.' || c == '~';
        if (keep) {
            if (o + 1 >= n) {
                break;
            }
            dst[o++] = (char)c;
        } else {
            if (o + 3 >= n) {
                break;
            }
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 0xF];
        }
    }
    dst[o] = '\0';
}

static void url_decode(const char *src, char *dst, size_t n)
{
    size_t o = 0;
    if (n == 0) {
        return;
    }
    for (size_t i = 0; src[i] && o + 1 < n; i++) {
        if (src[i] == '+') {
            dst[o++] = ' ';
        } else if (src[i] == '%' && hexval((unsigned char)src[i + 1]) >= 0 &&
                   hexval((unsigned char)src[i + 2]) >= 0) {
            dst[o++] = (char)((hexval((unsigned char)src[i + 1]) << 4) | hexval((unsigned char)src[i + 2]));
            i += 2;
        } else {
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
}

static void fmt_size(uint64_t bytes, char *out, size_t n)
{
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        snprintf(out, n, "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        snprintf(out, n, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        snprintf(out, n, "%.1f KB", (double)bytes / 1024.0);
    } else {
        snprintf(out, n, "%u B", (unsigned)bytes);
    }
}

/*
 * Normalise a path relative to the storage root:
 *  - always starts with '/'
 *  - collapses empty and "." segments
 *  - rejects "..", backslashes and control characters
 */
static bool sanitize_rel(const char *in, char *out, size_t out_size)
{
    if (!in || !out || out_size < 2) {
        return false;
    }
    size_t o = 0;
    out[o++] = '/';
    const char *p = in;
    while (*p == '/') {
        p++;
    }
    while (*p) {
        const char *seg = p;
        while (*p && *p != '/') {
            unsigned char c = (unsigned char)*p;
            if (c < 0x20 || c == 0x7f || c == '\\') {
                return false;
            }
            p++;
        }
        size_t len = (size_t)(p - seg);
        if (len == 0 || (len == 1 && seg[0] == '.')) {
            /* skip */
        } else if (len == 2 && seg[0] == '.' && seg[1] == '.') {
            return false;
        } else {
            size_t extra = (o > 1 ? 1 : 0) + len;
            if (o + extra + 1 > out_size) {
                return false;
            }
            if (o > 1) {
                out[o++] = '/';
            }
            memcpy(out + o, seg, len);
            o += len;
        }
        if (*p == '/') {
            p++;
        }
    }
    out[o] = '\0';
    return true;
}

static bool valid_name(const char *name)
{
    if (!name || !name[0]) {
        return false;
    }
    size_t len = strlen(name);
    if (len > 200) {
        return false;
    }
    if (name[0] == ' ' || name[len - 1] == ' ' || name[len - 1] == '.') {
        return false;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (*p < 0x20 || *p == 0x7f) {
            return false;
        }
        switch (*p) {
        case '/': case '\\': case ':': case '*': case '?': case '"': case '<': case '>': case '|':
            return false;
        default:
            break;
        }
    }
    return true;
}

static bool make_full_path(const char *rel, char *out, size_t n)
{
    int w = snprintf(out, n, "%s%s", STORAGE_MOUNT, rel);
    return w > 0 && (size_t)w < n;
}

static bool join_rel(const char *dir, const char *name, char *out, size_t n)
{
    int w;
    if (strcmp(dir, "/") == 0) {
        w = snprintf(out, n, "/%s", name);
    } else {
        w = snprintf(out, n, "%s/%s", dir, name);
    }
    return w > 0 && (size_t)w < n;
}

static void split_parent(const char *rel, char *out, size_t n)
{
    const char *slash = strrchr(rel, '/');
    if (!slash || slash == rel) {
        snprintf(out, n, "/");
        return;
    }
    size_t len = (size_t)(slash - rel);
    if (len >= n) {
        len = n - 1;
    }
    memcpy(out, rel, len);
    out[len] = '\0';
}

/* ------------------------------------------------------------------------- */
/* HTTP response helpers                                                      */
/* ------------------------------------------------------------------------- */

static void chunk_str(httpd_req_t *req, const char *s)
{
    if (s && *s) {
        httpd_resp_send_chunk(req, s, strlen(s));
    }
}

static void chunk_html_escaped(httpd_req_t *req, const char *s)
{
    char out[256];
    size_t o = 0;
    if (!s) {
        return;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        const char *rep = NULL;
        switch (*p) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        default: break;
        }
        size_t need = rep ? strlen(rep) : 1;
        if (o + need > sizeof(out) - 1) {
            httpd_resp_send_chunk(req, out, o);
            o = 0;
        }
        if (rep) {
            memcpy(out + o, rep, need);
            o += need;
        } else {
            out[o++] = (char)*p;
        }
    }
    if (o) {
        httpd_resp_send_chunk(req, out, o);
    }
}

static bool get_query_param(httpd_req_t *req, const char *key, char *out, size_t out_size)
{
    char query[1024];
    char raw[RAW_MAX];
    if (out_size == 0) {
        return false;
    }
    out[0] = '\0';
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return false;
    }
    if (httpd_query_key_value(query, key, raw, sizeof(raw)) != ESP_OK) {
        return false;
    }
    url_decode(raw, out, out_size);
    return true;
}

static void send_html_head(httpd_req_t *req, const char *title)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    chunk_str(req, "<!DOCTYPE html><html lang=\"");
    chunk_str(req, lang_is_ru() ? "ru" : "en");
    chunk_str(req, "\"><head><meta charset=\"utf-8\">"
                   "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                   "<title>");
    chunk_html_escaped(req, title);
    chunk_str(req, "</title><style>");
    chunk_str(req, CSS_STR);
    chunk_str(req, "</style></head><body><div class=\"wrap\">");
}

static void send_banner(httpd_req_t *req, const app_status_t *st)
{
    const char *badge = T("WiFi mode", "Режим WiFi");
    const char *bcls = "badge";
    char meta[320];
    char ssid[33];
    wifi_ap_get_ssid(ssid, sizeof(ssid));

    if (st->mode == APP_MODE_USB) {
        badge = T("USB drive mode", "Режим USB-диска");
        bcls = "badge usb";
    } else if (st->mode == APP_MODE_NOSD || st->mode == APP_MODE_NOFS) {
        badge = T("SD error", "Ошибка SD");
        bcls = "badge err";
    }

    chunk_str(req, "<div class=\"top\"><h1>");
    chunk_str(req, T("T-Dongle S3 File Storage", "T-Dongle S3 Хранилище"));
    chunk_str(req, "</h1><a class=\"btn\" style=\"background:#334155\" href=\"/settings\">");
    chunk_str(req, T("Settings", "Настройки"));
    chunk_str(req, "</a><span class=\"");
    chunk_str(req, bcls);
    chunk_str(req, "\">");
    chunk_str(req, badge);
    chunk_str(req, "</span><div class=\"meta\">");

    if (st->mode == APP_MODE_USB) {
        snprintf(meta, sizeof(meta),
                 T("microSD is attached to the PC as a USB drive | AP %s",
                   "microSD подключена к ПК как USB-диск | AP %s"), ssid);
    } else if (st->mode == APP_MODE_WIFI) {
        char free_s[16];
        fmt_size((uint64_t)st->free_kb * 1024ULL, free_s, sizeof(free_s));
        snprintf(meta, sizeof(meta),
                 T("AP %s | http://%s | free %s | clients %u",
                   "AP %s | http://%s | свободно %s | клиентов %u"),
                 ssid, st->ip, free_s, (unsigned)st->clients);
    } else if (st->mode == APP_MODE_NOSD) {
        snprintf(meta, sizeof(meta),
                 T("No microSD card detected | AP %s | http://%s",
                   "microSD не найдена | AP %s | http://%s"), ssid, st->ip);
    } else {
        snprintf(meta, sizeof(meta),
                 T("microSD has no FAT32 filesystem | AP %s | http://%s",
                   "На microSD нет FAT32 | AP %s | http://%s"), ssid, st->ip);
    }
    chunk_html_escaped(req, meta);
    chunk_str(req, "</div></div>");
}

static void send_html_foot(httpd_req_t *req)
{
    chunk_str(req, "<div class=\"foot\">");
    chunk_str(req, T("T-Dongle S3 (ESP32-S3) &middot; WiFi &harr; USB storage",
                     "T-Dongle S3 (ESP32-S3) &middot; WiFi &harr; USB хранилище"));
    chunk_str(req, "</div></div></body></html>");
}

static esp_err_t send_message_page(httpd_req_t *req, const char *status, const char *title,
                                   const char *msg, const char *hint)
{
    app_status_t st;
    app_status_get(&st);
    if (status) {
        httpd_resp_set_status(req, status);
    }
    send_html_head(req, title);
    send_banner(req, &st);
    chunk_str(req, "<div class=\"card\"><h2>");
    chunk_html_escaped(req, title);
    chunk_str(req, "</h2><p style=\"margin:0 0 8px\">");
    chunk_html_escaped(req, msg);
    chunk_str(req, "</p>");
    if (hint && hint[0]) {
        chunk_str(req, "<p style=\"margin:0;color:#93a4b8;font-size:13px\">");
        chunk_html_escaped(req, hint);
        chunk_str(req, "</p>");
    }
    chunk_str(req, "<p style=\"margin:12px 0 0\"><a class=\"btn\" href=\"/\">");
    chunk_str(req, T("Refresh", "Обновить"));
    chunk_str(req, "</a></p></div>");
    send_html_foot(req);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t send_busy_page(httpd_req_t *req)
{
    return send_message_page(req, "503 Service Unavailable",
                             T("Storage is busy", "Хранилище занято"),
                             T("Another operation is still using the microSD card.",
                               "Другая операция ещё использует microSD-карту."),
                             T("Please try again in a moment.", "Попробуйте ещё раз через минуту."));
}

static esp_err_t send_usb_mode_page(httpd_req_t *req)
{
    return send_message_page(req, "503 Service Unavailable",
                             T("microSD is in USB drive mode", "microSD в режиме USB-диска"),
                             T("The card is currently exposed to the computer as a USB flash drive, "
                               "so files cannot be browsed over WiFi.",
                               "Карта сейчас отдана компьютеру как USB-флешка, "
                               "поэтому файлы недоступны по WiFi."),
                             T("Safely eject the drive on the PC, then press the BOOT button on the "
                               "dongle once to return to WiFi mode.",
                               "Безопасно извлеките диск на ПК, затем один раз нажмите кнопку BOOT, "
                               "чтобы вернуться в режим WiFi."));
}

static esp_err_t send_nofs_page(httpd_req_t *req, const char *status, const char *err)
{
    app_status_t st;
    app_status_get(&st);
    if (status) {
        httpd_resp_set_status(req, status);
    }
    send_html_head(req, T("microSD is not FAT32", "microSD не в FAT32"));
    send_banner(req, &st);
    chunk_str(req, "<div class=\"card\"><h2>");
    chunk_str(req, T("microSD is not FAT32", "microSD не в FAT32"));
    chunk_str(req, "</h2><p style=\"margin:0 0 8px\">");
    chunk_str(req, T("The card has no FAT32 filesystem that the file manager can use.",
                     "На карте нет файловой системы FAT32, доступной файловому менеджеру."));
    chunk_str(req, "</p>");
    if (err && err[0]) {
        chunk_str(req, "<p style=\"margin:0 0 8px;color:#ffb4ae\">");
        chunk_html_escaped(req, err);
        chunk_str(req, "</p>");
    }
    chunk_str(req, "<p style=\"margin:0 0 10px;color:#93a4b8;font-size:13px\">");
    chunk_str(req, T("You can format the card as FAT32 right here (all data on the card will be erased), "
                     "or press the BOOT button once to switch to USB drive mode and format it on the PC.",
                     "Можно отформатировать карту в FAT32 прямо здесь (все данные на карте будут удалены) "
                     "или нажать кнопку BOOT один раз, перейти в режим USB-диска и отформатировать её на ПК."));
    chunk_str(req, "</p><div class=\"row\"><form method=\"post\" action=\"/format\" onsubmit=\"return confirm('");
    chunk_str(req, T("Format microSD as FAT32? All data on the card will be erased.",
                     "Отформатировать microSD в FAT32? Все данные на карте будут удалены."));
    chunk_str(req, "')\"><button class=\"del\" type=\"submit\">");
    chunk_str(req, T("Format as FAT32", "Форматировать в FAT32"));
    chunk_str(req, "</button></form><a class=\"btn\" style=\"background:#334155\" href=\"/\">");
    chunk_str(req, T("Refresh", "Обновить"));
    chunk_str(req, "</a></div></div>");
    send_html_foot(req);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t send_no_sd_page(httpd_req_t *req)
{
    app_status_t st;
    app_status_get(&st);
    if (!st.card_ok) {
        return send_message_page(req, "503 Service Unavailable",
                                 T("No microSD card", "Нет microSD-карты"),
                                 T("No card was detected in the microSD card slot.",
                                   "Карта не обнаружена в слоте microSD."),
                                 T("Insert a FAT32-formatted microSD card, then press the BOOT button "
                                   "once (or hold it for 2.5 seconds) to retry.",
                                   "Вставьте отформатированную в FAT32 microSD-карту и нажмите кнопку "
                                   "BOOT один раз (или удерживайте ~2.5 с) для повтора."));
    }
    return send_nofs_page(req, "503 Service Unavailable", NULL);
}

static esp_err_t redirect_to_dir(httpd_req_t *req, const char *rel,
                                 const char *ok_msg, const char *err_msg)
{
    char loc[1700];
    char qrel[Q_MAX];
    char qmsg[520];
    int n = 0;

    url_encode(rel, qrel, sizeof(qrel));
    n = snprintf(loc, sizeof(loc), "/?dir=%s", qrel);
    if (n < 0 || (size_t)n >= sizeof(loc)) {
        n = snprintf(loc, sizeof(loc), "/");
    } else {
        if (ok_msg && ok_msg[0]) {
            url_encode(ok_msg, qmsg, sizeof(qmsg));
            int w = snprintf(loc + n, sizeof(loc) - (size_t)n, "&msg=%s", qmsg);
            if (w > 0 && (size_t)(n + w) < sizeof(loc)) {
                n += w;
            }
        }
        if (err_msg && err_msg[0]) {
            url_encode(err_msg, qmsg, sizeof(qmsg));
            int w = snprintf(loc + n, sizeof(loc) - (size_t)n, "&err=%s", qmsg);
            if (w > 0 && (size_t)(n + w) < sizeof(loc)) {
                n += w;
            }
        }
    }
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", loc);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

static const char *content_type_for(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) {
        return "application/octet-stream";
    }
    dot++;
    if (strcasecmp(dot, "html") == 0 || strcasecmp(dot, "htm") == 0) return "text/html";
    if (strcasecmp(dot, "css") == 0) return "text/css";
    if (strcasecmp(dot, "js") == 0) return "application/javascript";
    if (strcasecmp(dot, "json") == 0) return "application/json";
    if (strcasecmp(dot, "txt") == 0 || strcasecmp(dot, "log") == 0 || strcasecmp(dot, "md") == 0) return "text/plain";
    if (strcasecmp(dot, "pdf") == 0) return "application/pdf";
    if (strcasecmp(dot, "png") == 0) return "image/png";
    if (strcasecmp(dot, "jpg") == 0 || strcasecmp(dot, "jpeg") == 0) return "image/jpeg";
    if (strcasecmp(dot, "gif") == 0) return "image/gif";
    if (strcasecmp(dot, "webp") == 0) return "image/webp";
    if (strcasecmp(dot, "svg") == 0) return "image/svg+xml";
    if (strcasecmp(dot, "ico") == 0) return "image/x-icon";
    if (strcasecmp(dot, "mp3") == 0) return "audio/mpeg";
    if (strcasecmp(dot, "mp4") == 0) return "video/mp4";
    if (strcasecmp(dot, "zip") == 0) return "application/zip";
    return "application/octet-stream";
}

/* ------------------------------------------------------------------------- */
/* Directory listing                                                          */
/* ------------------------------------------------------------------------- */

typedef struct entry {
    struct entry *next;
    bool is_dir;
    uint32_t size;
    char name[];
} entry_t;

static int entry_cmp(const void *pa, const void *pb)
{
    const entry_t *a = *(const entry_t *const *)pa;
    const entry_t *b = *(const entry_t *const *)pb;
    if (a->is_dir != b->is_dir) {
        return a->is_dir ? -1 : 1;
    }
    return ci_cmp(a->name, b->name);
}

static esp_err_t list_handler(httpd_req_t *req)
{
    char raw[RAW_MAX];
    char rel[REL_MAX];
    char msg[160] = "";
    char err[160] = "";
    char tmp[512];

    if (get_query_param(req, "dir", raw, sizeof(raw))) {
        if (!sanitize_rel(raw, rel, sizeof(rel))) {
            return send_message_page(req, "400 Bad Request",
                                     T("Invalid path", "Неверный путь"),
                                     T("The requested folder path is not valid.",
                                       "Указанный путь к папке недопустим."), "");
        }
    } else {
        strcpy(rel, "/");
    }
    if (get_query_param(req, "msg", tmp, sizeof(tmp))) {
        snprintf(msg, sizeof(msg), "%.*s", (int)(sizeof(msg) - 1), tmp);
    }
    if (get_query_param(req, "err", tmp, sizeof(tmp))) {
        snprintf(err, sizeof(err), "%.*s", (int)(sizeof(err) - 1), tmp);
    }

    if (!storage_fs_lock(400)) {
        return send_busy_page(req);
    }
    if (storage_is_usb_mode()) {
        storage_fs_unlock();
        return send_usb_mode_page(req);
    }
    if (!storage_app_ready()) {
        storage_fs_unlock();
        return send_no_sd_page(req);
    }

    char full[FULL_MAX];
    make_full_path(rel, full, sizeof(full));
    DIR *d = opendir(full);
    if (!d) {
        storage_fs_unlock();
        return send_message_page(req, "404 Not Found",
                                 T("Folder not found", "Папка не найдена"),
                                 T("The requested folder does not exist on the microSD card.",
                                   "Запрошенная папка не найдена на microSD-карте."),
                                 T("Use the root link on the file manager page.",
                                   "Используйте ссылку на корень на странице файлового менеджера."));
    }

    entry_t *list = NULL;
    int count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        size_t nl = strlen(de->d_name);
        if (nl == 0 || nl > 200) {
            continue;
        }
        entry_t *e = (entry_t *)malloc(sizeof(entry_t) + nl + 1);
        if (!e) {
            break;
        }
        memcpy(e->name, de->d_name, nl + 1);
        e->is_dir = false;
        e->size = 0;
        e->next = list;
        char cfull[FULL_MAX];
        char crel[REL_MAX];
        if (join_rel(rel, de->d_name, crel, sizeof(crel)) && make_full_path(crel, cfull, sizeof(cfull))) {
            struct stat stt;
            if (stat(cfull, &stt) == 0) {
                e->is_dir = S_ISDIR(stt.st_mode);
                e->size = e->is_dir ? 0 : (uint32_t)stt.st_size;
            }
        }
        list = e;
        count++;
    }
    closedir(d);

    entry_t **arr = NULL;
    if (count > 0) {
        arr = (entry_t **)malloc(sizeof(entry_t *) * (size_t)count);
        if (arr) {
            int i = 0;
            for (entry_t *e = list; e && i < count; e = e->next) {
                arr[i++] = e;
            }
            count = i;
            qsort(arr, (size_t)count, sizeof(entry_t *), entry_cmp);
        } else {
            count = 0; /* cannot sort: fall back to "empty" rather than crash */
        }
    }

    app_status_t st;
    app_status_get(&st);
    send_html_head(req, T("T-Dongle S3 File Manager", "T-Dongle S3 Файловый менеджер"));
    send_banner(req, &st);

    if (msg[0]) {
        chunk_str(req, "<div class=\"msg ok\">");
        chunk_html_escaped(req, msg);
        chunk_str(req, "</div>");
    }
    if (err[0]) {
        chunk_str(req, "<div class=\"msg err\">");
        chunk_html_escaped(req, err);
        chunk_str(req, "</div>");
    }

    /* Breadcrumb */
    chunk_str(req, "<div class=\"crumb\"><a href=\"/\">");
    chunk_str(req, T("root", "корень"));
    chunk_str(req, "</a>");
    {
        char acc[REL_MAX] = "";
        const char *p = rel;
        while (*p == '/') {
            p++;
        }
        while (*p) {
            const char *seg = p;
            while (*p && *p != '/') {
                p++;
            }
            size_t len = (size_t)(p - seg);
            if (len > 0 && len < 210) {
                char segbuf[212];
                memcpy(segbuf, seg, len);
                segbuf[len] = '\0';
                size_t al = strlen(acc);
                if (al + 1 + len < sizeof(acc)) {
                    acc[al++] = '/';
                    memcpy(acc + al, seg, len);
                    al += len;
                    acc[al] = '\0';
                    char q[Q_MAX];
                    url_encode(acc, q, sizeof(q));
                    chunk_str(req, " / <a href=\"/?dir=");
                    chunk_str(req, q);
                    chunk_str(req, "\">");
                    chunk_html_escaped(req, segbuf);
                    chunk_str(req, "</a>");
                }
            }
            if (*p == '/') {
                p++;
            }
        }
    }
    chunk_str(req, "</div>");

    /* Upload + new folder forms */
    char qdir[Q_MAX];
    url_encode(rel, qdir, sizeof(qdir));
    chunk_str(req, "<div class=\"card\"><form id=\"upform\" method=\"post\" action=\"/upload?dir=");
    chunk_str(req, qdir);
    chunk_str(req, "\" enctype=\"multipart/form-data\"><div id=\"drop\" class=\"drop\" data-up=\"");
    chunk_html_escaped(req, T("Uploading", "Загрузка"));
    chunk_str(req, "\" data-fail=\"");
    chunk_html_escaped(req, T("Upload failed", "Ошибка загрузки"));
    chunk_str(req, "\"><p>");
    chunk_html_escaped(req, T("Drag & drop files here, or choose files:",
                              "Перетащите файлы сюда или выберите их:"));
    chunk_str(req, "</p><div class=\"row\"><input id=\"upfile\" type=\"file\" name=\"file\" multiple required>"
                   "<button id=\"upbtn\" type=\"submit\">");
    chunk_str(req, T("Upload", "Загрузить"));
    chunk_str(req, "</button></div><div id=\"upprog\" class=\"prog\"><i></i></div>"
                   "<div id=\"uptxt\" class=\"ptxt\"></div></div></form>"
                   "<form method=\"post\" action=\"/mkdir\"><div class=\"row\">"
                   "<input type=\"hidden\" name=\"dir\" value=\"");
    chunk_html_escaped(req, rel);
    chunk_str(req, "\"><input type=\"text\" name=\"name\" placeholder=\"");
    chunk_html_escaped(req, T("New folder", "Новая папка"));
    chunk_str(req, "\" maxlength=\"120\" required><button class=\"gray\" type=\"submit\">");
    chunk_str(req, T("New folder", "Создать папку"));
    chunk_str(req, "</button></div></form></div>");

    /* File table */
    chunk_str(req, "<div class=\"card\" style=\"padding:4px 10px\"><table><thead><tr><th>");
    chunk_str(req, T("Name", "Имя"));
    chunk_str(req, "</th><th style=\"text-align:right\">");
    chunk_str(req, T("Size", "Размер"));
    chunk_str(req, "</th><th>");
    chunk_str(req, T("Actions", "Действия"));
    chunk_str(req, "</th></tr></thead><tbody>");
    if (count == 0) {
        chunk_str(req, "<tr><td colspan=\"3\" style=\"color:#93a4b8\">");
        chunk_str(req, T("This folder is empty.", "Папка пуста."));
        chunk_str(req, "</td></tr>");
    }
    for (int i = 0; i < count; i++) {
        entry_t *e = arr[i];
        char crel[REL_MAX];
        char qchild[Q_MAX];
        join_rel(rel, e->name, crel, sizeof(crel));
        url_encode(crel, qchild, sizeof(qchild));

        chunk_str(req, "<tr><td>");
        if (e->is_dir) {
            chunk_str(req, "<a href=\"/?dir=");
            chunk_str(req, qchild);
            chunk_str(req, "\">[DIR] ");
        } else {
            chunk_str(req, "<a href=\"/download?file=");
            chunk_str(req, qchild);
            chunk_str(req, "\">");
        }
        chunk_html_escaped(req, e->name);
        chunk_str(req, e->is_dir ? "/" : "");
        chunk_str(req, "</a></td><td class=\"sz\">");
        if (e->is_dir) {
            chunk_str(req, T("folder", "папка"));
        } else {
            char sz[16];
            fmt_size(e->size, sz, sizeof(sz));
            chunk_str(req, sz);
        }
        chunk_str(req, "</td><td class=\"act\">");
        if (e->is_dir) {
            chunk_str(req, "<form method=\"post\" action=\"/delete?path=");
            chunk_str(req, qchild);
            chunk_str(req, "\" onsubmit=\"return confirm('");
            chunk_html_escaped(req, T("Delete this folder?", "Удалить эту папку?"));
            chunk_str(req, "');\"><button class=\"del\" type=\"submit\">");
            chunk_str(req, T("Delete", "Удалить"));
            chunk_str(req, "</button></form>");
        } else {
            chunk_str(req, "<a class=\"btn\" href=\"/download?file=");
            chunk_str(req, qchild);
            chunk_str(req, "\">");
            chunk_str(req, T("Save", "Скачать"));
            chunk_str(req, "</a> <form method=\"post\" action=\"/rename\">"
                           "<input type=\"hidden\" name=\"path\" value=\"");
            chunk_html_escaped(req, crel);
            chunk_str(req, "\"><input type=\"text\" name=\"name\" value=\"");
            chunk_html_escaped(req, e->name);
            chunk_str(req, "\" maxlength=\"200\" required><button class=\"gray\" type=\"submit\">");
            chunk_str(req, T("Rename", "Переименовать"));
            chunk_str(req, "</button></form> <form method=\"post\" action=\"/delete?path=");
            chunk_str(req, qchild);
            chunk_str(req, "\" onsubmit=\"return confirm('");
            chunk_html_escaped(req, T("Delete this file?", "Удалить этот файл?"));
            chunk_str(req, "');\"><button class=\"del\" type=\"submit\">");
            chunk_str(req, T("Delete", "Удалить"));
            chunk_str(req, "</button></form>");
        }
        chunk_str(req, "</td></tr>");
    }
    chunk_str(req, "</tbody></table></div>");

    /* Drag-and-drop / progress-bar upload (progressive enhancement over the plain form). */
    chunk_str(req,
        "<script>(function(){"
        "var d=document.getElementById('drop'),f=document.getElementById('upform'),i=document.getElementById('upfile');"
        "if(!d||!f||!i||!window.FormData||!window.XMLHttpRequest)return;"
        "var p=document.getElementById('upprog'),b=p.firstChild,t=document.getElementById('uptxt'),busy=false;"
        "function upload(fs){"
        "if(busy||!fs||!fs.length)return;busy=true;"
        "var fd=new FormData();"
        "for(var k=0;k<fs.length;k++){fd.append('file',fs[k],fs[k].name);}"
        "var x=new XMLHttpRequest();"
        "x.open('POST',f.getAttribute('action'),true);"
        "p.className='prog';p.style.display='block';b.style.width='0%';"
        "t.textContent=d.getAttribute('data-up')+' 0%';"
        "x.upload.onprogress=function(e){if(e.lengthComputable){var q=Math.round(e.loaded*100/e.total);b.style.width=q+'%';t.textContent=d.getAttribute('data-up')+' '+q+'%';}};"
        "x.onload=function(){"
        "if(x.status>=200&&x.status<400){var u=x.responseURL;if(u&&u.indexOf('/upload')<0){location.href=u;}else{location.reload();}}"
        "else{p.className='prog err';t.textContent=d.getAttribute('data-fail')+' (HTTP '+x.status+')';busy=false;}"
        "};"
        "x.onerror=function(){p.className='prog err';t.textContent=d.getAttribute('data-fail');busy=false;};"
        "x.send(fd);"
        "}"
        "f.addEventListener('submit',function(e){if(i.files&&i.files.length){e.preventDefault();upload(i.files);}});"
        "function over(e){e.preventDefault();e.stopPropagation();}"
        "function hl(e){over(e);d.classList.add('over');}"
        "d.addEventListener('dragenter',hl);d.addEventListener('dragover',hl);"
        "d.addEventListener('dragleave',function(e){over(e);d.classList.remove('over');});"
        "d.addEventListener('drop',function(e){over(e);d.classList.remove('over');if(e.dataTransfer&&e.dataTransfer.files&&e.dataTransfer.files.length)upload(e.dataTransfer.files);});"
        "window.addEventListener('dragover',function(e){e.preventDefault();});"
        "window.addEventListener('drop',function(e){e.preventDefault();});"
        "})();</script>");

    send_html_foot(req);
    httpd_resp_send_chunk(req, NULL, 0);

    for (entry_t *e = list; e;) {
        entry_t *nx = e->next;
        free(e);
        e = nx;
    }
    free(arr);
    storage_fs_unlock();
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* Upload (streaming multipart/form-data parser)                             */
/* ------------------------------------------------------------------------- */

#define MS_SOCK_BUF 2048
#define UP_WIN_SIZE 4096
#define UP_PB_SIZE  (UP_WIN_SIZE + 64)

typedef struct {
    httpd_req_t *req;
    size_t left;               /* body bytes not yet received from the socket */
    uint8_t buf[MS_SOCK_BUF];
    size_t pos, len;
    uint8_t pb[UP_PB_SIZE];    /* push-back bytes (already read from socket) */
    size_t pb_pos, pb_len;
    bool sock_err;
} mstream_t;

static size_t ms_refill(mstream_t *s)
{
    if (s->pos < s->len) {
        return s->len - s->pos;
    }
    if (s->left == 0) {
        return 0;
    }
    size_t want = sizeof(s->buf);
    if (want > s->left) {
        want = s->left;
    }
    for (int tries = 0; tries < 6; tries++) {
        int n = httpd_req_recv(s->req, (char *)s->buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            s->sock_err = (n < 0);
            s->left = 0;
            return 0;
        }
        s->pos = 0;
        s->len = (size_t)n;
        s->left -= (size_t)n;
        return s->len;
    }
    s->sock_err = true;
    s->left = 0;
    return 0;
}

static int ms_getc(mstream_t *s)
{
    if (s->pb_pos < s->pb_len) {
        return s->pb[s->pb_pos++];
    }
    if (s->pos >= s->len && ms_refill(s) == 0) {
        return -1;
    }
    return s->buf[s->pos++];
}

static size_t ms_read(mstream_t *s, uint8_t *dst, size_t n)
{
    size_t got = 0;
    while (got < n) {
        if (s->pb_pos < s->pb_len) {
            size_t take = s->pb_len - s->pb_pos;
            if (take > n - got) {
                take = n - got;
            }
            memcpy(dst + got, s->pb + s->pb_pos, take);
            s->pb_pos += take;
            got += take;
            continue;
        }
        if (s->pos >= s->len && ms_refill(s) == 0) {
            break;
        }
        size_t take = s->len - s->pos;
        if (take > n - got) {
            take = n - got;
        }
        memcpy(dst + got, s->buf + s->pos, take);
        s->pos += take;
        got += take;
    }
    return got;
}

static void ms_unread(mstream_t *s, const uint8_t *data, size_t n)
{
    if (n == 0) {
        return;
    }
    if (n > sizeof(s->pb)) {
        n = sizeof(s->pb);
    }
    size_t existing = s->pb_len - s->pb_pos;
    if (existing + n > sizeof(s->pb)) {
        existing = 0;
    }
    if (existing > 0) {
        memmove(s->pb + n, s->pb + s->pb_pos, existing);
    }
    memcpy(s->pb, data, n);
    s->pb_pos = 0;
    s->pb_len = n + existing;
}

static int ms_read_line(mstream_t *s, char *line, size_t n)
{
    size_t i = 0;
    for (;;) {
        int c = ms_getc(s);
        if (c < 0) {
            if (i == 0) {
                return -1;
            }
            break;
        }
        if (c == '\n') {
            break;
        }
        if (i + 1 < n) {
            line[i++] = (char)c;
        }
    }
    while (i > 0 && line[i - 1] == '\r') {
        i--;
    }
    line[i] = '\0';
    return (int)i;
}

/*
 * Stream the current part body into f (if not NULL) until the delimiter
 * "\r\n--boundary" is found. Bytes following the delimiter are pushed back
 * into the stream. Returns true when the delimiter was found.
 */
static bool up_stream(mstream_t *s, const char *delim, size_t dlen, FILE *f,
                      uint8_t *win, size_t wcap, uint64_t *written, bool *write_err)
{
    size_t wlen = 0;
    for (;;) {
        if (wlen < wcap) {
            wlen += ms_read(s, win + wlen, wcap - wlen);
        }
        bool found = false;
        size_t idx = 0;
        if (wlen >= dlen) {
            for (size_t i = 0; i + dlen <= wlen; i++) {
                if (win[i] == (uint8_t)delim[0] &&
                    memcmp(win + i + 1, delim + 1, dlen - 1) == 0) {
                    found = true;
                    idx = i;
                    break;
                }
            }
        }
        if (found) {
            if (f && idx > 0) {
                if (fwrite(win, 1, idx, f) != idx) {
                    *write_err = true;
                } else {
                    *written += idx;
                }
            }
            size_t after = wlen - (idx + dlen);
            if (after > 0) {
                ms_unread(s, win + idx + dlen, after);
            }
            return true;
        }
        if (wlen < wcap && wlen < dlen) {
            /* End of stream before any delimiter. */
            if (f && wlen > 0) {
                if (fwrite(win, 1, wlen, f) != wlen) {
                    *write_err = true;
                } else {
                    *written += wlen;
                }
            }
            return false;
        }
        /* Flush everything except the last dlen-1 bytes (possible delimiter prefix). */
        size_t keep = dlen - 1;
        size_t flush = (wlen > keep) ? (wlen - keep) : 0;
        if (f && flush > 0) {
            if (fwrite(win, 1, flush, f) != flush) {
                *write_err = true;
            } else {
                *written += flush;
            }
        }
        if (keep > 0 && flush > 0) {
            memmove(win, win + flush, keep);
        }
        wlen = keep;
        if (s->sock_err) {
            return false;
        }
    }
}

static void extract_filename(const char *line, char *out, size_t n)
{
    out[0] = '\0';
    const char *p = ci_strstr(line, "filename*=");
    if (p) {
        p += 10;
        const char *q = strstr(p, "''");
        if (q) {
            p = q + 2;
        } else {
            const char *semi = strchr(p, ';');
            if (semi) {
                p = semi + 1;
            }
        }
        char raw[256];
        size_t o = 0;
        while (*p && *p != ';' && o + 1 < sizeof(raw)) {
            if (*p == '"') {
                p++;
                continue;
            }
            raw[o++] = *p++;
        }
        raw[o] = '\0';
        url_decode(raw, out, n);
        if (out[0]) {
            return;
        }
    }
    p = ci_strstr(line, "filename=");
    if (p) {
        p += 9;
        while (*p == ' ') {
            p++;
        }
        if (*p == '"') {
            p++;
            const char *e = strchr(p, '"');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            if (len >= n) {
                len = n - 1;
            }
            memcpy(out, p, len);
            out[len] = '\0';
        } else {
            const char *e = strchr(p, ';');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\r')) {
                len--;
            }
            if (len >= n) {
                len = n - 1;
            }
            memcpy(out, p, len);
            out[len] = '\0';
        }
    }
}

static esp_err_t upload_handler(httpd_req_t *req)
{
    char raw[RAW_MAX] = "/";
    char rel[REL_MAX];
    if (get_query_param(req, "dir", raw, sizeof(raw))) {
        if (!sanitize_rel(raw, rel, sizeof(rel))) {
            return send_message_page(req, "400 Bad Request",
                                     T("Invalid folder", "Неверная папка"),
                                     T("The upload target folder is not valid.",
                                       "Папка для загрузки недопустима."), "");
        }
    } else {
        strcpy(rel, "/");
    }

    char ct[200];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof(ct)) != ESP_OK ||
        strncasecmp(ct, "multipart/form-data", 19) != 0) {
        return send_message_page(req, "400 Bad Request",
                                 T("Bad request", "Неверный запрос"),
                                 T("Upload must use multipart/form-data.",
                                   "Загрузка должна использовать multipart/form-data."), "");
    }
    char *bp = (char *)ci_strstr(ct, "boundary=");
    if (!bp) {
        return send_message_page(req, "400 Bad Request",
                                 T("Bad request", "Неверный запрос"),
                                 T("Missing multipart boundary.", "Отсутствует граница multipart."), "");
    }
    bp += 9;
    char boundary[80];
    if (*bp == '"') {
        bp++;
        const char *e = strchr(bp, '"');
        size_t len = e ? (size_t)(e - bp) : strlen(bp);
        if (len >= sizeof(boundary)) {
            len = sizeof(boundary) - 1;
        }
        memcpy(boundary, bp, len);
        boundary[len] = '\0';
    } else {
        const char *e = bp;
        while (*e && *e != ';' && *e != ' ' && *e != '\r') {
            e++;
        }
        size_t len = (size_t)(e - bp);
        if (len >= sizeof(boundary)) {
            len = sizeof(boundary) - 1;
        }
        memcpy(boundary, bp, len);
        boundary[len] = '\0';
    }
    size_t blen = strlen(boundary);
    if (blen == 0 || blen > 70) {
        return send_message_page(req, "400 Bad Request",
                                 T("Bad request", "Неверный запрос"),
                                 T("Invalid multipart boundary.", "Недопустимая граница multipart."), "");
    }

    char delim[80];
    int dn = snprintf(delim, sizeof(delim), "\r\n--%s", boundary);
    if (dn <= 0 || (size_t)dn >= sizeof(delim)) {
        return send_message_page(req, "400 Bad Request",
                                 T("Bad request", "Неверный запрос"),
                                 T("Invalid multipart boundary.", "Недопустимая граница multipart."), "");
    }
    size_t dlen = (size_t)dn;
    char first[90];
    snprintf(first, sizeof(first), "--%s", boundary);

    if (!storage_fs_lock(400)) {
        return send_busy_page(req);
    }
    if (storage_is_usb_mode()) {
        storage_fs_unlock();
        return send_usb_mode_page(req);
    }
    if (!storage_app_ready()) {
        storage_fs_unlock();
        return send_no_sd_page(req);
    }

    mstream_t *s = (mstream_t *)calloc(1, sizeof(*s));
    uint8_t *win = (uint8_t *)malloc(UP_WIN_SIZE);
    if (!s || !win) {
        free(s);
        free(win);
        storage_fs_unlock();
        return send_message_page(req, "500 Internal Server Error",
                                 T("Out of memory", "Недостаточно памяти"),
                                 T("Not enough memory to process the upload.",
                                   "Недостаточно памяти для обработки загрузки."), "");
    }
    s->req = req;
    s->left = req->content_len;

    char line[300];
    int uploaded = 0;
    int failed = 0;
    char first_err[64] = "";
    bool proto_err = false;

    int l = ms_read_line(s, line, sizeof(line));
    if (l < 0 || strcmp(line, first) != 0) {
        ESP_LOGW(TAG, "Multipart start line mismatch ('%s' vs '%s')", line, first);
        proto_err = true;
    }

    while (!proto_err) {
        char fname[256] = "";
        for (;;) {
            l = ms_read_line(s, line, sizeof(line));
            if (l < 0) {
                proto_err = true;
                break;
            }
            if (l == 0) {
                break;
            }
            if (strncasecmp(line, "Content-Disposition:", 20) == 0) {
                extract_filename(line, fname, sizeof(fname));
            }
        }
        if (proto_err) {
            break;
        }

        FILE *f = NULL;
        char full[FULL_MAX];
        bool saving = false;
        if (fname[0]) {
            const char *bn = base_name(fname);
            if (!valid_name(bn)) {
                failed++;
                if (!first_err[0]) {
                    snprintf(first_err, sizeof(first_err), "%s",
                             T("Invalid file name", "Недопустимое имя файла"));
                }
            } else {
                char child[REL_MAX];
                if (!join_rel(rel, bn, child, sizeof(child)) ||
                    !make_full_path(child, full, sizeof(full))) {
                    failed++;
                    if (!first_err[0]) {
                        snprintf(first_err, sizeof(first_err), "%s",
                                 T("Path too long", "Слишком длинный путь"));
                    }
                } else {
                    f = fopen(full, "wb");
                    if (!f) {
                        failed++;
                        if (!first_err[0]) {
                            snprintf(first_err, sizeof(first_err), "%s",
                                     T("Cannot create file", "Не удалось создать файл"));
                        }
                    } else {
                        saving = true;
                    }
                }
            }
        }

        uint64_t written = 0;
        bool werr = false;
        bool ok = up_stream(s, delim, dlen, f, win, UP_WIN_SIZE, &written, &werr);
        if (f) {
            if (fclose(f) != 0) {
                werr = true;
            }
        }
        if (saving) {
            if (!ok || werr) {
                remove(full);
                failed++;
                if (!first_err[0]) {
                    snprintf(first_err, sizeof(first_err), "%s",
                             werr ? T("Write failed (card full?)", "Ошибка записи (карта заполнена?)")
                                  : T("Upload interrupted", "Загрузка прервана"));
                }
                ESP_LOGW(TAG, "Upload failed: %s (%s)", full, first_err);
            } else {
                uploaded++;
                app_status_stat(STAT_UP, (uint32_t)written);
                app_status_event(T("Up: %s", "Загр: %s"), base_name(full));
                ESP_LOGI(TAG, "Uploaded %llu bytes -> %s", (unsigned long long)written, full);
            }
        }
        if (!ok) {
            proto_err = true;
            break;
        }
        int c1 = ms_getc(s);
        int c2 = ms_getc(s);
        if (c1 == '-' && c2 == '-') {
            break;
        }
        if (c1 == '\r' && c2 == '\n') {
            continue;
        }
        ESP_LOGW(TAG, "Malformed multipart framing (0x%02x 0x%02x)", c1, c2);
        proto_err = true;
    }

    free(win);
    free(s);
    storage_refresh_space(); /* recursive lock: refresh free space right away */
    storage_fs_unlock();

    if (proto_err && uploaded == 0) {
        char m[160];
        snprintf(m, sizeof(m), "%s",
                 first_err[0] ? first_err
                              : T("The upload was interrupted or malformed.",
                                  "Загрузка прервана или повреждена."));
        return send_message_page(req, "400 Bad Request",
                                 T("Upload failed", "Ошибка загрузки"), m,
                                 T("Go back to the file manager and try again.",
                                   "Вернитесь в файловый менеджер и повторите попытку."));
    }

    char msg[128] = "";
    char err[260] = "";
    if (uploaded > 0) {
        snprintf(msg, sizeof(msg), T("Uploaded %d file(s)", "Загружено файлов: %d"), uploaded);
    } else if (failed == 0) {
        snprintf(err, sizeof(err), "%s", T("No files selected", "Файлы не выбраны"));
    }
    if (failed > 0) {
        if (first_err[0]) {
            snprintf(err, sizeof(err), T("%d file(s) failed: %s", "Не загружено файлов: %d (%s)"),
                     failed, first_err);
        } else {
            snprintf(err, sizeof(err), T("%d file(s) failed", "Не загружено файлов: %d"), failed);
        }
    }
    return redirect_to_dir(req, rel, msg[0] ? msg : NULL, err[0] ? err : NULL);
}

/* ------------------------------------------------------------------------- */
/* Download                                                                   */
/* ------------------------------------------------------------------------- */

static esp_err_t download_handler(httpd_req_t *req)
{
    char raw[RAW_MAX];
    char rel[REL_MAX];
    raw[0] = '\0';
    if (!get_query_param(req, "file", raw, sizeof(raw)) || !raw[0] ||
        !sanitize_rel(raw, rel, sizeof(rel)) || strcmp(rel, "/") == 0) {
        return send_message_page(req, "400 Bad Request",
                                 T("Invalid file", "Неверный файл"),
                                 T("No valid file was specified.", "Файл не указан."), "");
    }

    if (!storage_fs_lock(400)) {
        return send_busy_page(req);
    }
    if (storage_is_usb_mode()) {
        storage_fs_unlock();
        return send_usb_mode_page(req);
    }
    if (!storage_app_ready()) {
        storage_fs_unlock();
        return send_no_sd_page(req);
    }

    char full[FULL_MAX];
    make_full_path(rel, full, sizeof(full));
    struct stat stt;
    if (stat(full, &stt) != 0 || S_ISDIR(stt.st_mode)) {
        storage_fs_unlock();
        return send_message_page(req, "404 Not Found",
                                 T("File not found", "Файл не найден"),
                                 T("The requested file does not exist.", "Запрошенный файл не существует."), "");
    }
    FILE *f = fopen(full, "rb");
    if (!f) {
        storage_fs_unlock();
        return send_message_page(req, "404 Not Found",
                                 T("Cannot open file", "Не удалось открыть файл"),
                                 T("The file could not be opened.", "Файл не удалось открыть."), "");
    }

    const char *bn = base_name(rel);
    char ascii[128];
    size_t ao = 0;
    for (const unsigned char *p = (const unsigned char *)bn; *p && ao + 1 < sizeof(ascii); p++) {
        unsigned char c = *p;
        if (c < 0x20 || c >= 0x7f || c == '"' || c == '\\' || c == ';') {
            c = '_';
        }
        ascii[ao++] = (char)c;
    }
    ascii[ao] = '\0';
    char enc[Q_MAX];
    url_encode(bn, enc, sizeof(enc));
    char disp[Q_MAX + 220];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"; filename*=UTF-8''%s",
             ascii[0] ? ascii : "file.bin", enc);

    httpd_resp_set_type(req, content_type_for(rel));
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");

    uint8_t *buf = (uint8_t *)malloc(8192);
    if (!buf) {
        fclose(f);
        storage_fs_unlock();
        return send_message_page(req, "500 Internal Server Error",
                                 T("Out of memory", "Недостаточно памяти"),
                                 T("Not enough memory to transfer the file.",
                                   "Недостаточно памяти для передачи файла."), "");
    }

    uint32_t total = 0;
    for (;;) {
        size_t n = fread(buf, 1, 8192, f);
        if (n == 0) {
            break;
        }
        if (httpd_resp_send_chunk(req, (const char *)buf, n) != ESP_OK) {
            break;
        }
        total += (uint32_t)n;
    }
    free(buf);
    fclose(f);
    httpd_resp_send_chunk(req, NULL, 0);

    app_status_stat(STAT_DOWN, total);
    app_status_event(T("Down: %s", "Скач: %s"), bn);
    ESP_LOGI(TAG, "Downloaded %u bytes: %s", (unsigned)total, full);
    storage_fs_unlock();
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* Delete / mkdir / rename                                                    */
/* ------------------------------------------------------------------------- */

static bool read_form_body(httpd_req_t *req, char *buf, size_t n)
{
    size_t len = req->content_len;
    if (len >= n) {
        return false;
    }
    size_t got = 0;
    int timeouts = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 5) {
                return false;
            }
            continue;
        }
        if (r <= 0) {
            return false;
        }
        got += (size_t)r;
    }
    buf[got] = '\0';
    return true;
}

static void drain_body(httpd_req_t *req)
{
    char tmp[128];
    size_t left = req->content_len;
    while (left > 0) {
        size_t want = left < sizeof(tmp) ? left : sizeof(tmp);
        int r = httpd_req_recv(req, tmp, want);
        if (r <= 0) {
            break;
        }
        left -= (size_t)r;
    }
}

static bool form_get(const char *body, const char *key, char *out, size_t n)
{
    size_t kl = strlen(key);
    const char *p = body;
    if (n == 0) {
        return false;
    }
    out[0] = '\0';
    while (p && *p) {
        if (strncmp(p, key, kl) == 0 && p[kl] == '=') {
            const char *v = p + kl + 1;
            const char *amp = strchr(v, '&');
            size_t len = amp ? (size_t)(amp - v) : strlen(v);
            char raw[RAW_MAX];
            if (len >= sizeof(raw)) {
                len = sizeof(raw) - 1;
            }
            memcpy(raw, v, len);
            raw[len] = '\0';
            url_decode(raw, out, n);
            return true;
        }
        const char *amp = strchr(p, '&');
        p = amp ? amp + 1 : NULL;
    }
    return false;
}

static esp_err_t delete_handler(httpd_req_t *req)
{
    char raw[RAW_MAX];
    char rel[REL_MAX];
    bool have = get_query_param(req, "path", raw, sizeof(raw));
    if (req->content_len > 0) {
        drain_body(req);
    }
    if (!have || !raw[0] || !sanitize_rel(raw, rel, sizeof(rel)) || strcmp(rel, "/") == 0) {
        return send_message_page(req, "400 Bad Request",
                                 T("Invalid path", "Неверный путь"),
                                 T("This path cannot be deleted.", "Этот путь нельзя удалить."), "");
    }

    if (!storage_fs_lock(400)) {
        return send_busy_page(req);
    }
    if (storage_is_usb_mode()) {
        storage_fs_unlock();
        return send_usb_mode_page(req);
    }
    if (!storage_app_ready()) {
        storage_fs_unlock();
        return send_no_sd_page(req);
    }

    char full[FULL_MAX];
    make_full_path(rel, full, sizeof(full));
    char parent[REL_MAX];
    split_parent(rel, parent, sizeof(parent));

    struct stat stt;
    bool ok = false;
    bool is_dir = false;
    if (stat(full, &stt) == 0) {
        is_dir = S_ISDIR(stt.st_mode);
        ok = is_dir ? (rmdir(full) == 0) : (remove(full) == 0);
    }
    if (ok) {
        app_status_stat(STAT_DEL, 0);
        app_status_event(T("Del: %s", "Удал: %s"), base_name(rel));
    }
    storage_refresh_space();
    storage_fs_unlock();

    if (ok) {
        return redirect_to_dir(req, parent, T("Deleted", "Удалено"), NULL);
    }
    return redirect_to_dir(req, parent, NULL,
                          is_dir ? T("Folder is not empty or cannot be removed",
                                     "Папка не пуста или не удаляется")
                                 : T("Delete failed", "Ошибка удаления"));
}

static esp_err_t mkdir_handler(httpd_req_t *req)
{
    char body[1700];
    char raw_dir[300] = "/";
    char raw_name[220];
    if (!read_form_body(req, body, sizeof(body))) {
        return send_message_page(req, "400 Bad Request",
                                 T("Bad request", "Неверный запрос"),
                                 T("Malformed form data.", "Повреждённые данные формы."), "");
    }
    if (!form_get(body, "dir", raw_dir, sizeof(raw_dir))) {
        strcpy(raw_dir, "/");
    }
    if (!form_get(body, "name", raw_name, sizeof(raw_name)) || !raw_name[0]) {
        return redirect_to_dir(req, "/", NULL, T("Folder name is empty", "Имя папки не указано"));
    }
    char rel_dir[REL_MAX];
    if (!sanitize_rel(raw_dir, rel_dir, sizeof(rel_dir))) {
        return redirect_to_dir(req, "/", NULL, T("Invalid folder path", "Неверный путь к папке"));
    }
    if (!valid_name(raw_name)) {
        return redirect_to_dir(req, rel_dir, NULL, T("Invalid folder name", "Недопустимое имя папки"));
    }

    if (!storage_fs_lock(400)) {
        return send_busy_page(req);
    }
    if (storage_is_usb_mode()) {
        storage_fs_unlock();
        return send_usb_mode_page(req);
    }
    if (!storage_app_ready()) {
        storage_fs_unlock();
        return send_no_sd_page(req);
    }

    char child[REL_MAX];
    char full[FULL_MAX];
    bool ok = join_rel(rel_dir, raw_name, child, sizeof(child)) &&
              make_full_path(child, full, sizeof(full)) &&
              (mkdir(full, 0777) == 0);
    if (ok) {
        app_status_stat(STAT_MKDIR, 0);
        app_status_event(T("Mkdir: %s", "Папка: %s"), raw_name);
    }
    storage_fs_unlock();

    if (ok) {
        return redirect_to_dir(req, rel_dir, T("Folder created", "Папка создана"), NULL);
    }
    return redirect_to_dir(req, rel_dir, NULL,
                          T("Cannot create folder (name exists?)", "Не удалось создать папку (уже существует?)"));
}

static esp_err_t rename_handler(httpd_req_t *req)
{
    char body[1700];
    char raw_path[RAW_MAX];
    char raw_name[220];
    if (!read_form_body(req, body, sizeof(body))) {
        return send_message_page(req, "400 Bad Request",
                                 T("Bad request", "Неверный запрос"),
                                 T("Malformed form data.", "Повреждённые данные формы."), "");
    }
    if (!form_get(body, "path", raw_path, sizeof(raw_path)) ||
        !form_get(body, "name", raw_name, sizeof(raw_name)) || !raw_path[0] || !raw_name[0]) {
        return redirect_to_dir(req, "/", NULL,
                               T("Missing rename fields", "Не указаны поля для переименования"));
    }
    char rel[REL_MAX];
    if (!sanitize_rel(raw_path, rel, sizeof(rel)) || strcmp(rel, "/") == 0) {
        return send_message_page(req, "400 Bad Request",
                                 T("Invalid path", "Неверный путь"),
                                 T("This path cannot be renamed.", "Этот путь нельзя переименовать."), "");
    }
    char parent[REL_MAX];
    split_parent(rel, parent, sizeof(parent));
    if (!valid_name(raw_name)) {
        return redirect_to_dir(req, parent, NULL, T("Invalid file name", "Недопустимое имя файла"));
    }

    if (!storage_fs_lock(400)) {
        return send_busy_page(req);
    }
    if (storage_is_usb_mode()) {
        storage_fs_unlock();
        return send_usb_mode_page(req);
    }
    if (!storage_app_ready()) {
        storage_fs_unlock();
        return send_no_sd_page(req);
    }

    char child[REL_MAX];
    char src[FULL_MAX];
    char dst[FULL_MAX];
    struct stat stt;
    bool ok = join_rel(parent, raw_name, child, sizeof(child)) &&
              make_full_path(rel, src, sizeof(src)) &&
              make_full_path(child, dst, sizeof(dst)) &&
              (stat(src, &stt) == 0) &&
              (rename(src, dst) == 0);
    if (ok) {
        app_status_stat(STAT_RENAME, 0);
        app_status_event(T("Rename: %s", "Переим: %s"), raw_name);
    }
    storage_fs_unlock();

    if (ok) {
        return redirect_to_dir(req, parent, T("Renamed", "Переименовано"), NULL);
    }
    return redirect_to_dir(req, parent, NULL,
                          T("Rename failed (name exists?)", "Ошибка переименования (имя занято?)"));
}

/* ------------------------------------------------------------------------- */
/* Format microSD as FAT32                                                    */
/* ------------------------------------------------------------------------- */

static esp_err_t format_handler(httpd_req_t *req)
{
    if (req->content_len > 0) {
        drain_body(req);
    }

    if (!storage_fs_lock(400)) {
        return send_busy_page(req);
    }
    if (storage_is_usb_mode()) {
        storage_fs_unlock();
        return send_usb_mode_page(req);
    }
    if (!storage_card_ok()) {
        storage_fs_unlock();
        return send_no_sd_page(req);
    }

    esp_err_t ret = storage_format_fat32();
    storage_fs_unlock();

    if (ret == ESP_OK) {
        const char *msg = T("microSD formatted as FAT32", "microSD отформатирована в FAT32");
        app_status_event("%s", msg);
        ESP_LOGI(TAG, "microSD formatted as FAT32 via web");
        return redirect_to_dir(req, "/", msg, NULL);
    }

    ESP_LOGE(TAG, "microSD format failed: %s (detail=%s)", esp_err_to_name(ret),
             storage_sd_detail());
    const char *msg;
    if (ret == ESP_ERR_NO_MEM) {
        msg = T("Not enough memory to format the card. Close other transfers and try again.",
                "Недостаточно памяти для форматирования карты. Закройте другие передачи и повторите.");
    } else {
        msg = T("The card could not be formatted as FAT32. Check that it is not write-protected "
                "or damaged, then try again.",
                "Не удалось отформатировать карту в FAT32. Проверьте, что она не защищена от записи "
                "и не повреждена, затем повторите.");
    }
    char hint[96];
    snprintf(hint, sizeof(hint), T("Status: %s", "Состояние: %s"), storage_sd_detail());
    return send_message_page(req, "500 Internal Server Error",
                             T("Format failed", "Ошибка форматирования"), msg, hint);
}

/* ------------------------------------------------------------------------- */
/* JSON status API                                                            */
/* ------------------------------------------------------------------------- */

static void json_escape(const char *src, char *dst, size_t n)
{
    size_t o = 0;
    if (n == 0) {
        return;
    }
    for (const unsigned char *p = (const unsigned char *)src; *p && o + 1 < n; p++) {
        if (*p == '"' || *p == '\\') {
            if (o + 2 >= n) {
                break;
            }
            dst[o++] = '\\';
            dst[o++] = (char)*p;
        } else if (*p < 0x20) {
            if (o + 6 >= n) {
                break;
            }
            o += (size_t)snprintf(dst + o, n - o, "\\u%04x", *p);
        } else {
            dst[o++] = (char)*p;
        }
    }
    dst[o] = '\0';
}

static esp_err_t status_handler(httpd_req_t *req)
{
    app_status_t st;
    app_status_get(&st);
    app_config_t cfg;
    app_config_get(&cfg);
    const char *mode = "boot";
    switch (st.mode) {
    case APP_MODE_WIFI: mode = "wifi"; break;
    case APP_MODE_USB: mode = "usb"; break;
    case APP_MODE_NOSD: mode = "nosd"; break;
    case APP_MODE_NOFS: mode = "nofs"; break;
    default: break;
    }
    char ev[APP_EVENT_LEN * 2 + 16];
    json_escape(st.last_event, ev, sizeof(ev));
    char ssid_raw[33];
    wifi_ap_get_ssid(ssid_raw, sizeof(ssid_raw));
    char ssid[sizeof(ssid_raw) * 2 + 8];
    json_escape(ssid_raw, ssid, sizeof(ssid));
    bool pass_custom = strcmp(cfg.wifi_pass, AP_PASSWORD) != 0;
    uint32_t heap_free = (uint32_t)esp_get_free_heap_size();
    uint32_t heap_min = (uint32_t)esp_get_minimum_free_heap_size();
    uint32_t heap_largest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    char out[1400];
    int n = snprintf(out, sizeof(out),
                     "{\"mode\":\"%s\",\"card_ok\":%s,\"fs_ok\":%s,\"usb_attached\":%s,\"wifi_up\":%s,"
                     "\"ip\":\"%s\",\"ssid\":\"%s\",\"clients\":%u,\"total_kb\":%u,\"free_kb\":%u,"
                     "\"up_count\":%u,\"down_count\":%u,\"del_count\":%u,\"mkdir_count\":%u,"
                     "\"rename_count\":%u,\"lang\":\"%s\",\"boot_mode\":\"%s\","
                     "\"webdav\":%s,\"webdav_running\":%s,\"ftp\":%s,\"ftp_running\":%s,"
                     "\"bt\":%s,\"bt_running\":%s,\"bt_connected\":%s,"
                     "\"heap_free\":%u,\"heap_min\":%u,\"heap_largest\":%u,"
                     "\"wifi_pass_custom\":%s,\"last_event\":\"%s\"}",
                     mode,
                     st.card_ok ? "true" : "false",
                     st.sd_ok ? "true" : "false",
                     st.usb_attached ? "true" : "false",
                     st.wifi_up ? "true" : "false",
                     st.ip,
                     ssid,
                     (unsigned)st.clients,
                     (unsigned)st.total_kb,
                     (unsigned)st.free_kb,
                     (unsigned)st.up_count,
                     (unsigned)st.down_count,
                     (unsigned)st.del_count,
                     (unsigned)st.mkdir_count,
                     (unsigned)st.rename_count,
                     cfg.lang == CFG_LANG_RU ? "ru" : "en",
                     cfg.boot_mode == CFG_BOOT_USB ? "usb" : "wifi",
                     cfg.webdav_enabled ? "true" : "false",
                     webdav_server_is_running() ? "true" : "false",
                     cfg.ftp_enabled ? "true" : "false",
                     ftp_server_is_running() ? "true" : "false",
                     cfg.bt_enabled ? "true" : "false",
                     bt_server_is_running() ? "true" : "false",
                     bt_server_is_connected() ? "true" : "false",
                     (unsigned)heap_free,
                     (unsigned)heap_min,
                     (unsigned)heap_largest,
                     pass_custom ? "true" : "false",
                     ev);
    if (n < 0 || (size_t)n >= sizeof(out)) {
        n = 0;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, out, n);
}

/* ------------------------------------------------------------------------- */
/* Settings page                                                              */
/* ------------------------------------------------------------------------- */

static esp_err_t redirect_settings(httpd_req_t *req, const char *msg, const char *err)
{
    char loc[1400];
    char qmsg[520];
    int n = snprintf(loc, sizeof(loc), "/settings");
    bool has_q = false;
    if (n < 0 || (size_t)n >= sizeof(loc)) {
        n = 0;
        loc[0] = '\0';
    }
    if (msg && msg[0]) {
        url_encode(msg, qmsg, sizeof(qmsg));
        int w = snprintf(loc + n, sizeof(loc) - (size_t)n, "%cmsg=%s", has_q ? '&' : '?', qmsg);
        if (w > 0 && (size_t)(n + w) < sizeof(loc)) {
            n += w;
            has_q = true;
        }
    }
    if (err && err[0]) {
        url_encode(err, qmsg, sizeof(qmsg));
        int w = snprintf(loc + n, sizeof(loc) - (size_t)n, "%cerr=%s", has_q ? '&' : '?', qmsg);
        if (w > 0 && (size_t)(n + w) < sizeof(loc)) {
            n += w;
        }
    }
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", loc);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t settings_get_handler(httpd_req_t *req)
{
    char tmp[512];
    char msg[256] = "";
    char err[256] = "";
    if (get_query_param(req, "msg", tmp, sizeof(tmp))) {
        snprintf(msg, sizeof(msg), "%.*s", (int)(sizeof(msg) - 1), tmp);
    }
    if (get_query_param(req, "err", tmp, sizeof(tmp))) {
        snprintf(err, sizeof(err), "%.*s", (int)(sizeof(err) - 1), tmp);
    }

    app_config_t cfg;
    app_config_get(&cfg);
    app_status_t st;
    app_status_get(&st);
    char pwd[64];
    wifi_ap_get_password(pwd, sizeof(pwd));

    send_html_head(req, T("Settings", "Настройки"));
    send_banner(req, &st);

    if (msg[0]) {
        chunk_str(req, "<div class=\"msg ok\">");
        chunk_html_escaped(req, msg);
        chunk_str(req, "</div>");
    }
    if (err[0]) {
        chunk_str(req, "<div class=\"msg err\">");
        chunk_html_escaped(req, err);
        chunk_str(req, "</div>");
    }

    chunk_str(req, "<form method=\"post\" action=\"/settings\">");

    /* Language */
    chunk_str(req, "<div class=\"card\"><h2>");
    chunk_str(req, T("Interface", "Интерфейс"));
    chunk_str(req, "</h2><div class=\"setrow\"><label>");
    chunk_str(req, T("Language", "Язык"));
    chunk_str(req, "</label><select name=\"lang\"><option value=\"0\"");
    if (cfg.lang != CFG_LANG_RU) {
        chunk_str(req, " selected");
    }
    chunk_str(req, ">English</option><option value=\"1\"");
    if (cfg.lang == CFG_LANG_RU) {
        chunk_str(req, " selected");
    }
    chunk_str(req, ">Русский</option></select></div>");
    chunk_str(req, "<p class=\"hint\">");
    chunk_str(req, T("Applies immediately to the web pages and the LCD screen.",
                     "Применяется сразу к веб-страницам и экрану устройства."));
    chunk_str(req, "</p></div>");

    /* Boot mode + servers */
    chunk_str(req, "<div class=\"card\"><h2>");
    chunk_str(req, T("Startup and servers", "Загрузка и серверы"));
    chunk_str(req, "</h2><div class=\"setrow\"><label>");
    chunk_str(req, T("Boot mode", "Режим при загрузке"));
    chunk_str(req, "</label><select name=\"boot\"><option value=\"0\"");
    if (cfg.boot_mode != CFG_BOOT_USB) {
        chunk_str(req, " selected");
    }
    chunk_str(req, ">");
    chunk_str(req, T("WiFi file server", "WiFi файловый сервер"));
    chunk_str(req, "</option><option value=\"1\"");
    if (cfg.boot_mode == CFG_BOOT_USB) {
        chunk_str(req, " selected");
    }
    chunk_str(req, ">");
    chunk_str(req, T("USB drive", "USB-диск"));
    chunk_str(req, "</option></select></div><p class=\"hint\">");
    chunk_str(req, T("Boot mode is applied on the next boot. The BOOT button still switches modes at any time.",
                     "Режим загрузки применяется при следующем включении. Кнопка BOOT по-прежнему переключает режимы в любой момент."));
    chunk_str(req, "</p><label class=\"opt\"><input type=\"checkbox\" name=\"webdav\" value=\"1\"");
    if (cfg.webdav_enabled) {
        chunk_str(req, " checked");
    }
    chunk_str(req, "> WebDAV ");
    {
        char svc[96];
        snprintf(svc, sizeof(svc), T("server (port %d)", "сервер (порт %d)"), WEBDAV_PORT);
        chunk_str(req, svc);
    }
    chunk_str(req, "</label><label class=\"opt\"><input type=\"checkbox\" name=\"ftp\" value=\"1\"");
    if (cfg.ftp_enabled) {
        chunk_str(req, " checked");
    }
    chunk_str(req, "> FTP ");
    {
        char svc[96];
        snprintf(svc, sizeof(svc), T("server (port %d, anonymous)", "сервер (порт %d, анонимный)"), FTP_PORT);
        chunk_str(req, svc);
    }
    chunk_str(req, "</label><p class=\"hint\">");
    chunk_str(req, T("Servers start together with the web interface in WiFi mode. "
                     "WebDAV: http://192.168.4.1:8080/ , FTP: ftp://192.168.4.1:21/ (user anonymous, empty password).",
                     "Серверы запускаются вместе с веб-интерфейсом в режиме WiFi. "
                     "WebDAV: http://192.168.4.1:8080/ , FTP: ftp://192.168.4.1:21/ (пользователь anonymous, пароль пустой)."));
    chunk_str(req, "</p></div>");

    /* WiFi access point (SSID + password are stored in NVS) */
    chunk_str(req, "<div class=\"card\"><h2>");
    chunk_str(req, T("WiFi access point", "Точка доступа WiFi"));
    chunk_str(req, "</h2><div class=\"setrow\"><label>");
    chunk_str(req, T("Network name (SSID)", "Имя сети (SSID)"));
    chunk_str(req, "</label><input type=\"text\" name=\"ssid\" maxlength=\"32\" required value=\"");
    chunk_html_escaped(req, cfg.ssid);
    chunk_str(req, "\"></div><div class=\"setrow\"><label>");
    chunk_str(req, T("Current password", "Текущий пароль"));
    chunk_str(req, "</label><b>");
    chunk_html_escaped(req, pwd);
    chunk_str(req, "</b> (");
    chunk_str(req, strcmp(cfg.wifi_pass, AP_PASSWORD) == 0 ? T("default", "по умолчанию")
                                                           : T("custom", "изменён"));
    chunk_str(req, ")</div><div class=\"setrow\"><label>");
    chunk_str(req, T("New password", "Новый пароль"));
    chunk_str(req, "</label><input type=\"password\" name=\"wifi_pass\" maxlength=\"63\" minlength=\"8\" "
                   "placeholder=\"8-63 ASCII\" autocomplete=\"new-password\"></div>");
    chunk_str(req, "<p class=\"hint\">");
    chunk_str(req, T("SSID: 1-32 UTF-8 bytes. Password: 8-63 printable ASCII characters, no spaces at the ends. "
                     "Leave the password field empty to keep the current one. Settings are stored in the device NVS. "
                     "Changing the SSID or password restarts the access point: reconnect to the new network.",
                     "SSID: 1–32 байта UTF-8. Пароль: 8–63 печатных ASCII-символа, без пробелов по краям. "
                     "Оставьте поле пароля пустым, чтобы не менять его. Настройки хранятся в NVS устройства. "
                     "Смена SSID или пароля перезапускает точку доступа: подключитесь к новой сети заново."));
    chunk_str(req, "</p></div>");

    /* Bluetooth LE */
    chunk_str(req, "<div class=\"card\"><h2>");
    chunk_str(req, T("Bluetooth LE", "Bluetooth LE"));
    chunk_str(req, "</h2><label class=\"opt\"><input type=\"checkbox\" name=\"bt\" value=\"1\"");
    if (cfg.bt_enabled) {
        chunk_str(req, " checked");
    }
    chunk_str(req, "> ");
    chunk_str(req, T("Enable BLE file upload (experimental)", "Разрешить приём файлов по BLE (экспериментально)"));
    chunk_str(req, "</label><p class=\"hint\">");
    chunk_str(req, T("ESP32-S3 supports Bluetooth LE only (no Classic Bluetooth), so the standard phone "
                     "\"Send via Bluetooth\" (OPP) is not available. When enabled, the dongle advertises as "
                     "\"TDongle-S3 BLE\" and accepts files into the microSD root via a small GATT service; "
                     "use tools/ble_upload.py (Python + bleak) on a PC. BLE speed is low.",
                     "ESP32-S3 поддерживает только Bluetooth LE (без классического Bluetooth), поэтому стандартная "
                     "отправка файлов с телефона «по Bluetooth» (OPP) недоступна. При включении донгл рекламируется как "
                     "\"TDongle-S3 BLE\" и принимает файлы в корень microSD через небольшой GATT-сервис; используйте "
                     "tools/ble_upload.py (Python + bleak) на ПК. Скорость BLE невысокая."));
    chunk_str(req, "</p><div class=\"btstate\">");
    {
        char bts[200];
        snprintf(bts, sizeof(bts), T("Status: %s", "Состояние: %s"),
                 bt_server_is_running()
                     ? (bt_server_is_connected() ? T("connected", "подключён")
                                                 : T("advertising", "ожидание подключения"))
                     : T("off", "выключен"));
        chunk_str(req, bts);
    }
    chunk_str(req, "</div></div>");

    chunk_str(req, "<div class=\"row\"><button type=\"submit\">");
    chunk_str(req, T("Save settings", "Сохранить настройки"));
    chunk_str(req, "</button> <a class=\"btn\" style=\"background:#334155\" href=\"/\">");
    chunk_str(req, T("File manager", "Файловый менеджер"));
    chunk_str(req, "</a></div></form>");

    /* Service endpoints */
    chunk_str(req, "<div class=\"card\" style=\"margin-top:12px\"><h2>");
    chunk_str(req, T("Network addresses", "Сетевые адреса"));
    chunk_str(req, "</h2><p style=\"font-size:13px;line-height:1.7;margin:0\">");
    char line[256];
    snprintf(line, sizeof(line), "Web UI: <a href=\"/\">http://%s/</a><br>", st.ip);
    chunk_str(req, line);
    snprintf(line, sizeof(line), "WebDAV: <b>http://%s:%d/</b> (%s)<br>", st.ip, WEBDAV_PORT,
             webdav_server_is_running() ? T("running", "запущен") : T("stopped", "остановлен"));
    chunk_str(req, line);
    snprintf(line, sizeof(line), "FTP: <b>ftp://%s:%d/</b> (%s)<br>", st.ip, FTP_PORT,
             ftp_server_is_running() ? T("running", "запущен") : T("stopped", "остановлен"));
    chunk_str(req, line);
    chunk_str(req, "BLE: ");
    chunk_str(req, bt_server_is_running() ? (bt_server_is_connected() ? T("connected", "подключён")
                                                                       : T("advertising", "ожидание подключения"))
                                          : T("off", "выключен"));
    chunk_str(req, "<br>WiFi AP: <b>");
    chunk_html_escaped(req, cfg.ssid);
    chunk_str(req, "</b></p></div>");

    send_html_foot(req);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t settings_post_handler(httpd_req_t *req)
{
    char body[2048];
    if (!read_form_body(req, body, sizeof(body))) {
        return send_message_page(req, "400 Bad Request",
                                 T("Bad request", "Неверный запрос"),
                                 T("Malformed form data.", "Повреждённые данные формы."), "");
    }

    char lang_s[8] = "0";
    char boot_s[8] = "0";
    char dav_s[8] = "0";
    char ftp_s[8] = "0";
    char bt_s[8] = "0";
    char ssid_s[80] = "";
    char newpass[80] = "";
    form_get(body, "lang", lang_s, sizeof(lang_s));
    form_get(body, "boot", boot_s, sizeof(boot_s));
    form_get(body, "webdav", dav_s, sizeof(dav_s));
    form_get(body, "ftp", ftp_s, sizeof(ftp_s));
    form_get(body, "bt", bt_s, sizeof(bt_s));
    form_get(body, "wifi_pass", newpass, sizeof(newpass));
    bool has_ssid = form_get(body, "ssid", ssid_s, sizeof(ssid_s));

    if (has_ssid && !wifi_ap_valid_ssid(ssid_s)) {
        return redirect_settings(req, NULL,
                                 T("Invalid SSID: 1-32 UTF-8 bytes, no spaces at the ends",
                                   "Недопустимый SSID: 1–32 байта UTF-8, без пробелов по краям"));
    }
    if (newpass[0] && !wifi_ap_valid_password(newpass)) {
        return redirect_settings(req, NULL,
                                 T("Invalid WiFi password: 8-63 printable ASCII characters, no spaces at the ends",
                                   "Недопустимый пароль WiFi: 8–63 печатных ASCII-символа, без пробелов по краям"));
    }

    app_config_t old_cfg;
    app_config_get(&old_cfg);
    app_config_t cfg = old_cfg;
    cfg.lang = (atoi(lang_s) == CFG_LANG_RU) ? CFG_LANG_RU : CFG_LANG_EN;
    cfg.boot_mode = (atoi(boot_s) == CFG_BOOT_USB) ? CFG_BOOT_USB : CFG_BOOT_WIFI;
    cfg.webdav_enabled = atoi(dav_s) ? 1 : 0;
    cfg.ftp_enabled = atoi(ftp_s) ? 1 : 0;
    cfg.bt_enabled = atoi(bt_s) ? 1 : 0;
    if (has_ssid) {
        strlcpy(cfg.ssid, ssid_s, sizeof(cfg.ssid));
    }
    if (newpass[0]) {
        strlcpy(cfg.wifi_pass, newpass, sizeof(cfg.wifi_pass));
    }

    /* Hot-apply the access point first: if the driver rejects it, keep the old settings. */
    bool ap_changed = strcmp(cfg.ssid, old_cfg.ssid) != 0 || strcmp(cfg.wifi_pass, old_cfg.wifi_pass) != 0;
    if (ap_changed) {
        esp_err_t aret = wifi_ap_set_credentials(cfg.ssid, cfg.wifi_pass);
        if (aret != ESP_OK) {
            return redirect_settings(req, NULL,
                                     T("Failed to apply WiFi AP settings", "Не удалось применить настройки WiFi AP"));
        }
    }

    esp_err_t ret = app_config_set(&cfg);
    if (ret != ESP_OK) {
        if (ap_changed) {
            wifi_ap_set_credentials(old_cfg.ssid, old_cfg.wifi_pass);
        }
        return redirect_settings(req, NULL,
                                 T("Failed to save settings", "Не удалось сохранить настройки"));
    }

    webdav_server_set_enabled(cfg.webdav_enabled != 0);
    ftp_server_set_enabled(cfg.ftp_enabled != 0);
    if (cfg.bt_enabled != old_cfg.bt_enabled ||
        bt_server_is_running() != (cfg.bt_enabled != 0)) {
        esp_err_t bret = bt_server_set_enabled(cfg.bt_enabled != 0);
        if (bret != ESP_OK) {
            ESP_LOGE(TAG, "BT apply failed: %s", esp_err_to_name(bret));
            app_status_event(T("BLE start failed", "Ошибка запуска BLE"));
        }
    }

    app_status_event(T("Settings saved", "Настройки сохранены"));
    ESP_LOGI(TAG, "Settings saved via web: lang=%s boot=%s webdav=%d ftp=%d bt=%d ssid=%s",
             cfg.lang == CFG_LANG_RU ? "ru" : "en",
             cfg.boot_mode == CFG_BOOT_USB ? "usb" : "wifi",
             cfg.webdav_enabled, cfg.ftp_enabled, cfg.bt_enabled, cfg.ssid);
    return redirect_settings(req, T("Settings saved", "Настройки сохранены"), NULL);
}

/* ------------------------------------------------------------------------- */
/* Server setup                                                               */
/* ------------------------------------------------------------------------- */

esp_err_t web_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 12288;
    config.max_uri_handlers = 12;
    config.max_open_sockets = 4;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 20;
    config.task_priority = tskIDLE_PRIORITY + 5;

    httpd_handle_t server = NULL;
    esp_err_t ret = httpd_start(&server, &config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(ret));
        return ret;
    }

    static const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = list_handler },
        { .uri = "/upload", .method = HTTP_POST, .handler = upload_handler },
        { .uri = "/download", .method = HTTP_GET, .handler = download_handler },
        { .uri = "/delete", .method = HTTP_POST, .handler = delete_handler },
        { .uri = "/mkdir", .method = HTTP_POST, .handler = mkdir_handler },
        { .uri = "/rename", .method = HTTP_POST, .handler = rename_handler },
        { .uri = "/format", .method = HTTP_POST, .handler = format_handler },
        { .uri = "/api/status", .method = HTTP_GET, .handler = status_handler },
        { .uri = "/settings", .method = HTTP_GET, .handler = settings_get_handler },
        { .uri = "/settings", .method = HTTP_POST, .handler = settings_post_handler },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        ret = httpd_register_uri_handler(server, &uris[i]);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", uris[i].uri, esp_err_to_name(ret));
        }
    }
    ESP_LOGI(TAG, "HTTP file server started on port 80");
    return ESP_OK;
}
