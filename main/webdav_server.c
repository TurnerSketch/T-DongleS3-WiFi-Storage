/*
 * Small WebDAV (class 1/2 subset) server for the T-Dongle S3 microSD storage.
 *
 * Runs on port 8080 in parallel with the web file manager on port 80 and uses
 * the same recursive filesystem lock (storage_fs_lock) and path rules.
 *
 * Supported: OPTIONS, GET, HEAD, PUT, DELETE, MKCOL, COPY, MOVE, PROPFIND,
 * PROPPATCH (read-only reply), LOCK and UNLOCK.  No authentication (device is
 * meant to be used inside its own WiFi AP).
 */
#include "webdav_server.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_config.h"
#include "app_status.h"
#include "board.h"
#include "storage.h"
#include "wifi_ap.h"

static const char *TAG = "webdav";

#define DAV_REL_MAX   224
#define DAV_FULL_MAX  256
#define DAV_PATH_MAX  1024
#define DAV_XML_MAX   3072
#define DAV_IO_BUF    4096
#define DAV_MAX_COPY_DEPTH 8

static httpd_handle_t s_server;
static SemaphoreHandle_t s_ctrl_lock;

/* ------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* ------------------------------------------------------------------------- */

static const char *dav_base_name(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') {
            b = p + 1;
        }
    }
    return b;
}

static int dav_hexval(int c)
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

static void dav_url_decode(const char *src, char *dst, size_t n)
{
    size_t o = 0;
    if (n == 0) {
        return;
    }
    for (size_t i = 0; src[i] && o + 1 < n; i++) {
        if (src[i] == '%' && dav_hexval((unsigned char)src[i + 1]) >= 0 &&
            dav_hexval((unsigned char)src[i + 2]) >= 0) {
            dst[o++] = (char)((dav_hexval((unsigned char)src[i + 1]) << 4) |
                              dav_hexval((unsigned char)src[i + 2]));
            i += 2;
        } else {
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
}

/* URL-encode a path; '/' is kept as a separator when keep_slash is true. */
static void dav_url_encode(const char *src, char *dst, size_t n, bool keep_slash)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    if (n == 0) {
        return;
    }
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        unsigned char c = *p;
        bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~' ||
                    (keep_slash && c == '/');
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
            dst[o++] = hex[c & 0x0F];
        }
    }
    dst[o] = '\0';
}

/* Normalise a path relative to the storage root (same rules as the web UI). */
static bool dav_sanitize_rel(const char *in, char *out, size_t out_size)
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
            if (c < 0x20 || c == 0x7F || c == '\\') {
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

static bool dav_make_full(const char *rel, char *out, size_t n)
{
    int w = snprintf(out, n, "%s%s", STORAGE_MOUNT, rel);
    return w > 0 && (size_t)w < n;
}

static bool dav_join_rel(const char *dir, const char *name, char *out, size_t n)
{
    int w;
    if (strcmp(dir, "/") == 0) {
        w = snprintf(out, n, "/%s", name);
    } else {
        w = snprintf(out, n, "%s/%s", dir, name);
    }
    return w > 0 && (size_t)w < n;
}

static void dav_split_parent(const char *rel, char *out, size_t n)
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

/* Decode the request URI (without query string) into a normalised relative path. */
static bool dav_uri_to_rel(const char *uri, char *rel, size_t n)
{
    if (!uri || uri[0] != '/') {
        return false;
    }
    char raw[DAV_PATH_MAX];
    size_t o = 0;
    for (const char *p = uri; *p && *p != '?' && o + 1 < sizeof(raw); p++) {
        raw[o++] = *p;
    }
    raw[o] = '\0';

    char decoded[DAV_PATH_MAX];
    dav_url_decode(raw, decoded, sizeof(decoded));
    return dav_sanitize_rel(decoded, rel, n);
}

/* Parse the Destination header into a normalised path. */
static bool dav_dest_to_rel(const char *dest, char *rel, size_t n)
{
    if (!dest || !dest[0]) {
        return false;
    }
    const char *path = dest;
    const char *scheme = strstr(dest, "://");
    if (scheme) {
        const char *slash = strchr(scheme + 3, '/');
        path = slash ? slash : "/";
    }
    return dav_uri_to_rel(path, rel, n);
}

static const char *dav_content_type(const char *name)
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
    if (strcasecmp(dot, "mp3") == 0) return "audio/mpeg";
    if (strcasecmp(dot, "mp4") == 0) return "video/mp4";
    if (strcasecmp(dot, "zip") == 0) return "application/zip";
    return "application/octet-stream";
}

