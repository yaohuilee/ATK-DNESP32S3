#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool fc_vrc7_open(void);
void fc_vrc7_close(void);
void fc_vrc7_begin_frame(void);
void fc_vrc7_clock_irq(void);
unsigned fc_vrc7_nonzero_samples(void);
unsigned fc_vrc7_register_writes(void);
size_t fc_vrc7_state_size(void);
bool fc_vrc7_save_state(void *buffer);
bool fc_vrc7_load_state(const void *buffer, bool apply);

bool fc_mmc5_bg_begin(unsigned sprite_height);
void fc_mmc5_sprite_begin(unsigned sprite_height);
const uint8_t *fc_mmc5_bg_tile(unsigned nametable_address, unsigned tile, unsigned row,
                               uint8_t *palette_offset);
void fc_mmc5_deactivate(void);
void fc_mmc5_prepare_audio(void);
bool fc_mmc5_ready(void);
uint8_t *fc_mmc5_extra_ram(size_t *size);
unsigned fc_mmc5_split_writes(void);
size_t fc_mmc5_state_size(void);
void fc_mmc5_save_state(void *buffer);
bool fc_mmc5_load_state(const void *buffer, bool apply);
