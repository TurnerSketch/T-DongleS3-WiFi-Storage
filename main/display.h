#pragma once

#include "esp_err.h"
#include "app_status.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initialise SPI bus, ST7735 panel and frame buffer. */
esp_err_t display_init(void);

/* Draw a simple boot progress screen. */
void display_splash(const char *line1, const char *line2);

/* Draw the full status screen for the given snapshot. */
void display_render(const app_status_t *st);

#ifdef __cplusplus
}
#endif
