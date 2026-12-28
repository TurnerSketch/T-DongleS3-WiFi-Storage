#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "nvs_flash.h"

#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_console.h"
#include "tinyusb_default_config.h"

#include "app_config.h"
#include "app_status.h"
#include "board.h"
#include "bt_server.h"
#include "display.h"
#include "ftp_server.h"
#include "storage.h"
#include "web_server.h"
#include "webdav_server.h"
#include "wifi_ap.h"

static const char *TAG = "tdongle";

#define LONG_PRESS_MS   2500
#define BTN_POLL_MS     10
#define UI_PERIOD_MS    200
#define UI_SPACE_TICKS  50  /* refresh free space every 10 s (f_getfree scans the FAT) */

/* ------------------------------------------------------------------------- */
/* Mode bookkeeping                                                          */
/* ------------------------------------------------------------------------- */

static void sync_mode(void)
{
    if (storage_is_usb_mode()) {
        app_status_set_mode(APP_MODE_USB);
    } else if (!storage_card_ok()) {
        app_status_set_mode(APP_MODE_NOSD);
    } else if (!storage_app_ready()) {
        app_status_set_mode(APP_MODE_NOFS);
    } else {
        app_status_set_mode(APP_MODE_WIFI);
    }
}

/* ------------------------------------------------------------------------- */
/* USB device (TinyUSB composite: CDC console + MSC SD card)                 */
/* ------------------------------------------------------------------------- */

static void usb_event_cb(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    if (!event) {
        return;
    }
    switch (event->id) {
    case TINYUSB_EVENT_ATTACHED:
        ESP_LOGI(TAG, "USB attached to host");
        app_status_set_usb(true);
        app_status_event(T("USB attached", "USB подключён"));
        break;
    case TINYUSB_EVENT_DETACHED:
        ESP_LOGW(TAG, "USB detached from host");
        app_status_set_usb(false);
        app_status_event(T("USB detached", "USB отключён"));
        break;
    default:
        break;
    }
}

static esp_err_t usb_init(void)
{
    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(usb_event_cb, NULL);
    esp_err_t ret = tinyusb_driver_install(&tusb_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install failed: %s", esp_err_to_name(ret));
        return ret;
    }

    tinyusb_config_cdcacm_t acm_cfg = {
        .cdc_port = TINYUSB_CDC_ACM_0,
    };
    ret = tinyusb_cdcacm_init(&acm_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_cdcacm_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* Redirect ESP_LOG / printf to the CDC serial port (new COM port on the PC). */
    ret = tinyusb_console_init(TINYUSB_CDC_ACM_0);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "tinyusb_console_init failed: %s", esp_err_to_name(ret));
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* Button actions                                                            */
/* ------------------------------------------------------------------------- */

static void enter_usb_mode(void)
{
    if (!storage_card_ok()) {
        storage_rescan();
        sync_mode();
    }
    if (!storage_card_ok()) {
        app_status_event(T("No SD card", "Нет SD-карты"));
        ESP_LOGW(TAG, "Cannot enter USB mode: no card");
        return;
    }

    esp_err_t ret = storage_enter_usb();
    sync_mode();
    if (ret == ESP_OK) {
        app_status_event(T("USB drive mode", "Режим USB-диска"));
        ESP_LOGI(TAG, "Mode: USB drive");
    } else {
        app_status_event(T("USB mode failed", "Ошибка USB-режима"));
        ESP_LOGE(TAG, "Enter USB mode failed: %s", esp_err_to_name(ret));
    }
}

static void enter_wifi_mode(void)
{
    storage_enter_wifi();
    sync_mode();
    app_status_event(T("WiFi mode", "Режим WiFi"));
    ESP_LOGI(TAG, "Mode: WiFi file server");
}

static void do_rescan(void)
{
    app_status_event(T("SD rescan...", "Сканирование SD..."));
    esp_err_t ret = storage_rescan();
    sync_mode();
    if (ret == ESP_OK) {
        if (storage_app_ready()) {
            app_status_event(T("SD ready", "SD готова"));
        } else if (storage_card_ok()) {
            app_status_event(T("Card is not FAT32", "Карта не в FAT32"));
        } else {
            app_status_event(T("No SD card", "Нет SD-карты"));
        }
    } else {
        app_status_event(T("SD error: %s", "Ошибка SD: %s"), esp_err_to_name(ret));
    }
}

static void short_press_action(void)
{
    if (storage_is_usb_mode()) {
        enter_wifi_mode();
    } else if (storage_card_ok()) {
        enter_usb_mode();
    } else {
        app_status_event(T("Retry SD card", "Повтор SD-карты"));
        do_rescan();
    }
}

static void long_press_action(void)
{
    do_rescan();
}

static void button_task(void *arg)
{
    (void)arg;

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_BUTTON,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);

    int stable = gpio_get_level(PIN_BUTTON);
    int raw_count = 0;
    bool pressed = false;
    bool long_fired = false;
    TickType_t press_tick = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(BTN_POLL_MS));
        TickType_t now = xTaskGetTickCount();
        int raw = gpio_get_level(PIN_BUTTON);

        if (raw != stable) {
            raw_count++;
            if (raw_count >= 2) {
                raw_count = 0;
                stable = raw;
                if (stable == 0) {
                    /* Pressed (active low) */
                    pressed = true;
                    long_fired = false;
                    press_tick = now;
                } else if (pressed) {
                    /* Released */
                    pressed = false;
                    if (!long_fired) {
                        short_press_action();
                    }
                }
            }
        } else {
            raw_count = 0;
        }

        if (pressed && !long_fired && (now - press_tick) >= pdMS_TO_TICKS(LONG_PRESS_MS)) {
            long_fired = true;
            long_press_action();
        }
    }
}

