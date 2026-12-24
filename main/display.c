#include "display.h"
#include "app_config.h"
#include "board.h"
#include "font5x7.h"
#include "font_cyr.h"
#include "wifi_ap.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_st7735.h"

static const char *TAG = "display";

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_io;
static uint16_t *s_fb;

/* Standard RGB565 colours */
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define C_BG        RGB565(8, 12, 22)
#define C_WHITE     RGB565(255, 255, 255)
#define C_DIM       RGB565(155, 165, 180)
#define C_CYAN      RGB565(0, 220, 255)
#define C_GREEN     RGB565(80, 230, 110)
#define C_YELLOW    RGB565(255, 210, 70)
#define C_RED       RGB565(255, 85, 85)
#define C_ORANGE    RGB565(240, 140, 25)
#define C_BLUE      RGB565(0, 115, 200)
#define C_PURPLE    RGB565(110, 90, 200)
#define C_BLACK     RGB565(0, 0, 0)

/* The panel expects big-endian RGB565 bytes, ESP32 is little-endian. */
static inline uint16_t fb_px(uint16_t rgb)
{
    return (uint16_t)((rgb >> 8) | (rgb << 8));
}

static void fb_clear(uint16_t color)
{
    uint16_t v = fb_px(color);
    for (int i = 0; i < LCD_WIDTH * LCD_HEIGHT; i++) {
        s_fb[i] = v;
    }
}

static void fb_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > LCD_WIDTH ? LCD_WIDTH : x + w;
    int y1 = y + h > LCD_HEIGHT ? LCD_HEIGHT : y + h;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    uint16_t v = fb_px(color);
    for (int yy = y0; yy < y1; yy++) {
        uint16_t *row = s_fb + yy * LCD_WIDTH;
        for (int xx = x0; xx < x1; xx++) {
            row[xx] = v;
        }
    }
}

/* Decode one UTF-8 codepoint; invalid bytes are returned as '?'. */
static uint32_t utf8_next(const char **ps)
{
    const unsigned char *p = (const unsigned char *)*ps;
    unsigned char c = *p;
    if (c < 0x80) {
        *ps = (const char *)(p + 1);
        return c;
    }
    size_t n = 0;
    uint32_t cp = 0;
    if (c >= 0xC2 && c <= 0xDF) {
        n = 1;
        cp = c & 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
        n = 2;
        cp = c & 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        n = 3;
        cp = c & 0x07;
    } else {
        *ps = (const char *)(p + 1);
        return '?';
    }
    for (size_t i = 1; i <= n; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            *ps = (const char *)(p + 1);
            return '?';
        }
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    *ps = (const char *)(p + n + 1);
    return cp;
}

static int text_chars(const char *str)
{
    int n = 0;
    const char *p = str ? str : "";
    while (*p) {
        utf8_next(&p);
        n++;
    }
    return n;
}

/* Return the 5-column bitmap for a Unicode codepoint (ASCII or Cyrillic). */
static const uint8_t *glyph_for_cp(uint32_t cp, uint8_t fallback[5])
{
    if (cp >= 0x20 && cp <= 0x7E) {
        return font5x7[cp - 0x20];
    }
    int idx = -1;
    if (cp >= 0x410 && cp <= 0x42F) {          /* А..Я */
        idx = (int)(cp - 0x410);
    } else if (cp == 0x401) {                  /* Ё */
        idx = 32;
    } else if (cp >= 0x430 && cp <= 0x44F) {   /* а..я -> uppercase glyphs */
        idx = (int)(cp - 0x430);
    } else if (cp == 0x451) {                  /* ё */
        idx = 32;
    }
    if (idx >= 0 && idx < (int)(sizeof(font5x7_cyr) / sizeof(font5x7_cyr[0]))) {
        return font5x7_cyr[idx];
    }
    memcpy(fallback, font5x7['?' - 32], 5);
    return fallback;
}

/* Draw text using the 5x7 font (6 px advance, 8 px line height), scaled by 1..3.
 * Stops at max_chars or when the line reaches the right screen edge. */
