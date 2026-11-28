#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "driver/i2s_std.h"

bool net_radio_start(i2s_chan_handle_t speaker);
bool net_radio_provisioned(void);
void net_radio_stop(void);
bool net_radio_busy(void);
void net_radio_adjust(int step);
void net_radio_next_station(void);
void net_radio_row(unsigned row, char *text, size_t size);
