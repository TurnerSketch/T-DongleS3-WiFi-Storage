#pragma once

/* =========================================================================
 *  LilyGo T-Dongle S3 (ESP32-S3, 16 MB flash, no PSRAM, ST7735 160x80 LCD)
 *  Board pin map
 * ========================================================================= */

/* ST7735 LCD on SPI2 */
#define PIN_LCD_MOSI        3
#define PIN_LCD_SCLK        5
#define PIN_LCD_CS          4
#define PIN_LCD_DC          2
#define PIN_LCD_RST         1
#define PIN_LCD_BCKL        38      /* active LOW backlight */

#define LCD_WIDTH           160
#define LCD_HEIGHT          80

/* microSD slot - SDMMC 4-bit */
#define PIN_SD_CLK          12
#define PIN_SD_CMD          16
#define PIN_SD_D0           14
#define PIN_SD_D1           17
#define PIN_SD_D2           21
#define PIN_SD_D3           18

/* Side "BOOT" button */
#define PIN_BUTTON          0

/* APA102 RGB status LED */
#define PIN_LED_DI          40
#define PIN_LED_CLK         39

/* Storage / network settings */
#define STORAGE_MOUNT       "/sdcard"
#define AP_SSID             "TDongle-Storage"
#define AP_PASSWORD         "12345678"

#define FW_VERSION          "1.0"
