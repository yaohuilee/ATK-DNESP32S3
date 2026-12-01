#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    FC_STATE_IDLE, FC_STATE_WORKING, FC_STATE_SAVED, FC_STATE_LOADED, FC_STATE_FAILED,
} fc_state_notice_t;

void fc_game_init(void);
void fc_game_open(unsigned index, bool wait_for_enter_release);
void fc_game_close(void);
void fc_game_exit(bool replace_cartridge_save);
bool fc_game_active(void);
bool fc_game_busy(void);
bool fc_game_failed(void);
bool fc_game_save_failed(void);
bool fc_game_paused(void);
void fc_game_pause(void);
void fc_game_resume(bool reset);
bool fc_game_pause_frame(uint16_t *target);
bool fc_game_state_supported(void);
bool fc_game_state_exists(void);
fc_state_notice_t fc_game_state_notice(void);
void fc_game_request_state(bool load);
bool fc_game_protects_cartridge_save(void);
void fc_game_test_start(void);
void fc_game_test_a(void);