static void dav_chunk(httpd_req_t *req, const char *s)
{
    if (s && *s) {
        httpd_resp_send_chunk(req, s, strlen(s));
    }
}

static void dav_chunk_escaped(httpd_req_t *req, const char *s)
{
    char buf[256];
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
        if (o + need > sizeof(buf) - 1) {
            httpd_resp_send_chunk(req, buf, o);
            o = 0;
        }
        if (rep) {
            memcpy(buf + o, rep, need);
            o += need;
        } else {
            buf[o++] = (char)*p;
        }
    }
    if (o) {
        httpd_resp_send_chunk(req, buf, o);
    }
}

static esp_err_t dav_text(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, msg ? msg : "", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t dav_status_only(httpd_req_t *req, const char *status)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

static void dav_drain_body(httpd_req_t *req)
{
    char tmp[256];
    size_t left = req->content_len;
    int timeouts = 0;
    while (left > 0) {
        size_t want = left < sizeof(tmp) ? left : sizeof(tmp);
        int r = httpd_req_recv(req, tmp, want);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 4) {
                break;
            }
            continue;
        }
        if (r <= 0) {
            break;
        }
        left -= (size_t)r;
    }
}

static bool dav_hdr(httpd_req_t *req, const char *name, char *out, size_t n)
{
    out[0] = '\0';
    return httpd_req_get_hdr_value_str(req, name, out, n) == ESP_OK;
}

/* Common entry checks: storage ready and FS lock held (caller unlocks). */
static bool dav_storage_lock(httpd_req_t *req)
{
    if (!storage_fs_lock(1500)) {
        dav_text(req, "503 Service Unavailable", "Storage is busy, try again");
        return false;
    }
    if (storage_is_usb_mode() || !storage_app_ready()) {
        storage_fs_unlock();
        dav_text(req, "503 Service Unavailable",
                 T("microSD storage is not available in the current mode",
                   "microSD недоступна в текущем режиме"));
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Tree helpers                                                               */
/* ------------------------------------------------------------------------- */

static bool dav_remove_tree(const char *full, int depth)
{
    struct stat stt;
    if (stat(full, &stt) != 0) {
        return false;
    }
    if (!S_ISDIR(stt.st_mode)) {
        return remove(full) == 0;
    }
    if (depth <= 0) {
        return false;
    }
    DIR *d = opendir(full);
    if (!d) {
        return false;
    }
    bool ok = true;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[DAV_FULL_MAX];
        int w = snprintf(child, sizeof(child), "%s/%s", full, de->d_name);
        if (w <= 0 || (size_t)w >= sizeof(child)) {
            ok = false;
            continue;
        }
        if (!dav_remove_tree(child, depth - 1)) {
            ok = false;
        }
    }
    closedir(d);
    if (!ok) {
        return false;
    }
    return rmdir(full) == 0;
}

static bool dav_copy_tree(const char *src_full, const char *dst_full, int depth)
{
    struct stat stt;
    if (stat(src_full, &stt) != 0) {
        return false;
    }
    if (!S_ISDIR(stt.st_mode)) {
        FILE *in = fopen(src_full, "rb");
        if (!in) {
            return false;
        }
        FILE *out = fopen(dst_full, "wb");
        if (!out) {
            fclose(in);
            return false;
        }
        uint8_t *buf = (uint8_t *)malloc(DAV_IO_BUF);
        bool ok = buf != NULL;
        while (ok) {
            size_t n = fread(buf, 1, DAV_IO_BUF, in);
            if (n == 0) {
                break;
            }
            if (fwrite(buf, 1, n, out) != n) {
                ok = false;
            }
        }
        free(buf);
        if (fclose(out) != 0) {
            ok = false;
        }
        fclose(in);
        if (!ok) {
            remove(dst_full);
        }
        return ok;
    }

    if (mkdir(dst_full, 0777) != 0) {
        return false;
    }
    if (depth <= 0) {
        return true;
    }
    DIR *d = opendir(src_full);
    if (!d) {
        return false;
    }
    bool ok = true;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char sc[DAV_FULL_MAX];
        char dc[DAV_FULL_MAX];
        int w1 = snprintf(sc, sizeof(sc), "%s/%s", src_full, de->d_name);
        int w2 = snprintf(dc, sizeof(dc), "%s/%s", dst_full, de->d_name);
        if (w1 <= 0 || (size_t)w1 >= sizeof(sc) || w2 <= 0 || (size_t)w2 >= sizeof(dc) ||
            !dav_copy_tree(sc, dc, depth - 1)) {
            ok = false;
            break;
        }
    }
    closedir(d);
    return ok;
}

