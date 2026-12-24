#include "storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "driver/sdmmc_default_configs.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "tinyusb_msc.h"

#include "app_status.h"
#include "board.h"

static const char *TAG = "storage";

#define SD_FAT_MAX_FILES 8

static SemaphoreHandle_t s_fs_lock;
static sdmmc_host_t s_host;
static sdmmc_card_t *s_card;
static bool s_host_inited;
static bool s_card_ok;
static bool s_fs_ok;
static bool s_usb_mode;
static bool s_format_required;
static char s_detail[APP_DETAIL_LEN] = "init";
static uint32_t s_total_kb;
static uint32_t s_free_kb;
static tinyusb_msc_storage_handle_t s_msc;
static bool s_msc_driver_installed;

static void set_detail(const char *d)
{
    snprintf(s_detail, sizeof(s_detail), "%s", d);
}

static void publish_status(void)
{
    app_status_set_sd(s_card_ok, s_fs_ok, s_detail);
    if (s_fs_ok) {
        app_status_set_space(s_total_kb, s_free_kb);
    }
}

static void storage_msc_cb(tinyusb_msc_storage_handle_t handle, tinyusb_msc_event_t *event, void *arg)
{
    (void)handle;
    (void)arg;
    if (!event) {
        return;
    }
    switch (event->id) {
    case TINYUSB_MSC_EVENT_MOUNT_START:
        ESP_LOGD(TAG, "MSC mount start (owner=%d)", (int)event->mount_point);
        break;
    case TINYUSB_MSC_EVENT_MOUNT_COMPLETE:
        ESP_LOGI(TAG, "MSC mount complete (owner=%d)", (int)event->mount_point);
        break;
    case TINYUSB_MSC_EVENT_MOUNT_FAILED:
        ESP_LOGW(TAG, "MSC mount failed");
        break;
    case TINYUSB_MSC_EVENT_FORMAT_REQUIRED:
        s_format_required = true;
        ESP_LOGW(TAG, "MSC: card has no FAT32 filesystem");
        break;
    case TINYUSB_MSC_EVENT_FORMAT_FAILED:
        ESP_LOGW(TAG, "MSC format failed");
        break;
    default:
        break;
    }
}

/* Check whether the application can see the FAT filesystem at /sdcard. */
static bool detect_fs(void)
{
    uint64_t total = 0;
    uint64_t free_b = 0;

    s_fs_ok = false;
    if (s_usb_mode || !s_msc || !s_card_ok) {
        return false;
    }
    if (esp_vfs_fat_info(STORAGE_MOUNT, &total, &free_b) == ESP_OK) {
        s_fs_ok = true;
        s_total_kb = (uint32_t)(total / 1024);
        s_free_kb = (uint32_t)(free_b / 1024);
        set_detail("ok");
    }
    return s_fs_ok;
}

/* Release SDMMC host/slot. Only valid while no MSC storage references the card. */
static void sd_hw_deinit(void)
{
    if (s_host_inited) {
        sdmmc_host_deinit_slot(s_host.slot);
        sdmmc_host_deinit();
        s_host_inited = false;
    }
    if (s_card) {
        free(s_card);
        s_card = NULL;
    }
    s_card_ok = false;
}

static esp_err_t sd_hw_init(void)
{
    if (s_card && s_card_ok) {
        return ESP_OK;
    }

    memset(&s_host, 0, sizeof(s_host));
    s_host = (sdmmc_host_t)SDMMC_HOST_DEFAULT();
    s_host.slot = SDMMC_HOST_SLOT_1;
    s_host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    s_host.flags = SDMMC_HOST_FLAG_4BIT;

    esp_err_t ret = sdmmc_host_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "sdmmc_host_init failed: %s", esp_err_to_name(ret));
        set_detail("host err");
        return ret;
    }
    s_host_inited = true;

    /* LilyGo T-Dongle S3 microSD slot: 4-bit SDMMC, no card-detect / write-protect pins. */
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.clk = PIN_SD_CLK;
    slot.cmd = PIN_SD_CMD;
    slot.d0 = PIN_SD_D0;
    slot.d1 = PIN_SD_D1;
    slot.d2 = PIN_SD_D2;
    slot.d3 = PIN_SD_D3;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.width = 4;
    slot.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    ret = sdmmc_host_init_slot(s_host.slot, &slot);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "sdmmc_host_init_slot failed: %s", esp_err_to_name(ret));
        sd_hw_deinit();
        set_detail("slot err");
        return ret;
    }

    s_card = (sdmmc_card_t *)calloc(1, sizeof(sdmmc_card_t));
    if (!s_card) {
        sd_hw_deinit();
        set_detail("no mem");
        return ESP_ERR_NO_MEM;
    }

    ret = sdmmc_card_init(&s_host, s_card);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "sdmmc_card_init failed: %s (no card?)", esp_err_to_name(ret));
        sd_hw_deinit();
        set_detail(ret == ESP_ERR_TIMEOUT ? "no card" : "card err");
        return ret;
    }

    s_card_ok = true;
    set_detail("ok");
    ESP_LOGI(TAG, "microSD ready: '%.8s' %.1f MB, 4-bit SDMMC @ %u kHz",
             s_card->cid.name,
             (double)s_card->csd.capacity * s_card->csd.sector_size / (1024.0 * 1024.0),
             (unsigned)s_card->host.max_freq_khz);
    return ESP_OK;
}

