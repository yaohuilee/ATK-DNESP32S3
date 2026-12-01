#pragma once

#include <stdbool.h>
#include "esp_err.h"

esp_err_t board_io_init(void);
esp_err_t board_lcd_reset(bool released);
esp_err_t board_backlight_set(bool enabled);
esp_err_t board_speaker_set(bool enabled);