/* ------------------------------------------------------------------------- */
/* PROPFIND                                                                   */
/* ------------------------------------------------------------------------- */

static void dav_rfc1123(time_t t, char *out, size_t n)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, n, "%a, %d %b %Y %H:%M:%S GMT", &tm);
}

static void dav_iso8601(time_t t, char *out, size_t n)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static void dav_prop_entry(httpd_req_t *req, const char *rel, const char *display,
                           const struct stat *stt)
{
    bool is_dir = S_ISDIR(stt->st_mode);
    char enc[DAV_PATH_MAX];
    dav_url_encode(rel, enc, sizeof(enc), true);
    if (is_dir && strcmp(rel, "/") != 0) {
        size_t l = strlen(enc);
        if (l + 1 < sizeof(enc)) {
            enc[l] = '/';
            enc[l + 1] = '\0';
        }
    }
    char mod[40];
    char created[32];
    dav_rfc1123(stt->st_mtime, mod, sizeof(mod));
    dav_iso8601(stt->st_mtime, created, sizeof(created));

    dav_chunk(req, "<D:response><D:href>");
    dav_chunk_escaped(req, enc);
    dav_chunk(req, "</D:href><D:propstat><D:prop><D:displayname>");
    dav_chunk_escaped(req, display && display[0] ? display : "/");
    dav_chunk(req, "</D:displayname>");
    if (is_dir) {
        dav_chunk(req, "<D:resourcetype><D:collection/></D:resourcetype>");
    } else {
        char num[32];
        snprintf(num, sizeof(num), "%llu", (unsigned long long)stt->st_size);
        dav_chunk(req, "<D:resourcetype/><D:getcontentlength>");
        dav_chunk(req, num);
        dav_chunk(req, "</D:getcontentlength>");
    }
    dav_chunk(req, "<D:getlastmodified>");
    dav_chunk(req, mod);
    dav_chunk(req, "</D:getlastmodified><D:creationdate>");
    dav_chunk(req, created);
    dav_chunk(req, "</D:creationdate>");
    if (!is_dir) {
        dav_chunk(req, "<D:getcontenttype>");
        dav_chunk(req, dav_content_type(rel));
        dav_chunk(req, "</D:getcontenttype>");
    }
    dav_chunk(req,
              "<D:supportedlock><D:lockentry><D:lockscope><D:exclusive/></D:lockscope>"
              "<D:locktype><D:write/></D:locktype></D:lockentry></D:supportedlock>");
    dav_chunk(req,
              "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>");
}

static esp_err_t dav_propfind(httpd_req_t *req, const char *rel)
{
    char depth_hdr[32];
    bool shallow = false;
    if (dav_hdr(req, "Depth", depth_hdr, sizeof(depth_hdr))) {
        shallow = (strcmp(depth_hdr, "0") == 0);
    }
    dav_drain_body(req);

    if (!dav_storage_lock(req)) {
        return ESP_OK;
    }
    char full[DAV_FULL_MAX];
    struct stat stt;
    if (!dav_make_full(rel, full, sizeof(full)) || stat(full, &stt) != 0) {
        storage_fs_unlock();
        return dav_text(req, "404 Not Found", "Not found");
    }

    httpd_resp_set_status(req, "207 Multi-Status");
    httpd_resp_set_type(req, "application/xml; charset=utf-8");
    httpd_resp_set_hdr(req, "DAV", "1, 2");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    dav_chunk(req, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                   "<D:multistatus xmlns:D=\"DAV:\">");

    const char *self_name = (strcmp(rel, "/") == 0) ? "/" : dav_base_name(rel);
    dav_prop_entry(req, rel, self_name, &stt);

    if (!shallow && S_ISDIR(stt.st_mode)) {
        DIR *d = opendir(full);
        if (d) {
            struct dirent *de;
            int count = 0;
            while ((de = readdir(d)) != NULL) {
                if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                    continue;
                }
                if (strlen(de->d_name) > 200) {
                    continue;
                }
                char child_rel[DAV_REL_MAX];
                char child_full[DAV_FULL_MAX];
                struct stat cst;
                if (!dav_join_rel(rel, de->d_name, child_rel, sizeof(child_rel)) ||
                    !dav_make_full(child_rel, child_full, sizeof(child_full)) ||
                    stat(child_full, &cst) != 0) {
                    continue;
                }
                dav_prop_entry(req, child_rel, de->d_name, &cst);
                if (++count >= 2000) {
                    break;
                }
            }
            closedir(d);
        }
    }

    dav_chunk(req, "</D:multistatus>");
    httpd_resp_send_chunk(req, NULL, 0);
    storage_fs_unlock();
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* GET / HEAD                                                                 */
/* ------------------------------------------------------------------------- */

