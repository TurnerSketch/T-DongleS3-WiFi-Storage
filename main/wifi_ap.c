#include "wifi_ap.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "app_config.h"
#include "app_status.h"
#include "board.h"
#include "storage.h"

static const char *TAG = "wifi_ap";

#define AP_PASS_MAX 64

static esp_netif_t *s_ap_netif;
static char s_password[AP_PASS_MAX];
static bool s_custom_password;
static bool s_started;
static bool s_inited;
static uint32_t s_wifi_clients;
static SemaphoreHandle_t s_lock;

static void lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void copy_password(char *dst, const char *src)
{
    if (!dst) {
        return;
    }
    lock();
    strlcpy(dst, s_password, AP_PASS_MAX);
    unlock();
}

void wifi_ap_get_password(char *out, size_t n)
{
    if (!out || n == 0) {
        return;
    }
    lock();
    strlcpy(out, s_password, n);
    unlock();
}

bool wifi_ap_using_custom_password(void)
{
    bool v;
    lock();
    v = s_custom_password;
    unlock();
    return v;
}

bool wifi_ap_valid_password(const char *password)
{
    if (!password) {
        return false;
    }
    size_t len = strlen(password);
    if (len < 8 || len > 63) {
        return false;
    }
    if (password[0] == ' ' || password[0] == '\t' ||
        password[len - 1] == ' ' || password[len - 1] == '\t') {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)password; *p; p++) {
        if (*p < 0x20 || *p > 0x7E) {
            return false;
        }
    }
    return true;
}

/* Push the cached password into the WiFi AP configuration. */
static esp_err_t apply_wifi_config(void)
{
    char pwd[AP_PASS_MAX];
    copy_password(pwd, s_password);

    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    strlcpy((char *)wc.ap.ssid, AP_SSID, sizeof(wc.ap.ssid));
    wc.ap.ssid_len = (uint8_t)strlen(AP_SSID);
    strlcpy((char *)wc.ap.password, pwd, sizeof(wc.ap.password));
    wc.ap.channel = 1;
    wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
    wc.ap.max_connection = 4;
    wc.ap.pmf_cfg.required = false;

    return esp_wifi_set_config(WIFI_IF_AP, &wc);
}

/* Replace the cached password; hot-apply when the AP is already running. */
static esp_err_t set_password_internal(const char *pwd, bool custom)
{
    lock();
    strlcpy(s_password, pwd, sizeof(s_password));
    s_custom_password = custom;
    bool started = s_started;
    unlock();

    if (started) {
        esp_err_t ret = apply_wifi_config();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to apply new WiFi password: %s", esp_err_to_name(ret));
            return ret;
        }
        ESP_LOGI(TAG, "WiFi AP password updated (%s)", custom ? "passwd.txt" : "default");
        app_status_event(T("WiFi password changed", "Пароль WiFi изменён"));
    }
    return ESP_OK;
}

/* Read the first line of /sdcard/passwd.txt. Returns true when a valid password was found. */
static bool read_password_file(char *out, size_t n)
{
    if (!storage_fs_lock(500)) {
        return false;
    }
    if (storage_is_usb_mode() || !storage_app_ready()) {
        storage_fs_unlock();
        return false;
    }
    FILE *f = fopen(STORAGE_MOUNT "/passwd.txt", "rb");
    if (!f) {
        storage_fs_unlock();
        return false;
    }
    char raw[160];
    size_t got = fread(raw, 1, sizeof(raw) - 1, f);
    fclose(f);
    storage_fs_unlock();
    raw[got] = '\0';

    /* Only the first line is used. Strip UTF-8 BOM if present. */
    char *line = raw;
    if ((unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB &&
        (unsigned char)line[2] == 0xBF) {
        line += 3;
    }
    char *nl = strpbrk(line, "\r\n");
    if (nl) {
        *nl = '\0';
    }
    /* Trim surrounding spaces/tabs. */
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t')) {
        line[--len] = '\0';
    }
    if (len < 8 || len >= n || !wifi_ap_valid_password(line)) {
        return false;
    }
    memcpy(out, line, len + 1);
    return true;
}

