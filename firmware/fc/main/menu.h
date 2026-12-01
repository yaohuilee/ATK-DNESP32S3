#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "fc_game.h"
#include "headphones.h"

enum { FC_MENU_PAGE_SIZE = 6 };
typedef enum {
    FC_PAUSE_RESUME, FC_PAUSE_RESET, FC_PAUSE_SAVE, FC_PAUSE_LOAD, FC_PAUSE_EXIT, FC_PAUSE_ITEMS,
} fc_pause_item_t;
typedef enum { FC_EXIT_RETRY, FC_EXIT_RETURN, FC_EXIT_DISCARD } fc_exit_item_t;

esp_err_t menu_init(void);
esp_err_t menu_draw(unsigned selected, bool keyboard_present, bool game_failed, bool save_failed, speaker_state_t speaker);
esp_err_t menu_draw_help(bool keyboard_present);
esp_err_t menu_draw_pause(unsigned selected, fc_pause_item_t item, bool confirming, bool replace_save,
                          bool delete_confirm, fc_exit_item_t exit_item, fc_state_notice_t notice);