static void dav_html_entry(httpd_req_t *req, const char *rel, const struct stat *stt)
{
    char enc[DAV_PATH_MAX];
    dav_url_encode(rel, enc, sizeof(enc), true);
    bool is_dir = S_ISDIR(stt->st_mode);
    dav_chunk(req, "<a href=\"");
    dav_chunk_escaped(req, enc);
    if (is_dir && strcmp(rel, "/") != 0) {
        dav_chunk(req, "/");
    }
    dav_chunk(req, "\">");
    dav_chunk_escaped(req, strcmp(rel, "/") == 0 ? "/" : dav_base_name(rel));
    dav_chunk(req, is_dir ? "/</a><br>" : "</a><br>");
}

static esp_err_t dav_get(httpd_req_t *req, const char *rel, bool head)
{
    if (!dav_storage_lock(req)) {
        return ESP_OK;
    }
    char full[DAV_FULL_MAX];
    struct stat stt;
    if (!dav_make_full(rel, full, sizeof(full)) || stat(full, &stt) != 0) {
        storage_fs_unlock();
        return dav_text(req, "404 Not Found", "Not found");
    }

    if (S_ISDIR(stt.st_mode)) {
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        if (head) {
            storage_fs_unlock();
            return dav_status_only(req, "200 OK");
        }
        dav_chunk(req, "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>Index of ");
        dav_chunk_escaped(req, rel);
        dav_chunk(req, "</title></head><body><h3>Index of ");
        dav_chunk_escaped(req, rel);
        dav_chunk(req, "</h3>");
        if (strcmp(rel, "/") != 0) {
            dav_chunk(req, "<a href=\"../\">../</a><br>");
        }
        DIR *d = opendir(full);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0 ||
                    strlen(de->d_name) > 200) {
                    continue;
                }
                char child_rel[DAV_REL_MAX];
                char child_full[DAV_FULL_MAX];
                struct stat cst;
                if (dav_join_rel(rel, de->d_name, child_rel, sizeof(child_rel)) &&
                    dav_make_full(child_rel, child_full, sizeof(child_full)) &&
                    stat(child_full, &cst) == 0) {
                    dav_html_entry(req, child_rel, &cst);
                }
            }
            closedir(d);
        }
        dav_chunk(req, "</body></html>");
        httpd_resp_send_chunk(req, NULL, 0);
        storage_fs_unlock();
        return ESP_OK;
    }

    FILE *f = fopen(full, "rb");
    if (!f) {
        storage_fs_unlock();
        return dav_text(req, "403 Forbidden", "Cannot open file");
    }

    size_t fsize = (size_t)stt.st_size;
    char mod[40];
    dav_rfc1123(stt.st_mtime, mod, sizeof(mod));
    httpd_resp_set_type(req, dav_content_type(rel));
    httpd_resp_set_hdr(req, "Last-Modified", mod);
    httpd_resp_set_hdr(req, "Accept-Ranges", "none");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    if (head) {
        char len[32];
        snprintf(len, sizeof(len), "%u", (unsigned)fsize);
        httpd_resp_set_hdr(req, "Content-Length", len);
        fclose(f);
        storage_fs_unlock();
        return dav_status_only(req, "200 OK");
    }

    uint8_t *buf = (uint8_t *)malloc(DAV_IO_BUF);
    if (!buf) {
        fclose(f);
        storage_fs_unlock();
        return dav_text(req, "500 Internal Server Error", "Out of memory");
    }
    size_t total = 0;
    for (;;) {
        size_t n = fread(buf, 1, DAV_IO_BUF, f);
        if (n == 0) {
            break;
        }
        if (httpd_resp_send_chunk(req, (const char *)buf, n) != ESP_OK) {
            break;
        }
        total += n;
    }
    httpd_resp_send_chunk(req, NULL, 0);
    free(buf);
    fclose(f);

    app_status_stat(STAT_DOWN, (uint32_t)total);
    app_status_event(T("WebDAV down: %s", "WebDAV скач: %s"), dav_base_name(rel));
    ESP_LOGI(TAG, "GET %s (%u bytes)", rel, (unsigned)total);
    storage_fs_unlock();
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* PUT                                                                        */
/* ------------------------------------------------------------------------- */

