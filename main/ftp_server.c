/*
 * Minimal anonymous FTP server for the T-Dongle S3 microSD storage.
 *
 * One control connection is served at a time (single-client FTP), passive mode
 * only (PASV/EPSV).  Supported commands: USER, PASS, ACCT, SYST, FEAT, OPTS,
 * PWD/XPWD, CWD/XCWD, CDUP/XCUP, TYPE, MODE, STRU, NOOP, CLNT, ALLO, ABOR, REST,
 * SIZE, MDTM, MLST, MLSD, LIST, NLST, RETR, STOR, APPE, DELE, MKD/XMKD,
 * RMD/XRMD, RNFR/RNTO, QUIT.
 *
 * All filesystem access is serialised with the shared storage_fs_lock() used by
 * the web UI/WebDAV.  The server refuses to work while the card is in USB mode.
 */
#include "ftp_server.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/err.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_config.h"
#include "app_status.h"
#include "board.h"
#include "storage.h"
#include "wifi_ap.h"

static const char *TAG = "ftp";

#define FTP_REL_MAX   224
#define FTP_FULL_MAX  256
#define FTP_LINE_MAX  512
#define FTP_IO_BUF    4096
#define FTP_RX_SIZE   512

static volatile bool s_enabled;
static TaskHandle_t s_task;

/* ------------------------------------------------------------------------- */
/* Small helpers                                                              */
/* ------------------------------------------------------------------------- */

static const char *ftp_base_name(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') {
            b = p + 1;
        }
    }
    return b;
}

static bool ftp_sanitize_rel(const char *in, char *out, size_t out_size)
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

static bool ftp_make_full(const char *rel, char *out, size_t n)
{
    int w = snprintf(out, n, "%s%s", STORAGE_MOUNT, rel);
    return w > 0 && (size_t)w < n;
}

static bool ftp_resolve(const char *cwd, const char *arg, char *out, size_t n)
{
    char combined[FTP_REL_MAX * 2];
    int w;
    if (!arg || !arg[0]) {
        w = snprintf(combined, sizeof(combined), "%s", cwd);
    } else if (arg[0] == '/') {
        w = snprintf(combined, sizeof(combined), "%s", arg);
    } else if (strcmp(cwd, "/") == 0) {
        w = snprintf(combined, sizeof(combined), "/%s", arg);
    } else {
        w = snprintf(combined, sizeof(combined), "%s/%s", cwd, arg);
    }
    if (w <= 0 || (size_t)w >= sizeof(combined)) {
        return false;
    }
    return ftp_sanitize_rel(combined, out, n);
}

static void ftp_cwd_up(char *cwd)
{
    char *slash = strrchr(cwd, '/');
    if (!slash || slash == cwd) {
        strcpy(cwd, "/");
        return;
    }
    *slash = '\0';
}

/* ------------------------------------------------------------------------- */
/* Socket I/O                                                                 */
/* ------------------------------------------------------------------------- */