esp_err_t wifi_ap_reload_password_from_sd(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (storage_is_usb_mode() || !storage_app_ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    char pwd[AP_PASS_MAX];
    bool custom = read_password_file(pwd, sizeof(pwd));
    if (!custom) {
        /* Missing or invalid passwd.txt -> default AP_PASSWORD. Check whether the file exists
         * to log an explicit warning for invalid content. */
        if (storage_fs_lock(300)) {
            if (!storage_is_usb_mode() && storage_app_ready()) {
                FILE *f = fopen(STORAGE_MOUNT "/passwd.txt", "rb");
                if (f) {
                    fclose(f);
                    ESP_LOGW(TAG, "passwd.txt is invalid (need 8..63 printable ASCII); using default password");
                }
            }
            storage_fs_unlock();
        }
        strlcpy(pwd, AP_PASSWORD, sizeof(pwd));
    }

    char old[AP_PASS_MAX];
    copy_password(old, s_password);
    bool old_custom = wifi_ap_using_custom_password();
    if (strcmp(old, pwd) == 0 && old_custom == custom) {
        return ESP_OK;
    }
    ESP_LOGI(TAG, "WiFi password source: %s", custom ? "passwd.txt" : "default");
    return set_password_internal(pwd, custom);
}

esp_err_t wifi_ap_save_password_to_sd(const char *password)
{
    if (!wifi_ap_valid_password(password)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!storage_fs_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }
    if (storage_is_usb_mode() || !storage_app_ready()) {
        storage_fs_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    FILE *f = fopen(STORAGE_MOUNT "/passwd.txt", "wb");
    if (!f) {
        storage_fs_unlock();
        return ESP_FAIL;
    }
    size_t len = strlen(password);
    bool ok = fwrite(password, 1, len, f) == len && fwrite("\n", 1, 1, f) == 1;
    if (fclose(f) != 0) {
        ok = false;
    }
    if (ok) {
        storage_refresh_space();
    }
    storage_fs_unlock();
    if (!ok) {
        ESP_LOGE(TAG, "Failed to write %s/passwd.txt", STORAGE_MOUNT);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Saved new WiFi password to passwd.txt");
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* WiFi AP                                                                    */
/* ------------------------------------------------------------------------- */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base != WIFI_EVENT) {
        return;
    }

    switch (id) {
    case WIFI_EVENT_AP_START: {
        esp_netif_ip_info_t ip_info;
        char ip[16] = "192.168.4.1";
        if (s_ap_netif && esp_netif_get_ip_info(s_ap_netif, &ip_info) == ESP_OK) {
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ip_info.ip));
        }
        app_status_set_wifi(true, ip);
        app_status_event("AP: %.20s", AP_SSID);
        ESP_LOGI(TAG, "WiFi AP started: SSID=%s IP=%s", AP_SSID, ip);
        break;
    }
    case WIFI_EVENT_AP_STACONNECTED: {
        uint32_t n = s_wifi_clients + 1;
        s_wifi_clients = n;
        app_status_set_clients(n);
        app_status_event(T("Client joined (%u)", "Клиент подключён (%u)"), (unsigned)n);
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED: {
        uint32_t n = s_wifi_clients > 0 ? s_wifi_clients - 1 : 0;
        s_wifi_clients = n;
        app_status_set_clients(n);
        app_status_event(T("Client left (%u)", "Клиент отключён (%u)"), (unsigned)n);
        break;
    }
    default:
        break;
    }
}

esp_err_t wifi_ap_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (!s_password[0]) {
        strlcpy(s_password, AP_PASSWORD, sizeof(s_password));
    }
    if (s_inited) {
        return ESP_OK;
    }

    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_init());

    esp_err_t ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop create failed: %s", esp_err_to_name(ret));
        return ret;
    }

    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (!s_ap_netif) {
        ESP_LOGE(TAG, "esp_netif_create_default_wifi_ap failed");
        return ESP_FAIL;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ret = esp_wifi_init(&cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    esp_event_handler_instance_t inst;
    ret = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              wifi_event_handler, NULL, &inst);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "wifi event register failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = esp_wifi_set_mode(WIFI_MODE_AP);
    if (ret == ESP_OK) {
        ret = apply_wifi_config();
    }
    if (ret == ESP_OK) {
        ret = esp_wifi_set_ps(WIFI_PS_NONE);
    }
    if (ret == ESP_OK) {
        ret = esp_wifi_start();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "WiFi AP start failed: %s", esp_err_to_name(ret));
        return ret;
    }
    s_inited = true;
    s_started = true;
    return ESP_OK;
}