static esp_err_t dav_put(httpd_req_t *req, const char *rel)
{
    if (strcmp(rel, "/") == 0) {
        dav_drain_body(req);
        return dav_text(req, "405 Method Not Allowed", "Cannot PUT a folder");
    }
    if (!dav_storage_lock(req)) {
        return ESP_OK;
    }
    char full[DAV_FULL_MAX];
    struct stat stt;
    bool existed = dav_make_full(rel, full, sizeof(full)) && stat(full, &stt) == 0;
    if (existed && S_ISDIR(stt.st_mode)) {
        storage_fs_unlock();
        dav_drain_body(req);
        return dav_text(req, "405 Method Not Allowed", "Target is a folder");
    }
    FILE *f = fopen(full, "wb");
    if (!f) {
        storage_fs_unlock();
        dav_drain_body(req);
        return dav_text(req, "409 Conflict", "Cannot create file (missing folder or read-only)");
    }

    uint8_t *buf = (uint8_t *)malloc(DAV_IO_BUF);
    if (!buf) {
        fclose(f);
        storage_fs_unlock();
        dav_drain_body(req);
        return dav_text(req, "500 Internal Server Error", "Out of memory");
    }

    size_t left = req->content_len;
    size_t total = 0;
    bool failed = false;
    int timeouts = 0;
    while (left > 0) {
        size_t want = left < DAV_IO_BUF ? left : DAV_IO_BUF;
        int r = httpd_req_recv(req, (char *)buf, want);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 8) {
                failed = true;
                break;
            }
            continue;
        }
        if (r <= 0) {
            failed = true;
            break;
        }
        if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) {
            failed = true;
            break;
        }
        left -= (size_t)r;
        total += (size_t)r;
    }
    free(buf);
    if (fclose(f) != 0) {
        failed = true;
    }
    if (failed) {
        remove(full);
    } else {
        app_status_stat(STAT_UP, (uint32_t)total);
        app_status_event(T("WebDAV up: %s", "WebDAV загр: %s"), dav_base_name(rel));
        ESP_LOGI(TAG, "PUT %s (%u bytes)", rel, (unsigned)total);
        storage_refresh_space();
    }
    storage_fs_unlock();

    if (!failed && strcmp(dav_base_name(rel), "passwd.txt") == 0) {
        wifi_ap_reload_password_from_sd();
    }
    if (failed) {
        return dav_text(req, "507 Insufficient Storage", "Upload failed (card full or interrupted)");
    }
    return dav_status_only(req, existed ? "204 No Content" : "201 Created");
}

/* ------------------------------------------------------------------------- */
/* DELETE / MKCOL / MOVE / COPY                                               */
/* ------------------------------------------------------------------------- */

static esp_err_t dav_delete(httpd_req_t *req, const char *rel)
{
    if (strcmp(rel, "/") == 0) {
        return dav_text(req, "403 Forbidden", "Cannot delete the root folder");
    }
    if (!dav_storage_lock(req)) {
        return ESP_OK;
    }
    char full[DAV_FULL_MAX];
    struct stat stt;
    if (!dav_make_full(rel, full, sizeof(full)) || stat(full, &stt) != 0) {
        storage_fs_unlock();
        return dav_text(req, "404 Not Found", "Not found");
    }
    bool ok = dav_remove_tree(full, DAV_MAX_COPY_DEPTH);
    if (ok) {
        app_status_stat(STAT_DEL, 0);
        app_status_event(T("WebDAV del: %s", "WebDAV удал: %s"), dav_base_name(rel));
        storage_refresh_space();
    }
    storage_fs_unlock();
    if (ok && strcmp(dav_base_name(rel), "passwd.txt") == 0) {
        wifi_ap_reload_password_from_sd();
    }
    if (!ok) {
        return dav_text(req, "409 Conflict", "Cannot delete (folder not empty or busy)");
    }
    return dav_status_only(req, "204 No Content");
}

