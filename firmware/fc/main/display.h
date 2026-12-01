#pragma once

#include <stdint.h>
#include "esp_err.h"

enum { FC_WIDTH = 320, FC_HEIGHT = 240, FC_NES_WIDTH = 256, FC_BRIGHTNESS_LEVELS = 5 };
esp_err_t display_init(void);
esp_err_t display_frame(const uint16_t *pixels);
esp_err_t display_indexed_frame(const uint8_t *pixels, const uint16_t *palette);
void display_brightness_adjust(int direction);
unsigned display_brightness_level(void);
uint16_t display_dim_rgb565(uint16_t color, unsigned level);

static inline void display_expand_nes_row(uint32_t *target, const uint8_t *source, const uint16_t *palette)
{
    // Nearest-neighbor 5:4 stretch. Pack RGB565 pairs for aligned stores.
    for (unsigned col = 0; col < FC_NES_WIDTH; col += 8, target += 5) {
        const uint32_t a = palette[source[col]];
        const uint32_t b = palette[source[col + 1]];
        const uint32_t c = palette[source[col + 2]];
        const uint32_t d = palette[source[col + 3]];
        const uint32_t e = palette[source[col + 4]];
        const uint32_t f = palette[source[col + 5]];
        const uint32_t g = palette[source[col + 6]];
        const uint32_t h = palette[source[col + 7]];
        target[0] = a | (b << 16);
        target[1] = c | (c << 16);
        target[2] = d | (e << 16);
        target[3] = f | (g << 16);
        target[4] = g | (h << 16);
    }
}