/* Create TinyUSB MSC storage for the card and mount it for the application. */
static esp_err_t msc_attach(void)
{
    if (s_msc) {
        return ESP_OK;
    }
    if (!s_card || !s_card_ok) {
        return ESP_ERR_INVALID_STATE;
    }

    tinyusb_msc_storage_config_t cfg = {0};
    cfg.medium.card = s_card;
    cfg.fat_fs.base_path = STORAGE_MOUNT;
    cfg.fat_fs.config.format_if_mount_failed = false;
    cfg.fat_fs.config.max_files = SD_FAT_MAX_FILES;
    cfg.fat_fs.config.allocation_unit_size = 16 * 1024;
    cfg.fat_fs.do_not_format = true;
    cfg.mount_point = TINYUSB_MSC_STORAGE_MOUNT_APP;

    s_format_required = false;
    tinyusb_msc_storage_handle_t h = NULL;
    esp_err_t ret = tinyusb_msc_new_storage_sdmmc(&cfg, &h);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_msc_new_storage_sdmmc failed: %s", esp_err_to_name(ret));
        s_fs_ok = false;
        set_detail("FS init err");
        return ret;
    }
    s_msc = h;

    if (s_format_required) {
        s_fs_ok = false;
        set_detail("not FAT32");
    } else if (!detect_fs()) {
        set_detail("not FAT32");
    }
    return ESP_OK;
}

esp_err_t storage_init(void)
{
    if (!s_fs_lock) {
        s_fs_lock = xSemaphoreCreateRecursiveMutex();
        if (!s_fs_lock) {
            return ESP_ERR_NO_MEM;
        }
    }

    s_usb_mode = false;
    s_card_ok = false;
    s_fs_ok = false;
    set_detail("init");

    /* Disable TinyUSB auto remount so that WiFi <-> USB switching is under our control. */
    tinyusb_msc_driver_config_t drv = {0};
    drv.user_flags.auto_mount_off = 1;
    drv.callback = storage_msc_cb;
    drv.callback_arg = NULL;
    esp_err_t ret = tinyusb_msc_install_driver(&drv);
    if (ret == ESP_OK) {
        s_msc_driver_installed = true;
    } else if (ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "tinyusb_msc_install_driver failed: %s", esp_err_to_name(ret));
        set_detail("MSC err");
        publish_status();
        return ret;
    }

    ret = sd_hw_init();
    if (ret == ESP_OK) {
        ret = msc_attach();
    }
    publish_status();
    return ret;
}

bool storage_is_usb_mode(void)
{
    return s_usb_mode;
}

bool storage_app_ready(void)
{
    return !s_usb_mode && s_fs_ok && s_card_ok && s_msc != NULL;
}

bool storage_card_ok(void)
{
    return s_card_ok;
}

const char *storage_sd_detail(void)
{
    return s_detail;
}

bool storage_fs_lock(uint32_t timeout_ms)
{
    if (!s_fs_lock) {
        return false;
    }
    TickType_t ticks = (timeout_ms == portMAX_DELAY) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(s_fs_lock, ticks) == pdTRUE;
}

void storage_fs_unlock(void)
{
    if (s_fs_lock) {
        xSemaphoreGiveRecursive(s_fs_lock);
    }
}