static esp_err_t dav_mkcol(httpd_req_t *req, const char *rel)
{
    if (req->content_len > 0) {
        dav_drain_body(req);
        return dav_text(req, "415 Unsupported Media Type", "MKCOL body is not supported");
    }
    if (strcmp(rel, "/") == 0) {
        return dav_text(req, "405 Method Not Allowed", "Already exists");
    }
    if (!dav_storage_lock(req)) {
        return ESP_OK;
    }
    char full[DAV_FULL_MAX];
    struct stat stt;
    if (dav_make_full(rel, full, sizeof(full)) && stat(full, &stt) == 0) {
        storage_fs_unlock();
        return dav_text(req, "405 Method Not Allowed", "Already exists");
    }
    char parent[DAV_REL_MAX];
    char parent_full[DAV_FULL_MAX];
    dav_split_parent(rel, parent, sizeof(parent));
    struct stat pst;
    if (!dav_make_full(parent, parent_full, sizeof(parent_full)) ||
        stat(parent_full, &pst) != 0 || !S_ISDIR(pst.st_mode)) {
        storage_fs_unlock();
        return dav_text(req, "409 Conflict", "Parent folder does not exist");
    }
    bool ok = (mkdir(full, 0777) == 0);
    if (ok) {
        app_status_stat(STAT_MKDIR, 0);
        app_status_event(T("WebDAV mkdir: %s", "WebDAV папка: %s"), dav_base_name(rel));
    }
    storage_fs_unlock();
    if (!ok) {
        return dav_text(req, "405 Method Not Allowed", "Cannot create folder");
    }
    return dav_status_only(req, "201 Created");
}

static esp_err_t dav_move_copy(httpd_req_t *req, const char *rel, bool is_move)
{
    char dest_hdr[DAV_PATH_MAX];
    if (!dav_hdr(req, "Destination", dest_hdr, sizeof(dest_hdr)) || !dest_hdr[0]) {
        return dav_text(req, "400 Bad Request", "Missing Destination header");
    }
    char dst_rel[DAV_REL_MAX];
    if (!dav_dest_to_rel(dest_hdr, dst_rel, sizeof(dst_rel))) {
        return dav_text(req, "400 Bad Request", "Invalid Destination path");
    }
    if (strcmp(rel, "/") == 0 || strcmp(dst_rel, "/") == 0) {
        return dav_text(req, "403 Forbidden", "Cannot move/copy the root folder");
    }
    if (strcmp(rel, dst_rel) == 0) {
        return dav_status_only(req, "204 No Content");
    }

    char overwrite_hdr[8];
    bool overwrite = true;
    if (dav_hdr(req, "Overwrite", overwrite_hdr, sizeof(overwrite_hdr))) {
        if (strcasecmp(overwrite_hdr, "F") == 0) {
            overwrite = false;
        }
    }

    bool copy_depth_zero = false;
    if (!is_move) {
        char depth_hdr[32];
        if (dav_hdr(req, "Depth", depth_hdr, sizeof(depth_hdr)) && strcmp(depth_hdr, "0") == 0) {
            copy_depth_zero = true;
        }
    }

    if (!dav_storage_lock(req)) {
        return ESP_OK;
    }
    char src_full[DAV_FULL_MAX];
    char dst_full[DAV_FULL_MAX];
    struct stat sst, dstt;
    if (!dav_make_full(rel, src_full, sizeof(src_full)) || stat(src_full, &sst) != 0) {
        storage_fs_unlock();
        return dav_text(req, "404 Not Found", "Source not found");
    }
    size_t rel_len = strlen(rel);
    if (S_ISDIR(sst.st_mode) && strncmp(dst_rel, rel, rel_len) == 0 &&
        (rel_len == 1 || dst_rel[rel_len] == '/')) {
        storage_fs_unlock();
        return dav_text(req, "403 Forbidden", "Cannot copy/move a folder into itself");
    }
    bool dst_exists = dav_make_full(dst_rel, dst_full, sizeof(dst_full)) &&
                      stat(dst_full, &dstt) == 0;
    if (dst_exists && !overwrite) {
        storage_fs_unlock();
        return dav_text(req, "412 Precondition Failed", "Destination exists");
    }
    char dst_parent[DAV_REL_MAX];
    char dst_parent_full[DAV_FULL_MAX];
    dav_split_parent(dst_rel, dst_parent, sizeof(dst_parent));
    struct stat pst;
    if (!dav_make_full(dst_parent, dst_parent_full, sizeof(dst_parent_full)) ||
        stat(dst_parent_full, &pst) != 0 || !S_ISDIR(pst.st_mode)) {
        storage_fs_unlock();
        return dav_text(req, "409 Conflict", "Destination parent folder does not exist");
    }

    bool ok = true;
    if (dst_exists) {
        if (S_ISDIR(dstt.st_mode)) {
            ok = dav_remove_tree(dst_full, DAV_MAX_COPY_DEPTH);
        } else {
            ok = (remove(dst_full) == 0);
        }
        if (!ok) {
            storage_fs_unlock();
            return dav_text(req, "409 Conflict", "Cannot replace destination");
        }
    }

    if (is_move) {
        ok = (rename(src_full, dst_full) == 0);
        if (ok) {
            app_status_stat(STAT_RENAME, 0);
            app_status_event(T("WebDAV move: %s", "WebDAV перенос: %s"), dav_base_name(dst_rel));
        }
    } else {
        ok = dav_copy_tree(src_full, dst_full, (copy_depth_zero && S_ISDIR(sst.st_mode)) ? 0 : DAV_MAX_COPY_DEPTH);
        if (ok) {
            app_status_event(T("WebDAV copy: %s", "WebDAV копия: %s"), dav_base_name(dst_rel));
        }
    }
    if (ok) {
        storage_refresh_space();
    }
    storage_fs_unlock();
    if (ok && is_move &&
        (strcmp(dav_base_name(rel), "passwd.txt") == 0 || strcmp(dav_base_name(dst_rel), "passwd.txt") == 0)) {
        wifi_ap_reload_password_from_sd();
    }

    if (!ok) {
        return dav_text(req, "409 Conflict", is_move ? "Move failed" : "Copy failed");
    }
    return dav_status_only(req, dst_exists ? "204 No Content" : "201 Created");
}