static void fb_text(int x, int y, const char *str, uint16_t fg, uint16_t bg, int scale, int max_chars)
{
    if (scale < 1) {
        scale = 1;
    }
    int cw = 6 * scale;
    int ch = 8 * scale;
    const char *p = str ? str : "";
    int drawn = 0;
    while (*p && drawn < max_chars && x < LCD_WIDTH) {
        uint8_t fallback[5];
        uint32_t cp = utf8_next(&p);
        const uint8_t *glyph = glyph_for_cp(cp, fallback);

        /* character background */
        fb_fill_rect(x, y, cw, ch, bg);

        for (int col = 0; col < 5; col++) {
            uint8_t bits = glyph[col];
            for (int row = 0; row < 8; row++) {
                if (bits & (1u << row)) {
                    int px_x = x + col * scale;
                    int px_y = y + row * scale;
                    fb_fill_rect(px_x, px_y, scale, scale, fg);
                }
            }
        }
        x += cw;
        drawn++;
    }
}

static void fb_text_center(int y, const char *str, uint16_t fg, uint16_t bg, int scale)
{
    int w = text_chars(str) * 6 * scale;
    int x = (LCD_WIDTH - w) / 2;
    if (x < 0) {
        x = 0;
    }
    fb_text(x, y, str, fg, bg, scale, 255);
}

static void fb_push(void)
{
    if (s_panel && s_fb) {
        esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_WIDTH, LCD_HEIGHT, s_fb);
    }
}

static void fmt_kb(uint32_t kb, char *out, size_t n)
{
    if (kb >= 1024u * 1024u) {
        snprintf(out, n, "%.1fG", kb / (1024.0 * 1024.0));
    } else if (kb >= 1024u) {
        snprintf(out, n, "%.1fM", kb / 1024.0);
    } else {
        snprintf(out, n, "%uK", (unsigned)kb);
    }
}

static void draw_header(const char *label, uint16_t bg)
{
    fb_fill_rect(0, 0, LCD_WIDTH, 12, bg);
    fb_text(2, 2, "T-DONGLE S3", C_WHITE, bg, 1, 255);
    int lw = text_chars(label) * 6;
    fb_text(LCD_WIDTH - lw - 3, 2, label, C_WHITE, bg, 1, 255);
}

esp_err_t display_init(void)
{
    ESP_LOGI(TAG, "Init ST7735 160x80 display");

    /* Backlight off while initialising (active LOW) */
    gpio_config_t bk = {
        .pin_bit_mask = (1ULL << PIN_LCD_BCKL),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&bk);
    gpio_set_level(PIN_LCD_BCKL, 1);

    s_fb = (uint16_t *)heap_caps_malloc(LCD_WIDTH * LCD_HEIGHT * sizeof(uint16_t),
                                        MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_fb) {
        ESP_LOGE(TAG, "No memory for frame buffer");
        return ESP_ERR_NO_MEM;
    }
    fb_clear(C_BG);

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_LCD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_LCD_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_WIDTH * LCD_HEIGHT * sizeof(uint16_t) + 64,
    };
    esp_err_t ret = spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(ret));
        return ret;
    }

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = PIN_LCD_CS,
        .dc_gpio_num = PIN_LCD_DC,
        .spi_mode = 0,
        .pclk_hz = 40 * 1000 * 1000,
        .trans_queue_depth = 4,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ret = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_cfg, &s_io);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_spi: %s", esp_err_to_name(ret));
        return ret;
    }

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .data_endian = LCD_RGB_DATA_ENDIAN_LITTLE,
        .bits_per_pixel = 16,
    };
    ret = esp_lcd_new_panel_st7735(s_io, &panel_cfg, &s_panel);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_st7735: %s", esp_err_to_name(ret));
        return ret;
    }

    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_invert_color(s_panel, true);
    /* Offsets and orientation for the T-Dongle S3 160x80 panel */
    esp_lcd_panel_set_gap(s_panel, 1, 26);
    esp_lcd_panel_swap_xy(s_panel, true);
    esp_lcd_panel_mirror(s_panel, false, true);
    esp_lcd_panel_disp_on_off(s_panel, true);

    /* Backlight on */
    gpio_set_level(PIN_LCD_BCKL, 0);
    return ESP_OK;
}

