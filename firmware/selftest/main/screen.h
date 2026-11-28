#pragma once

#include <stdint.h>
#include "esp_err.h"

enum { SCREEN_WIDTH = 320, SCREEN_HEIGHT = 240, SCREEN_ROWS = 15, SCREEN_TEXT_BYTES = 96,
       SCREEN_DEFAULT_HZ = 20 * 1000 * 1000 };

esp_err_t screen_init(void);
esp_err_t screen_set_clock(unsigned hz);
esp_err_t screen_video_open(unsigned hz, unsigned *stripe_rows, int *clock_khz);
esp_err_t screen_video_close(void);
esp_err_t screen_frame(const uint8_t *rgb565_be);
esp_err_t screen_line(unsigned row, const char *text, uint16_t foreground,
                      uint16_t background);
