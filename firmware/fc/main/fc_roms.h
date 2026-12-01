#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

enum { FC_ROM_ID_BYTES = 32, FC_ROM_INDEX_BITS = 10, FC_ROM_MAX_ENTRIES = 1U << FC_ROM_INDEX_BITS };

typedef struct {
    char id[FC_ROM_ID_BYTES];
    uint32_t size, crc32;
    unsigned mapper;
    bool supported, battery;
} fc_rom_info_t;

esp_err_t fc_rom_catalog_init(void);
unsigned fc_rom_count(void);
esp_err_t fc_rom_info(unsigned index, fc_rom_info_t *info);
esp_err_t fc_rom_read(unsigned index, uint8_t *destination, size_t size);