void display_splash(const char *line1, const char *line2)
{
    if (!s_fb) {
        return;
    }
    fb_clear(C_BG);
    draw_header(T("BOOT", "ЗАПУСК"), C_PURPLE);
    fb_text_center(18, "T-DONGLE S3", C_CYAN, C_BG, 2);
    fb_text_center(44, T("WiFi <-> USB Storage", "WiFi <-> USB Хранилище"), C_DIM, C_BG, 1);
    if (line1) {
        fb_text_center(56, line1, C_WHITE, C_BG, 1);
    }
    if (line2) {
        fb_text_center(68, line2, C_YELLOW, C_BG, 1);
    }
    fb_push();
}

void display_render(const app_status_t *st)
{
    if (!s_fb || !s_panel || !st) {
        return;
    }

    const char *label = T("BOOT", "ЗАПУСК");
    uint16_t hdr = C_PURPLE;
    switch (st->mode) {
    case APP_MODE_WIFI:
        label = "WiFi";
        hdr = C_BLUE;
        break;
    case APP_MODE_USB:
        label = "USB";
        hdr = C_ORANGE;
        break;
    case APP_MODE_NOSD:
    case APP_MODE_NOFS:
        label = T("ERROR", "ОШИБКА");
        hdr = C_RED;
        break;
    case APP_MODE_BOOT:
    default:
        break;
    }

    char line[96];
    char sz[16];
    fb_clear(C_BG);
    draw_header(label, hdr);

    if (st->mode == APP_MODE_WIFI) {
        const char *ip = (st->wifi_up && st->ip[0]) ? st->ip : T("Starting...", "Запуск...");
        fb_text_center(14, ip, C_CYAN, C_BG, 2);

        snprintf(line, sizeof(line), T("SSID: %s", "СЕТЬ: %s"), AP_SSID);
        fb_text(2, 32, line, C_WHITE, C_BG, 1, 255);

        char pass[64];
        wifi_ap_get_password(pass, sizeof(pass));
        snprintf(line, sizeof(line), T("PASS: %s", "ПАРОЛЬ: %s"), pass);
        fb_text(2, 40, line, C_WHITE, C_BG, 1, 255);

        fmt_kb(st->free_kb, sz, sizeof(sz));
        snprintf(line, sizeof(line), T("SD:%s free  STA:%u", "SD:%s своб  КЛ:%u"),
                 sz, (unsigned)st->clients);
        fb_text(2, 48, line, C_GREEN, C_BG, 1, 255);

        snprintf(line, sizeof(line), T("EV: %s", "Соб: %s"), st->last_event);
        fb_text(2, 56, line, C_YELLOW, C_BG, 1, 255);

        snprintf(line, sizeof(line), T("CLI:%u  UP:%u  DN:%u", "КЛ:%u  ЗАГР:%u  СКАЧ:%u"),
                 (unsigned)st->clients, (unsigned)st->up_count, (unsigned)st->down_count);
        fb_text(2, 64, line, C_DIM, C_BG, 1, 255);

        fb_text(2, 72, T("BTN:USB  HOLD:rescan", "КН:USB  УДЕРЖ:СКАН"), C_DIM, C_BG, 1, 255);
    } else if (st->mode == APP_MODE_USB) {
        fb_text_center(14, T("USB DRIVE", "USB ДИСК"), C_ORANGE, C_BG, 2);
        fb_text(2, 32, T("microSD is exposed to PC", "microSD подключена к ПК"), C_WHITE, C_BG, 1, 255);
        fb_text(2, 40, T("Open Explorer / This PC", "Откройте Проводник"), C_WHITE, C_BG, 1, 255);

        fmt_kb(st->free_kb, sz, sizeof(sz));
        snprintf(line, sizeof(line), T("SD:%s free%s", "SD:%s своб%s"),
                 sz, st->usb_attached ? "" : T(" (no PC?)", " (нет ПК?)"));
        fb_text(2, 48, line, C_GREEN, C_BG, 1, 255);

        fb_text(2, 56, T("WiFi web UI is paused", "Веб-интерфейс на паузе"), C_YELLOW, C_BG, 1, 255);
        fb_text(2, 64, T("Eject safely on PC first", "Сначала извлеките диск"), C_DIM, C_BG, 1, 255);
        fb_text(2, 72, T("BTN:WiFi  HOLD:rescan", "КН:WiFi  УДЕРЖ:СКАН"), C_DIM, C_BG, 1, 255);
    } else if (st->mode == APP_MODE_NOFS) {
        fb_text_center(14, T("NO FAT32", "НЕТ FAT32"), C_RED, C_BG, 2);
        fb_text(2, 32, T("Card is not FAT32", "Карта не в FAT32"), C_WHITE, C_BG, 1, 255);
        fb_text(2, 40, T("Format via USB on PC", "Формат через USB на ПК"), C_YELLOW, C_BG, 1, 255);
        if (st->wifi_up) {
            snprintf(line, sizeof(line), "AP: %s", AP_SSID);
        } else {
            snprintf(line, sizeof(line), "%s", T("WiFi AP: failed", "WiFi AP: ошибка"));
        }
        fb_text(2, 48, line, C_WHITE, C_BG, 1, 255);
        snprintf(line, sizeof(line), "http://%s", st->ip);
        fb_text(2, 56, line, C_CYAN, C_BG, 1, 255);
        snprintf(line, sizeof(line), T("EV: %s", "Соб: %s"), st->last_event);
        fb_text(2, 64, line, C_YELLOW, C_BG, 1, 255);
        fb_text(2, 72, T("BTN:USB  HOLD:rescan", "КН:USB  УДЕРЖ:СКАН"), C_DIM, C_BG, 1, 255);
    } else if (st->mode == APP_MODE_NOSD) {
        fb_text_center(14, T("NO SD CARD", "НЕТ КАРТЫ"), C_RED, C_BG, 2);
        fb_text(2, 32, T("Insert FAT32 microSD card", "Вставьте microSD FAT32"), C_WHITE, C_BG, 1, 255);
        snprintf(line, sizeof(line), T("Err: %s", "Ош: %s"),
                 st->sd_detail[0] ? st->sd_detail : "unknown");
        fb_text(2, 40, line, C_RED, C_BG, 1, 255);
        if (st->wifi_up) {
            snprintf(line, sizeof(line), "AP: %s", AP_SSID);
        } else {
            snprintf(line, sizeof(line), "%s", T("WiFi AP: failed", "WiFi AP: ошибка"));
        }
        fb_text(2, 48, line, C_WHITE, C_BG, 1, 255);
        snprintf(line, sizeof(line), "http://%s", st->ip);
        fb_text(2, 56, line, C_CYAN, C_BG, 1, 255);
        snprintf(line, sizeof(line), T("CLI:%u  web UI: see error", "КЛ:%u  веб: см. ошибку"),
                 (unsigned)st->clients);
        fb_text(2, 64, line, C_DIM, C_BG, 1, 255);
        fb_text(2, 72, T("BTN:retry HOLD:rescan", "КН:повтор УДЕРЖ:СКАН"), C_DIM, C_BG, 1, 255);
    } else {
        /* BOOT */
        fb_text_center(14, T("STARTING", "ЗАПУСК"), C_CYAN, C_BG, 2);
        snprintf(line, sizeof(line), T("EV: %s", "Соб: %s"), st->last_event);
        fb_text(2, 40, line, C_YELLOW, C_BG, 1, 255);
        fb_text_center(64, "LilyGo T-Dongle S3", C_DIM, C_BG, 1);
    }

    fb_push();
}