/* ------------------------------------------------------------------------- */
/* LOCK / UNLOCK / PROPPATCH                                                  */
/* ------------------------------------------------------------------------- */

static uint32_t s_lock_seq;

static void dav_lock_xml(httpd_req_t *req, const char *rel, const char *token)
{
    char enc[DAV_PATH_MAX];
    dav_url_encode(rel, enc, sizeof(enc), true);
    dav_chunk(req, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                   "<D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
                   "<D:locktype><D:write/></D:locktype>"
                   "<D:lockscope><D:exclusive/></D:lockscope><D:depth>infinity</D:depth>"
                   "<D:owner><D:href>tdongle</D:href></D:owner>"
                   "<D:timeout>Second-3600</D:timeout><D:locktoken><D:href>");
    dav_chunk_escaped(req, token);
    dav_chunk(req, "</D:href></D:locktoken><D:lockroot><D:href>");
    dav_chunk_escaped(req, enc);
    dav_chunk(req, "</D:href></D:lockroot></D:activelock></D:lockdiscovery></D:prop>");
}

static esp_err_t dav_lock(httpd_req_t *req, const char *rel)
{
    dav_drain_body(req);
    if (!dav_storage_lock(req)) {
        return ESP_OK;
    }
    char full[DAV_FULL_MAX];
    struct stat stt;
    bool exists = dav_make_full(rel, full, sizeof(full)) && stat(full, &stt) == 0;
    storage_fs_unlock();

    if (!exists && strcmp(rel, "/") != 0) {
        /* Lock-null resource: allow writing a new file under an existing folder. */
        char parent[DAV_REL_MAX];
        dav_split_parent(rel, parent, sizeof(parent));
        if (!dav_storage_lock(req)) {
            return ESP_OK;
        }
        char pf[DAV_FULL_MAX];
        struct stat pst;
        bool parent_ok = dav_make_full(parent, pf, sizeof(pf)) && stat(pf, &pst) == 0 && S_ISDIR(pst.st_mode);
        storage_fs_unlock();
        if (!parent_ok) {
            return dav_text(req, "409 Conflict", "Parent folder does not exist");
        }
    }

    char token[80];
    snprintf(token, sizeof(token), "opaquelocktoken:tdongle-%08x-%04x",
             (unsigned)xTaskGetTickCount(), (unsigned)(++s_lock_seq & 0xFFFF));
    char hdr[96];
    snprintf(hdr, sizeof(hdr), "<%s>", token);

    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_type(req, "application/xml; charset=utf-8");
    httpd_resp_set_hdr(req, "Lock-Token", hdr);
    httpd_resp_set_hdr(req, "Timeout", "Second-3600");
    dav_lock_xml(req, rel, token);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t dav_proppatch(httpd_req_t *req, const char *rel)
{
    dav_drain_body(req);
    char enc[DAV_PATH_MAX];
    dav_url_encode(rel, enc, sizeof(enc), true);
    httpd_resp_set_status(req, "207 Multi-Status");
    httpd_resp_set_type(req, "application/xml; charset=utf-8");
    dav_chunk(req, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                   "<D:multistatus xmlns:D=\"DAV:\"><D:response><D:href>");
    dav_chunk_escaped(req, enc);
    dav_chunk(req, "</D:href><D:propstat><D:prop/><D:status>HTTP/1.1 403 Forbidden</D:status>"
                   "</D:propstat></D:response></D:multistatus>");
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* ------------------------------------------------------------------------- */
/* Dispatcher                                                                 */
/* ------------------------------------------------------------------------- */

static esp_err_t dav_handler(httpd_req_t *req)
{
    char rel[DAV_REL_MAX];
    if (!dav_uri_to_rel(req->uri, rel, sizeof(rel))) {
        dav_drain_body(req);
        return dav_text(req, "400 Bad Request", "Invalid path");
    }

    switch (req->method) {
    case HTTP_OPTIONS:
        dav_drain_body(req);
        httpd_resp_set_hdr(req, "DAV", "1, 2");
        httpd_resp_set_hdr(req, "MS-Author-Via", "DAV");
        httpd_resp_set_hdr(req, "Allow",
                           "OPTIONS, GET, HEAD, PUT, DELETE, PROPFIND, MKCOL, COPY, MOVE, LOCK, UNLOCK");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, NULL, 0);
    case HTTP_PROPFIND:
        return dav_propfind(req, rel);
    case HTTP_GET:
        return dav_get(req, rel, false);
    case HTTP_HEAD:
        return dav_get(req, rel, true);
    case HTTP_PUT:
        return dav_put(req, rel);
    case HTTP_DELETE:
        dav_drain_body(req);
        return dav_delete(req, rel);
    case HTTP_MKCOL:
        return dav_mkcol(req, rel);
    case HTTP_MOVE:
        dav_drain_body(req);
        return dav_move_copy(req, rel, true);
    case HTTP_COPY:
        dav_drain_body(req);
        return dav_move_copy(req, rel, false);
    case HTTP_LOCK:
        return dav_lock(req, rel);
    case HTTP_UNLOCK:
        dav_drain_body(req);
        return dav_status_only(req, "204 No Content");
    case HTTP_PROPPATCH:
        return dav_proppatch(req, rel);
    default:
        dav_drain_body(req);
        return dav_text(req, "405 Method Not Allowed", "Method not allowed");
    }
}

/* ------------------------------------------------------------------------- */
/* Server lifecycle                                                           */
/* ------------------------------------------------------------------------- */

static void ensure_ctrl_lock(void)
{
    if (!s_ctrl_lock) {
        s_ctrl_lock = xSemaphoreCreateMutex();
    }
}

bool webdav_server_is_running(void)
{
    return s_server != NULL;
}

esp_err_t webdav_server_set_enabled(bool enable)
{
    ensure_ctrl_lock();
    if (s_ctrl_lock) {
        xSemaphoreTake(s_ctrl_lock, portMAX_DELAY);
    }

    esp_err_t ret = ESP_OK;
    if (enable) {
        if (!s_server) {
            httpd_config_t config = HTTPD_DEFAULT_CONFIG();
            config.server_port = WEBDAV_PORT;
            config.ctrl_port = 32769;
            config.stack_size = 10240;
            config.max_uri_handlers = 2;
            config.max_open_sockets = 3;
            config.lru_purge_enable = true;
            config.recv_wait_timeout = 10;
            config.send_wait_timeout = 20;
            config.task_priority = tskIDLE_PRIORITY + 4;
            config.uri_match_fn = httpd_uri_match_wildcard;

            httpd_handle_t h = NULL;
            ret = httpd_start(&h, &config);
            if (ret == ESP_OK) {
                httpd_uri_t uri = {
                    .uri = "/*",
                    .method = HTTP_ANY,
                    .handler = dav_handler,
                    .user_ctx = NULL,
                };
                ret = httpd_register_uri_handler(h, &uri);
                if (ret == ESP_OK) {
                    s_server = h;
                    ESP_LOGI(TAG, "WebDAV server started on port %d", WEBDAV_PORT);
                } else {
                    ESP_LOGE(TAG, "WebDAV register handler failed: %s", esp_err_to_name(ret));
                    httpd_stop(h);
                }
            } else {
                ESP_LOGE(TAG, "WebDAV start failed: %s", esp_err_to_name(ret));
            }
        }
    } else {
        if (s_server) {
            httpd_stop(s_server);
            s_server = NULL;
            ESP_LOGI(TAG, "WebDAV server stopped");
        }
    }

    if (s_ctrl_lock) {
        xSemaphoreGive(s_ctrl_lock);
    }
    return ret;
}
