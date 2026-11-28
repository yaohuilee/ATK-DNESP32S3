#pragma once

#include <stdbool.h>
#include <stddef.h>

bool video_bench_running(void);
void video_bench_start(void);
void video_bench_stop(void);
bool video_bench_step(void);
void video_bench_row(unsigned row, char *text, size_t size);
