#pragma once

#include <stddef.h>

void external_temp_start(void);
void external_temp_poll(void);
void external_temp_row(unsigned row, char *text, size_t size);
