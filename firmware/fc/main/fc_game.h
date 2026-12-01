#pragma once

#include <stdbool.h>
#include <stdint.h>

enum { FC_CPU_RAM_BYTES = 2048 };

typedef enum {
    FC_STATE_IDLE, FC_STATE_SAVING, FC_STATE_LOADING, FC_STATE_DELETING,
    FC_STATE_SAVED, FC_STATE_LOADED, FC_STATE_DELETED, FC_STATE_FULL, FC_STATE_FAILED,
    FC_STATE_EXITING, FC_STATE_EXIT_FAILED,
} fc_state_notice_t;

typedef enum { FC_SLOT_EMPTY, FC_SLOT_READY, FC_SLOT_OLD, FC_SLOT_DAMAGED, FC_SLOT_UNKNOWN } fc_slot_t;
typedef enum { FC_STATE_SAVE = 1, FC_STATE_LOAD, FC_STATE_DELETE } fc_state_action_t;

void fc_game_init(void);
void fc_game_open(unsigned index, bool wait_for_enter_release);
void fc_game_close(void);
void fc_game_exit(bool replace_cartridge_save);
void fc_game_discard_and_exit(void);
void fc_game_dismiss_exit_failure(void);
bool fc_game_active(void);
bool fc_game_busy(void);
bool fc_game_failed(void);
bool fc_game_save_failed(void);
bool fc_game_paused(void);
void fc_game_pause(void);
void fc_game_resume(bool reset);
bool fc_game_pause_frame(uint16_t *target);
bool fc_game_state_supported(void);
fc_slot_t fc_game_state_slot(void);
fc_state_notice_t fc_game_state_notice(void);
bool fc_game_operation_pending(void);
void fc_game_request_state(fc_state_action_t action);
bool fc_game_protects_cartridge_save(void);
void fc_game_test_start(void);
void fc_game_test_a(void);
