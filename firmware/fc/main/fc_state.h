#pragma once
#include "fc_game.h"
#include "fc_roms.h"

esp_err_t fc_states_init(void);
bool fc_state_supported(unsigned mapper);
fc_slot_t fc_state_slot(const fc_rom_info_t *rom);
esp_err_t fc_state_save(const fc_rom_info_t *rom);
esp_err_t fc_state_load(const fc_rom_info_t *rom);
esp_err_t fc_state_delete(const fc_rom_info_t *rom);

void fc_apu_state(int *noise, int32_t *filter, bool restore);
void fc_input_state(int counts[4], bool restore);
void fc_mmc3_state(int fields[7], bool restore);
