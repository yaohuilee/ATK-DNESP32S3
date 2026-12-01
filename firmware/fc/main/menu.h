#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "headphones.h"

enum { FC_MENU_PAGE_SIZE = 6 };
typedef enum {
    FC_PAUSE_RESUME, FC_PAUSE_RESET, FC_PAUSE_SAVE, FC_PAUSE_LOAD, FC_PAUSE_EXIT, FC_PAUSE_ITEMS,
} fc_pause_item_t;

esp_err_t menu_init(void);
esp_err_t menu_draw(unsigned selected, bool keyboard_present, bool game_failed, bool save_failed, speaker_state_t speaker);
esp_err_t menu_draw_help(bool keyboard_present);
esp_err_t menu_draw_pause(unsigned selected, fc_pause_item_t item, bool confirming, bool replace_save);