esp_err_t storage_enter_usb(void)
{
    if (!s_msc || !s_card_ok) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!storage_fs_lock(portMAX_DELAY)) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ret = ESP_OK;
    if (!s_usb_mode) {
        ESP_LOGI(TAG, "Handing microSD over to USB host");
        ret = tinyusb_msc_set_storage_mount_point(s_msc, TINYUSB_MSC_STORAGE_MOUNT_USB);
        if (ret == ESP_OK) {
            s_usb_mode = true;
            s_fs_ok = false;
            s_format_required = false;
            set_detail("USB mode");
        } else {
            ESP_LOGE(TAG, "Failed to set USB mount point: %s", esp_err_to_name(ret));
        }
    }
    publish_status();
    storage_fs_unlock();
    return ret;
}

esp_err_t storage_enter_wifi(void)
{
    if (!s_msc) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!storage_fs_lock(portMAX_DELAY)) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ret = ESP_OK;
    if (s_usb_mode) {
        ESP_LOGI(TAG, "Taking microSD back from USB host");
        /* Give TinyUSB task a moment to finish deferred USB writes. */
        vTaskDelay(pdMS_TO_TICKS(100));
        s_usb_mode = false;
        s_format_required = false;
        tinyusb_msc_set_storage_mount_point(s_msc, TINYUSB_MSC_STORAGE_MOUNT_APP);
        if (!detect_fs()) {
            set_detail("not FAT32");
            ret = ESP_ERR_NOT_FOUND;
        }
    } else if (!detect_fs()) {
        ret = ESP_ERR_NOT_FOUND;
    }

    publish_status();
    storage_fs_unlock();
    return ret;
}

esp_err_t storage_rescan(void)
{
    if (!storage_fs_lock(portMAX_DELAY)) {
        return ESP_ERR_TIMEOUT;
    }

    ESP_LOGI(TAG, "Rescanning microSD card");
    esp_err_t ret = ESP_OK;
    bool was_usb = s_usb_mode;
    s_usb_mode = false;

    if (s_msc) {
        /*
         * Force the storage object out of the APP state (which is sticky even when no
         * filesystem was mounted) and back, re-initialising the card on the way.
         * This avoids tinyusb_msc_delete_storage(), whose internal ESP_ERROR_CHECK()
         * aborts when the card carries no filesystem.
         */
        set_detail("rescanning");
        if (!was_usb) {
            /* Unmount /sdcard so the card can be re-initialised safely. */
            tinyusb_msc_set_storage_mount_point(s_msc, TINYUSB_MSC_STORAGE_MOUNT_USB);
            vTaskDelay(pdMS_TO_TICKS(80));
            ret = sdmmc_card_init(&s_host, s_card);
        } else {
            /* Coming back from USB: give deferred writes time to settle first. */
            vTaskDelay(pdMS_TO_TICKS(150));
            ret = sdmmc_card_init(&s_host, s_card);
        }
        if (ret == ESP_OK) {
            s_card_ok = true;
            s_format_required = false;
            tinyusb_msc_set_storage_mount_point(s_msc, TINYUSB_MSC_STORAGE_MOUNT_APP);
            if (detect_fs()) {
                set_detail("ok");
            } else {
                s_fs_ok = false;
                set_detail("not FAT32");
            }
        } else {
            ESP_LOGW(TAG, "sdmmc_card_init failed during rescan: %s", esp_err_to_name(ret));
            s_card_ok = false;
            s_fs_ok = false;
            set_detail(ret == ESP_ERR_TIMEOUT ? "no card" : "card err");
            /* Return storage to the APP flag state: the USB host then sees "no media". */
            s_format_required = false;
            tinyusb_msc_set_storage_mount_point(s_msc, TINYUSB_MSC_STORAGE_MOUNT_APP);
        }
    } else {
        /* No storage object yet (no card at boot): try to bring up the card now. */
        ret = sd_hw_init();
        if (ret == ESP_OK) {
            ret = msc_attach();
        }
    }

    publish_status();
    storage_fs_unlock();
    return ret;
}

esp_err_t storage_refresh_space(void)
{
    if (!s_msc || s_usb_mode || !s_fs_ok) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!storage_fs_lock(30)) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (!s_usb_mode && s_fs_ok) {
        uint64_t total = 0;
        uint64_t free_b = 0;
        if (esp_vfs_fat_info(STORAGE_MOUNT, &total, &free_b) == ESP_OK) {
            s_total_kb = (uint32_t)(total / 1024);
            s_free_kb = (uint32_t)(free_b / 1024);
            app_status_set_space(s_total_kb, s_free_kb);
            ret = ESP_OK;
        }
    }
    storage_fs_unlock();
    return ret;
}