static bool ftp_send_raw(int fd, const char *data, size_t len)
{
    size_t off = 0;
    int stalls = 0;
    while (off < len && s_enabled) {
        ssize_t n = send(fd, data + off, len - off, 0);
        if (n > 0) {
            off += (size_t)n;
            stalls = 0;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            if (++stalls > 600) {
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        } else {
            return false;
        }
    }
    return off == len;
}

typedef struct {
    int ctrl;
    char cwd[FTP_REL_MAX];
    char rnfr[FTP_REL_MAX];
    bool has_rnfr;
    int pasv_fd;
    uint64_t rest;
    char rx[FTP_RX_SIZE];
    size_t rx_len;
} ftp_session_t;

static bool ftp_reply(ftp_session_t *s, const char *fmt, ...)
{
    char buf[FTP_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return false;
    }
    if ((size_t)n >= sizeof(buf)) {
        n = (int)sizeof(buf) - 1;
    }
    if (n < 2 || buf[n - 2] != '\r' || buf[n - 1] != '\n') {
        /* Caller often passes a plain text; add CRLF if missing. */
        size_t l = strlen(buf);
        if (l + 2 >= sizeof(buf)) {
            l = sizeof(buf) - 3;
        }
        buf[l] = '\r';
        buf[l + 1] = '\n';
        buf[l + 2] = '\0';
        n = (int)(l + 2);
    }
    return ftp_send_raw(s->ctrl, buf, (size_t)n);
}

/* Read one CRLF-terminated command line; returns false when session should end. */
static bool ftp_read_line(ftp_session_t *s, char *line, size_t n)
{
    for (;;) {
        for (size_t i = 0; i < s->rx_len; i++) {
            if (s->rx[i] == '\n') {
                size_t len = i;
                if (len > 0 && s->rx[len - 1] == '\r') {
                    len--;
                }
                if (len >= n) {
                    len = n - 1;
                }
                memcpy(line, s->rx, len);
                line[len] = '\0';
                size_t remain = s->rx_len - (i + 1);
                if (remain > 0) {
                    memmove(s->rx, s->rx + i + 1, remain);
                }
                s->rx_len = remain;
                return true;
            }
        }
        if (!s_enabled) {
            return false;
        }
        if (s->rx_len >= sizeof(s->rx) - 1) {
            /* Overlong line: discard buffer. */
            s->rx_len = 0;
        }
        ssize_t r = recv(s->ctrl, s->rx + s->rx_len, sizeof(s->rx) - 1 - s->rx_len, 0);
        if (r > 0) {
            s->rx_len += (size_t)r;
        } else if (r == 0) {
            return false;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Storage helpers                                                            */
/* ------------------------------------------------------------------------- */

static bool ftp_lock_ready(ftp_session_t *s)
{
    if (!storage_fs_lock(1500)) {
        ftp_reply(s, "450 Storage is busy, try again later");
        return false;
    }
    if (storage_is_usb_mode() || !storage_app_ready()) {
        storage_fs_unlock();
        ftp_reply(s, "450 Storage is not available (USB mode or no FAT32)");
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Passive data connection                                                    */
/* ------------------------------------------------------------------------- */

static void ftp_pasv_close(ftp_session_t *s)
{
    if (s->pasv_fd >= 0) {
        close(s->pasv_fd);
        s->pasv_fd = -1;
    }
}

/* Returns the listening port on success, 0 on failure. */
static int ftp_pasv_listen(ftp_session_t *s)
{
    ftp_pasv_close(s);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return 0;
    }
    socklen_t alen = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) != 0) {
        close(fd);
        return 0;
    }
    if (listen(fd, 1) != 0) {
        close(fd);
        return 0;
    }
    s->pasv_fd = fd;
    return (int)ntohs(addr.sin_port);
}

static int ftp_data_accept(ftp_session_t *s)
{
    if (s->pasv_fd < 0) {
        return -1;
    }
    int data_fd = -1;
    for (int waited = 0; waited < 30000 && s_enabled; waited += 200) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s->pasv_fd, &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
        int r = select(s->pasv_fd + 1, &rfds, NULL, NULL, &tv);
        if (r > 0 && FD_ISSET(s->pasv_fd, &rfds)) {
            data_fd = accept(s->pasv_fd, NULL, NULL);
            break;
        }
        if (r < 0 && errno != EINTR) {
            break;
        }
    }
    ftp_pasv_close(s);
    if (data_fd >= 0) {
        struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };
        setsockopt(data_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(data_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    return data_fd;
}

static bool ftp_begin_data(ftp_session_t *s, int *data_fd, const char *msg)
{
    if (!ftp_reply(s, "150 %s", msg)) {
        return false;
    }
    *data_fd = ftp_data_accept(s);
    if (*data_fd < 0) {
        ftp_reply(s, "425 Use PASV or EPSV first");
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Listing formats                                                            */
/* ------------------------------------------------------------------------- */

static void ftp_fmt_list_time(time_t t, char *out, size_t n)
{
    struct tm tm;
    time_t now = time(NULL);
    gmtime_r(&t, &tm);
    if (now - t > 180L * 24L * 3600L || t > now + 3600L) {
        strftime(out, n, "%b %d  %Y", &tm);
    } else {
        strftime(out, n, "%b %d %H:%M", &tm);
    }
}

static void ftp_fmt_iso(time_t t, char *out, size_t n)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, n, "%Y%m%d%H%M%S", &tm);
}

static bool ftp_send_list_line(ftp_session_t *s, int data_fd, const char *name, const struct stat *stt,
                               char list_kind)
{
    char line[768];
    char tbuf[32];
    int n;
    if (list_kind == 'n') { /* NLST */
        n = snprintf(line, sizeof(line), "%s\r\n", name);
    } else if (list_kind == 'm') { /* MLSD */
        char mod[24];
        ftp_fmt_iso(stt->st_mtime, mod, sizeof(mod));
        n = snprintf(line, sizeof(line), "type=%s;size=%llu;modify=%s; %s\r\n",
                     S_ISDIR(stt->st_mode) ? "dir" : "file",
                     (unsigned long long)(S_ISDIR(stt->st_mode) ? 0 : stt->st_size),
                     mod, name);
    } else { /* LIST */
        ftp_fmt_list_time(stt->st_mtime, tbuf, sizeof(tbuf));
        n = snprintf(line, sizeof(line), "%c%s 1 ftp ftp %10llu %s %s\r\n",
                     S_ISDIR(stt->st_mode) ? 'd' : '-',
                     S_ISDIR(stt->st_mode) ? "rwxr-xr-x" : "rw-r--r--",
                     (unsigned long long)(S_ISDIR(stt->st_mode) ? 0 : stt->st_size),
                     tbuf, name);
    }
    if (n <= 0 || (size_t)n >= sizeof(line)) {
        return false;
    }
    return ftp_send_raw(data_fd, line, (size_t)n);
}

/* LIST / NLST / MLSD */
static void ftp_cmd_list(ftp_session_t *s, const char *arg, char kind)
{
    /* Skip option flags such as "-la". */
    while (arg && *arg == '-') {
        const char *sp = strchr(arg, ' ');
        arg = sp ? sp + 1 : "";
        while (*arg == ' ') {
            arg++;
        }
    }

    if (!ftp_lock_ready(s)) {
        return;
    }
    char rel[FTP_REL_MAX];
    if (!ftp_resolve(s->cwd, arg, rel, sizeof(rel))) {
        storage_fs_unlock();
        ftp_reply(s, "550 Invalid path");
        return;
    }
    char full[FTP_FULL_MAX];
    struct stat stt;
    if (!ftp_make_full(rel, full, sizeof(full)) || stat(full, &stt) != 0) {
        storage_fs_unlock();
        ftp_reply(s, "550 No such file or directory");
        return;
    }

    int data_fd = -1;
    bool ok = ftp_begin_data(s, &data_fd, kind == 'm' ? "Opening ASCII mode data connection for MLSD" :
                                           "Opening ASCII mode data connection for file list");
    if (!ok) {
        storage_fs_unlock();
        return;
    }

    if (S_ISDIR(stt.st_mode)) {
        DIR *d = opendir(full);
        if (!d) {
            close(data_fd);
            storage_fs_unlock();
            ftp_reply(s, "550 Cannot open directory");
            return;
        }
        struct dirent *de;
        bool send_ok = true;
        while (send_ok && s_enabled && (de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            char child_rel[FTP_REL_MAX];
            char child_full[FTP_FULL_MAX];
            struct stat cst;
            int w = strcmp(rel, "/") == 0 ? snprintf(child_rel, sizeof(child_rel), "/%s", de->d_name)
                                          : snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, de->d_name);
            if (w <= 0 || (size_t)w >= sizeof(child_rel)) {
                continue;
            }
            if (!ftp_make_full(child_rel, child_full, sizeof(child_full)) ||
                stat(child_full, &cst) != 0) {
                continue;
            }
            if (!ftp_send_list_line(s, data_fd, de->d_name, &cst, kind)) {
                send_ok = false;
            }
        }
        closedir(d);
    } else {
        ftp_send_list_line(s, data_fd, ftp_base_name(rel), &stt, kind);
    }

    close(data_fd);
    storage_fs_unlock();
    if (s_enabled) {
        ftp_reply(s, "226 Transfer complete");
    }
}

/* ------------------------------------------------------------------------- */
/* RETR / STOR / APPE                                                         */
/* ------------------------------------------------------------------------- */

static void ftp_cmd_retr(ftp_session_t *s, const char *arg)
{
    if (!ftp_lock_ready(s)) {
        return;
    }
    char rel[FTP_REL_MAX];
    char full[FTP_FULL_MAX];
    struct stat stt;
    if (!ftp_resolve(s->cwd, arg, rel, sizeof(rel)) ||
        !ftp_make_full(rel, full, sizeof(full)) || stat(full, &stt) != 0 ||
        S_ISDIR(stt.st_mode)) {
        storage_fs_unlock();
        ftp_reply(s, "550 No such file");
        return;
    }
    FILE *f = fopen(full, "rb");
    if (!f) {
        storage_fs_unlock();
        ftp_reply(s, "550 Cannot open file");
        return;
    }
    if (s->rest > 0) {
        if (fseek(f, (long)s->rest, SEEK_SET) != 0) {
            fclose(f);
            storage_fs_unlock();
            s->rest = 0;
            ftp_reply(s, "550 Invalid restart offset");
            return;
        }
    }
    s->rest = 0;

    int data_fd = -1;
    if (!ftp_begin_data(s, &data_fd, "Opening BINARY mode data connection for file transfer")) {
        fclose(f);
        storage_fs_unlock();
        return;
    }

    uint8_t *buf = (uint8_t *)malloc(FTP_IO_BUF);
    bool ok = buf != NULL;
    size_t total = 0;
    while (ok && s_enabled) {
        size_t n = fread(buf, 1, FTP_IO_BUF, f);
        if (n == 0) {
            break;
        }
        if (!ftp_send_raw(data_fd, (const char *)buf, n)) {
            ok = false;
            break;
        }
        total += n;
    }
    free(buf);
    fclose(f);
    close(data_fd);
    if (ok) {
        app_status_stat(STAT_DOWN, (uint32_t)total);
        app_status_event(T("FTP down: %s", "FTP скач: %s"), ftp_base_name(rel));
        ESP_LOGI(TAG, "RETR %s (%u bytes)", rel, (unsigned)total);
    }
    storage_fs_unlock();
    ftp_reply(s, ok ? "226 Transfer complete" : "426 Connection closed; transfer aborted");
}

static void ftp_cmd_stor(ftp_session_t *s, const char *arg, bool append)
{
    if (!ftp_lock_ready(s)) {
        return;
    }
    char rel[FTP_REL_MAX];
    char full[FTP_FULL_MAX];
    if (!ftp_resolve(s->cwd, arg, rel, sizeof(rel)) || strcmp(rel, "/") == 0) {
        storage_fs_unlock();
        ftp_reply(s, "550 Invalid file name");
        return;
    }
    char parent[FTP_REL_MAX];
    {
        const char *slash = strrchr(rel, '/');
        if (!slash || slash == rel) {
            strcpy(parent, "/");
        } else {
            size_t l = (size_t)(slash - rel);
            if (l >= sizeof(parent)) {
                l = sizeof(parent) - 1;
            }
            memcpy(parent, rel, l);
            parent[l] = '\0';
        }
    }
    char parent_full[FTP_FULL_MAX];
    struct stat pst;
    if (!ftp_make_full(parent, parent_full, sizeof(parent_full)) || stat(parent_full, &pst) != 0 ||
        !S_ISDIR(pst.st_mode)) {
        storage_fs_unlock();
        ftp_reply(s, "550 Target folder does not exist");
        return;
    }
    struct stat est;
    if (ftp_make_full(rel, full, sizeof(full)) && stat(full, &est) == 0 && S_ISDIR(est.st_mode)) {
        storage_fs_unlock();
        ftp_reply(s, "550 Target is a directory");
        return;
    }

    const char *mode = "wb";
    if (append) {
        mode = "ab";
    } else if (s->rest > 0) {
        mode = "r+b";
    }
    FILE *f = fopen(full, mode);
    if (!f && s->rest > 0) {
        f = fopen(full, "wb");
    }
    if (!f) {
        storage_fs_unlock();
        s->rest = 0;
        ftp_reply(s, "550 Cannot create file");
        return;
    }
    if (!append && s->rest > 0) {
        fseek(f, (long)s->rest, SEEK_SET);
    }
    s->rest = 0;

    int data_fd = -1;
    if (!ftp_begin_data(s, &data_fd, "Ok to send data")) {
        fclose(f);
        storage_fs_unlock();
        return;
    }

    uint8_t *buf = (uint8_t *)malloc(FTP_IO_BUF);
    bool ok = buf != NULL;
    size_t total = 0;
    int stalls = 0;
    while (ok && s_enabled) {
        ssize_t n = recv(data_fd, buf, FTP_IO_BUF, 0);
        if (n > 0) {
            stalls = 0;
            if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) {
                ok = false;
                break;
            }
            total += (size_t)n;
        } else if (n == 0) {
            break; /* client finished sending */
        } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            if (++stalls > 8) {
                ok = false;
                break;
            }
            continue;
        } else {
            ok = false;
            break;
        }
    }
    free(buf);
    if (fclose(f) != 0) {
        ok = false;
    }
    close(data_fd);
    if (ok) {
        app_status_stat(STAT_UP, (uint32_t)total);
        app_status_event(T("FTP up: %s", "FTP загр: %s"), ftp_base_name(rel));
        ESP_LOGI(TAG, "STOR %s (%u bytes)", rel, (unsigned)total);
        storage_refresh_space();
    } else {
        remove(full);
    }
    storage_fs_unlock();
    if (ok && strcmp(ftp_base_name(rel), "passwd.txt") == 0) {
        wifi_ap_reload_password_from_sd();
    }
    ftp_reply(s, ok ? "226 Transfer complete" : "426 Connection closed; transfer aborted");
}

/* ------------------------------------------------------------------------- */
/* Simple metadata commands                                                   */
/* ------------------------------------------------------------------------- */

static void ftp_cmd_size(ftp_session_t *s, const char *arg)
{
    if (!ftp_lock_ready(s)) {
        return;
    }
    char rel[FTP_REL_MAX];
    char full[FTP_FULL_MAX];
    struct stat stt;
    bool ok = ftp_resolve(s->cwd, arg, rel, sizeof(rel)) &&
              ftp_make_full(rel, full, sizeof(full)) && stat(full, &stt) == 0 &&
              !S_ISDIR(stt.st_mode);
    storage_fs_unlock();
    if (!ok) {
        ftp_reply(s, "550 Could not get file size");
    } else {
        ftp_reply(s, "213 %llu", (unsigned long long)stt.st_size);
    }
}

static void ftp_cmd_mdtm(ftp_session_t *s, const char *arg)
{
    if (!ftp_lock_ready(s)) {
        return;
    }
    char rel[FTP_REL_MAX];
    char full[FTP_FULL_MAX];
    struct stat stt;
    bool ok = ftp_resolve(s->cwd, arg, rel, sizeof(rel)) &&
              ftp_make_full(rel, full, sizeof(full)) && stat(full, &stt) == 0;
    storage_fs_unlock();
    if (!ok) {
        ftp_reply(s, "550 Could not get file time");
        return;
    }
    char mod[24];
    ftp_fmt_iso(stt.st_mtime, mod, sizeof(mod));
    ftp_reply(s, "213 %s", mod);
}

static void ftp_cmd_mlst(ftp_session_t *s, const char *arg)
{
    if (!ftp_lock_ready(s)) {
        return;
    }
    char rel[FTP_REL_MAX];
    char full[FTP_FULL_MAX];
    struct stat stt;
    bool ok = ftp_resolve(s->cwd, arg, rel, sizeof(rel)) &&
              ftp_make_full(rel, full, sizeof(full)) && stat(full, &stt) == 0;
    storage_fs_unlock();
    if (!ok) {
        ftp_reply(s, "550 No such file or directory");
        return;
    }
    char mod[24];
    ftp_fmt_iso(stt.st_mtime, mod, sizeof(mod));
    ftp_reply(s, "250-Listing %s\r\n type=%s;size=%llu;modify=%s; %s\r\n250 End",
              rel, S_ISDIR(stt.st_mode) ? "dir" : "file",
              (unsigned long long)(S_ISDIR(stt.st_mode) ? 0 : stt.st_size),
              mod, rel);
}

static bool ftp_cmd_cwd(ftp_session_t *s, const char *arg)
{
    char rel[FTP_REL_MAX];
    if (strcmp(arg, "..") == 0) {
        ftp_cwd_up(s->cwd);
        return true;
    }
    if (!ftp_resolve(s->cwd, arg, rel, sizeof(rel))) {
        ftp_reply(s, "550 Invalid path");
        return false;
    }
    if (!ftp_lock_ready(s)) {
        return false;
    }
    char full[FTP_FULL_MAX];
    struct stat stt;
    bool ok = ftp_make_full(rel, full, sizeof(full)) && stat(full, &stt) == 0 &&
              S_ISDIR(stt.st_mode);
    storage_fs_unlock();
    if (!ok) {
        ftp_reply(s, "550 No such directory");
        return false;
    }
    strlcpy(s->cwd, rel, sizeof(s->cwd));
    return true;
}

static void ftp_cmd_dele(ftp_session_t *s, const char *arg)
{
    if (!ftp_lock_ready(s)) {
        return;
    }
    char rel[FTP_REL_MAX];
    char full[FTP_FULL_MAX];
    struct stat stt;
    bool ok = ftp_resolve(s->cwd, arg, rel, sizeof(rel)) &&
              ftp_make_full(rel, full, sizeof(full)) && stat(full, &stt) == 0 &&
              !S_ISDIR(stt.st_mode) && remove(full) == 0;
    if (ok) {
        app_status_stat(STAT_DEL, 0);
        app_status_event(T("FTP del: %s", "FTP удал: %s"), ftp_base_name(rel));
        storage_refresh_space();
    }
    storage_fs_unlock();
    if (ok && strcmp(ftp_base_name(rel), "passwd.txt") == 0) {
        wifi_ap_reload_password_from_sd();
    }
    ftp_reply(s, ok ? "250 File deleted" : "550 Cannot delete file");
}

static void ftp_cmd_mkd(ftp_session_t *s, const char *arg)
{
    if (!ftp_lock_ready(s)) {
        return;
    }
    char rel[FTP_REL_MAX];
    char full[FTP_FULL_MAX];
    bool ok = ftp_resolve(s->cwd, arg, rel, sizeof(rel)) && strcmp(rel, "/") != 0 &&
              ftp_make_full(rel, full, sizeof(full)) && mkdir(full, 0777) == 0;
    if (ok) {
        app_status_stat(STAT_MKDIR, 0);
        app_status_event(T("FTP mkdir: %s", "FTP папка: %s"), ftp_base_name(rel));
    }
    storage_fs_unlock();
    if (ok) {
        ftp_reply(s, "257 \"%s\" created", rel);
    } else {
        ftp_reply(s, "550 Cannot create directory");
    }
}

static void ftp_cmd_rmd(ftp_session_t *s, const char *arg)
{
    if (!ftp_lock_ready(s)) {
        return;
    }
    char rel[FTP_REL_MAX];
    char full[FTP_FULL_MAX];
    bool ok = ftp_resolve(s->cwd, arg, rel, sizeof(rel)) && strcmp(rel, "/") != 0 &&
              ftp_make_full(rel, full, sizeof(full)) && rmdir(full) == 0;
    if (ok) {
        app_status_stat(STAT_DEL, 0);
        app_status_event(T("FTP rmdir: %s", "FTP удал: %s"), ftp_base_name(rel));
        storage_refresh_space();
    }
    storage_fs_unlock();
    ftp_reply(s, ok ? "250 Directory removed" : "550 Cannot remove directory");
}

static void ftp_cmd_rnfr(ftp_session_t *s, const char *arg)
{
    if (!ftp_lock_ready(s)) {
        return;
    }
    char rel[FTP_REL_MAX];
    char full[FTP_FULL_MAX];
    struct stat stt;
    bool ok = ftp_resolve(s->cwd, arg, rel, sizeof(rel)) && strcmp(rel, "/") != 0 &&
              ftp_make_full(rel, full, sizeof(full)) && stat(full, &stt) == 0;
    storage_fs_unlock();
    if (ok) {
        strlcpy(s->rnfr, rel, sizeof(s->rnfr));
        s->has_rnfr = true;
        ftp_reply(s, "350 Ready for RNTO");
    } else {
        ftp_reply(s, "550 No such file or directory");
    }
}

static void ftp_cmd_rnto(ftp_session_t *s, const char *arg)
{
    if (!s->has_rnfr) {
        ftp_reply(s, "503 RNFR required first");
        return;
    }
    s->has_rnfr = false;
    if (!ftp_lock_ready(s)) {
        return;
    }
    char dst[FTP_REL_MAX];
    char src_full[FTP_FULL_MAX];
    char dst_full[FTP_FULL_MAX];
    bool ok = ftp_resolve(s->cwd, arg, dst, sizeof(dst)) && strcmp(dst, "/") != 0 &&
              ftp_make_full(s->rnfr, src_full, sizeof(src_full)) &&
              ftp_make_full(dst, dst_full, sizeof(dst_full)) &&
              rename(src_full, dst_full) == 0;
    if (ok) {
        app_status_stat(STAT_RENAME, 0);
        app_status_event(T("FTP rename: %s", "FTP переим: %s"), ftp_base_name(dst));
    }
    storage_fs_unlock();
    if (ok && (strcmp(ftp_base_name(s->rnfr), "passwd.txt") == 0 || strcmp(ftp_base_name(dst), "passwd.txt") == 0)) {
        wifi_ap_reload_password_from_sd();
    }
    ftp_reply(s, ok ? "250 Rename successful" : "550 Rename failed");
}

/* ------------------------------------------------------------------------- */
/* Command dispatcher                                                         */
/* ------------------------------------------------------------------------- */

static void ftp_handle_command(ftp_session_t *s, char *line, bool *quit)
{
    /* Split "CMD arg..." */
    char *cmd = line;
    while (*cmd == ' ') {
        cmd++;
    }
    char *arg = cmd;
    while (*arg && *arg != ' ') {
        arg++;
    }
    if (*arg) {
        *arg++ = '\0';
    }
    while (*arg == ' ') {
        arg++;
    }
    /* Uppercase the command token in place. */
    for (char *p = cmd; *p; p++) {
        *p = (char)toupper((unsigned char)*p);
    }
    ESP_LOGD(TAG, "CMD %s", cmd);

    if (strcmp(cmd, "USER") == 0) {
        ftp_reply(s, "331 Please specify the password");
    } else if (strcmp(cmd, "PASS") == 0) {
        ftp_reply(s, "230 Login successful");
    } else if (strcmp(cmd, "ACCT") == 0) {
        ftp_reply(s, "230 Account not required");
    } else if (strcmp(cmd, "SYST") == 0) {
        ftp_reply(s, "215 UNIX Type: L8");
    } else if (strcmp(cmd, "FEAT") == 0) {
        const char *feat =
            "211-Features:\r\n UTF8\r\n EPSV\r\n PASV\r\n SIZE\r\n MDTM\r\n"
            " MLST type*;size*;modify*;\r\n MLSD\r\n REST STREAM\r\n"
            "211 End\r\n";
        ftp_send_raw(s->ctrl, feat, strlen(feat));
    } else if (strcmp(cmd, "OPTS") == 0) {
        if (strncasecmp(arg, "UTF8", 4) == 0) {
            ftp_reply(s, "200 Always in UTF8 mode");
        } else {
            ftp_reply(s, "501 Option not understood");
        }
    } else if (strcmp(cmd, "PWD") == 0 || strcmp(cmd, "XPWD") == 0) {
        ftp_reply(s, "257 \"%s\" is the current directory", s->cwd);
    } else if (strcmp(cmd, "CWD") == 0 || strcmp(cmd, "XCWD") == 0) {
        if (ftp_cmd_cwd(s, arg)) {
            ftp_reply(s, "250 Directory successfully changed");
        }
    } else if (strcmp(cmd, "CDUP") == 0 || strcmp(cmd, "XCUP") == 0) {
        ftp_cwd_up(s->cwd);
        ftp_reply(s, "250 Directory successfully changed");
    } else if (strcmp(cmd, "TYPE") == 0) {
        ftp_reply(s, "200 Switching to %s mode", (arg[0] == 'A' || arg[0] == 'a') ? "ASCII" : "Binary");
    } else if (strcmp(cmd, "MODE") == 0) {
        ftp_reply(s, "200 Mode set to S");
    } else if (strcmp(cmd, "STRU") == 0) {
        ftp_reply(s, "200 Structure set to F");
    } else if (strcmp(cmd, "NOOP") == 0) {
        ftp_reply(s, "200 NOOP ok");
    } else if (strcmp(cmd, "CLNT") == 0) {
        ftp_reply(s, "200 Client noted");
    } else if (strcmp(cmd, "ALLO") == 0) {
        ftp_reply(s, "202 ALLO ok");
    } else if (strcmp(cmd, "ABOR") == 0) {
        ftp_pasv_close(s);
        ftp_reply(s, "226 ABOR ok");
    } else if (strcmp(cmd, "REST") == 0) {
        char *end = NULL;
        unsigned long long off = strtoull(arg, &end, 10);
        if (end == arg) {
            ftp_reply(s, "501 Invalid restart offset");
        } else {
            s->rest = off;
            ftp_reply(s, "350 Restart position accepted (%llu)", off);
        }
    } else if (strcmp(cmd, "SIZE") == 0) {
        ftp_cmd_size(s, arg);
    } else if (strcmp(cmd, "MDTM") == 0) {
        ftp_cmd_mdtm(s, arg);
    } else if (strcmp(cmd, "MLST") == 0) {
        ftp_cmd_mlst(s, arg);
    } else if (strcmp(cmd, "MLSD") == 0) {
        ftp_cmd_list(s, arg, 'm');
    } else if (strcmp(cmd, "LIST") == 0) {
        ftp_cmd_list(s, arg, 'l');
    } else if (strcmp(cmd, "NLST") == 0) {
        ftp_cmd_list(s, arg, 'n');
    } else if (strcmp(cmd, "RETR") == 0) {
        ftp_cmd_retr(s, arg);
    } else if (strcmp(cmd, "STOR") == 0) {
        ftp_cmd_stor(s, arg, false);
    } else if (strcmp(cmd, "APPE") == 0) {
        ftp_cmd_stor(s, arg, true);
    } else if (strcmp(cmd, "DELE") == 0) {
        ftp_cmd_dele(s, arg);
    } else if (strcmp(cmd, "MKD") == 0 || strcmp(cmd, "XMKD") == 0) {
        ftp_cmd_mkd(s, arg);
    } else if (strcmp(cmd, "RMD") == 0 || strcmp(cmd, "XRMD") == 0) {
        ftp_cmd_rmd(s, arg);
    } else if (strcmp(cmd, "RNFR") == 0) {
        ftp_cmd_rnfr(s, arg);
    } else if (strcmp(cmd, "RNTO") == 0) {
        ftp_cmd_rnto(s, arg);
    } else if (strcmp(cmd, "PASV") == 0) {
        int port = ftp_pasv_listen(s);
        if (port <= 0) {
            ftp_reply(s, "425 Cannot open passive connection");
            return;
        }
        struct sockaddr_in laddr;
        socklen_t llen = sizeof(laddr);
        uint32_t ip = 0;
        if (getsockname(s->ctrl, (struct sockaddr *)&laddr, &llen) == 0) {
            ip = (uint32_t)laddr.sin_addr.s_addr;
        }
        const uint8_t *b = (const uint8_t *)&ip;
        ftp_reply(s, "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u)",
                  (unsigned)b[0], (unsigned)b[1], (unsigned)b[2], (unsigned)b[3],
                  (unsigned)((port >> 8) & 0xFF), (unsigned)(port & 0xFF));
    } else if (strcmp(cmd, "EPSV") == 0) {
        if (strcasecmp(arg, "ALL") == 0) {
            ftp_reply(s, "200 EPSV ALL ok");
            return;
        }
        int port = ftp_pasv_listen(s);
        if (port <= 0) {
            ftp_reply(s, "425 Cannot open passive connection");
        } else {
            ftp_reply(s, "229 Entering Extended Passive Mode (|||%d|)", port);
        }
    } else if (strcmp(cmd, "PORT") == 0 || strcmp(cmd, "EPRT") == 0) {
        ftp_reply(s, "502 Active mode not supported; use PASV or EPSV");
    } else if (strcmp(cmd, "QUIT") == 0) {
        ftp_reply(s, "221 Goodbye");
        *quit = true;
    } else if (cmd[0] == '\0') {
        ftp_reply(s, "500 Empty command");
    } else {
        ftp_reply(s, "502 Command not implemented");
    }
}

static void ftp_session(int ctrl_fd)
{
    ftp_session_t *s = (ftp_session_t *)calloc(1, sizeof(*s));
    if (!s) {
        return;
    }
    s->ctrl = ctrl_fd;
    s->pasv_fd = -1;
    strcpy(s->cwd, "/");

    if (!storage_app_ready() || storage_is_usb_mode()) {
        ftp_reply(s, "421 Storage is not available, try again later");
        free(s);
        return;
    }

    ftp_reply(s, "220 T-Dongle S3 FTP server ready");
    bool quit = false;
    char line[FTP_LINE_MAX];
    while (!quit && s_enabled && ftp_read_line(s, line, sizeof(line))) {
        ftp_handle_command(s, line, &quit);
    }
    ftp_pasv_close(s);
    free(s);
}

/* ------------------------------------------------------------------------- */
/* Worker task + lifecycle                                                    */
/* ------------------------------------------------------------------------- */

static int ftp_create_listener(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        ESP_LOGE(TAG, "socket() failed");
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(FTP_PORT);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind(:21) failed: errno %d", errno);
        close(fd);
        return -1;
    }
    if (listen(fd, 1) != 0) {
        ESP_LOGE(TAG, "listen(:21) failed: errno %d", errno);
        close(fd);
        return -1;
    }
    return fd;
}

static void ftp_task(void *arg)
{
    (void)arg;
    int listen_fd = -1;

    for (;;) {
        if (!s_enabled) {
            if (listen_fd >= 0) {
                close(listen_fd);
                listen_fd = -1;
                ESP_LOGI(TAG, "FTP server stopped");
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        if (listen_fd < 0) {
            listen_fd = ftp_create_listener();
            if (listen_fd < 0) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            ESP_LOGI(TAG, "FTP server started on port %d", FTP_PORT);
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
        int r = select(listen_fd + 1, &rfds, NULL, NULL, &tv);
        if (r > 0 && FD_ISSET(listen_fd, &rfds)) {
            int ctrl = accept(listen_fd, NULL, NULL);
            if (ctrl >= 0) {
                struct timeval ctv = { .tv_sec = 1, .tv_usec = 0 };
                setsockopt(ctrl, SOL_SOCKET, SO_RCVTIMEO, &ctv, sizeof(ctv));
                setsockopt(ctrl, SOL_SOCKET, SO_SNDTIMEO, &ctv, sizeof(ctv));
                ESP_LOGI(TAG, "FTP client connected");
                ftp_session(ctrl);
                ESP_LOGI(TAG, "FTP client disconnected");
                close(ctrl);
            }
        }
    }
}

bool ftp_server_is_running(void)
{
    return s_enabled && s_task != NULL;
}

esp_err_t ftp_server_set_enabled(bool enable)
{
    s_enabled = enable;
    if (enable && !s_task) {
        BaseType_t ok = xTaskCreate(ftp_task, "ftp", 10240, NULL, 4, &s_task);
        if (ok != pdPASS) {
            s_task = NULL;
            s_enabled = false;
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}
