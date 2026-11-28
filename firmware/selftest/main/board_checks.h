#pragma once

#include <stddef.h>
#include "driver/i2c_master.h"
#include "esp_err.h"

void board_checks_init(i2c_master_bus_handle_t bus);
void board_checks_poll(void);
void board_checks_row(unsigned page, unsigned row, char *text, size_t size);
void board_checks_key2(unsigned page);
void board_checks_page_enter(unsigned page);
void board_checks_camera(void);

enum { CHECK_PAGE_KEYS, CHECK_PAGE_SENSORS, CHECK_PAGE_IO, CHECK_PAGE_ACCESSORIES,
       CHECK_PAGE_TEMP, CHECK_PAGE_RADIO, CHECK_PAGE_RECEIVER, CHECK_PAGE_VIDEO, CHECK_PAGE_COUNT };
