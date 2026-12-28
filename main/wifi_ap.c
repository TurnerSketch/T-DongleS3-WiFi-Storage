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

static const char *TAG = "wifi_ap";

#define AP_SSID_MAX 33
#define AP_PASS_MAX 64

static esp_netif_t *s_ap_netif;
static char s_ssid[AP_SSID_MAX];
static char s_password[AP_PASS_MAX];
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

void wifi_ap_get_ssid(char *out, size_t n)
{
    if (!out || n == 0) {
        return;
    }
    lock();
    strlcpy(out, s_ssid, n);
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

bool wifi_ap_valid_ssid(const char *ssid)
{
    return app_config_valid_ssid(ssid);
}

bool wifi_ap_valid_password(const char *password)
{
    return app_config_valid_wifi_pass(password);
}

/* Push the cached SSID/password into the WiFi AP configuration. */
static esp_err_t apply_wifi_config(void)
{
    char ssid[AP_SSID_MAX];
    char pwd[AP_PASS_MAX];
    lock();
    strlcpy(ssid, s_ssid, sizeof(ssid));
    strlcpy(pwd, s_password, sizeof(pwd));
    unlock();

    size_t slen = strlen(ssid);
    if (slen == 0 || slen > CFG_SSID_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    /* ap.ssid is 32 bytes without a terminator; ssid_len carries the length. */
    memcpy(wc.ap.ssid, ssid, slen);
    wc.ap.ssid_len = (uint8_t)slen;
    strlcpy((char *)wc.ap.password, pwd, sizeof(wc.ap.password));
    wc.ap.channel = 1;
    wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
    wc.ap.max_connection = 4;
    wc.ap.pmf_cfg.required = false;

    return esp_wifi_set_config(WIFI_IF_AP, &wc);
}

esp_err_t wifi_ap_set_credentials(const char *ssid, const char *password)
{
    if (!wifi_ap_valid_ssid(ssid) || !wifi_ap_valid_password(password)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }

    lock();
    bool changed = strcmp(s_ssid, ssid) != 0 || strcmp(s_password, password) != 0;
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    strlcpy(s_password, password, sizeof(s_password));
    bool started = s_started;
    unlock();

    if (!changed || !started) {
        return ESP_OK;
    }
    esp_err_t ret = apply_wifi_config();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to apply new WiFi AP settings: %s", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "WiFi AP updated: SSID=%s", ssid);
    app_status_event(T("WiFi AP changed: %s", "WiFi AP изменён: %s"), ssid);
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
        char ssid[AP_SSID_MAX];
        wifi_ap_get_ssid(ssid, sizeof(ssid));
        if (s_ap_netif && esp_netif_get_ip_info(s_ap_netif, &ip_info) == ESP_OK) {
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ip_info.ip));
        }
        app_status_set_wifi(true, ip);
        app_status_event("AP: %.20s", ssid);
        ESP_LOGI(TAG, "WiFi AP started: SSID=%s IP=%s", ssid, ip);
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
    if (!s_ssid[0] || !s_password[0]) {
        app_config_t cfg;
        app_config_get(&cfg);
        lock();
        strlcpy(s_ssid, cfg.ssid, sizeof(s_ssid));
        strlcpy(s_password, cfg.wifi_pass, sizeof(s_password));
        unlock();
    }
    if (s_inited) {
        app_config_t cfg;
        app_config_get(&cfg);
        return wifi_ap_set_credentials(cfg.ssid, cfg.wifi_pass);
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
