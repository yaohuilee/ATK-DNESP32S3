#pragma once

#include "fc_roms.h"

esp_err_t fc_saves_init(void);
esp_err_t fc_save_open(const fc_rom_info_t *rom, uint8_t *ram, size_t size,
                       uint8_t *extra_ram, size_t extra_size);
esp_err_t fc_save_sync(bool exiting);
bool fc_save_has_changes(void);
void fc_save_close(void);