/* ------------------------------------------------------------------------- */
/* UI refresh task                                                           */
/* ------------------------------------------------------------------------- */

static void ui_task(void *arg)
{
    (void)arg;
    app_status_t st;
    uint32_t tick = 0;

    for (;;) {
        if ((tick % UI_SPACE_TICKS) == 0) {
            storage_refresh_space();
        }
        sync_mode();
        app_status_get(&st);
        display_render(&st);
        tick++;
        vTaskDelay(pdMS_TO_TICKS(UI_PERIOD_MS));
    }
}

/* ------------------------------------------------------------------------- */
/* Main                                                                      */
/* ------------------------------------------------------------------------- */

static esp_err_t nvs_init(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erase (%s)", esp_err_to_name(ret));
        ESP_ERROR_CHECK_WITHOUT_ABORT(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

void app_main(void)
{
    app_status_init();

    nvs_init();
    app_config_init();
    app_config_t cfg;
    app_config_get(&cfg);

    esp_err_t ret = display_init();
    if (ret == ESP_OK) {
        display_splash(T("Starting...", "Запуск..."), "FW " FW_VERSION);
    } else {
        ESP_LOGE(TAG, "Display init failed: %s", esp_err_to_name(ret));
    }

    ret = storage_init();
    ESP_LOGI(TAG, "Storage init: %s (card=%d fs=%d)", esp_err_to_name(ret),
             storage_card_ok(), storage_app_ready());
    sync_mode();

    usb_init();

    /* Configured boot mode: expose the card to USB immediately when requested. */
    if (cfg.boot_mode == CFG_BOOT_USB && storage_card_ok()) {
        ESP_LOGI(TAG, "Boot mode: USB drive");
        storage_enter_usb();
        sync_mode();
        app_status_event(T("USB drive mode", "Режим USB-диска"));
    }

    ret = wifi_ap_init();
    if (ret != ESP_OK) {
        app_status_event(T("WiFi init failed", "Ошибка WiFi"));
    }

    ret = web_server_start();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Web server start failed: %s", esp_err_to_name(ret));
    }

    ret = webdav_server_set_enabled(cfg.webdav_enabled != 0);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "WebDAV start failed: %s", esp_err_to_name(ret));
    }

    ret = ftp_server_set_enabled(cfg.ftp_enabled != 0);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "FTP start failed: %s", esp_err_to_name(ret));
    }

    if (cfg.bt_enabled) {
        ret = bt_server_set_enabled(true);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "BLE start failed: %s", esp_err_to_name(ret));
        }
    }

    char ssid[33];
    wifi_ap_get_ssid(ssid, sizeof(ssid));
    ESP_LOGI(TAG, "T-Dongle S3 ready: SSID=%s URL=http://192.168.4.1 WebDAV=:%d FTP=:%d BLE=%d",
             ssid, WEBDAV_PORT, FTP_PORT, cfg.bt_enabled);
    ESP_LOGI(TAG, "Heap: free=%u min=%u largest=%u", (unsigned)esp_get_free_heap_size(),
             (unsigned)esp_get_minimum_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL));

    xTaskCreate(button_task, "button", 4096, NULL, 6, NULL);
    xTaskCreate(ui_task, "ui", 4096, NULL, 4, NULL);
}
