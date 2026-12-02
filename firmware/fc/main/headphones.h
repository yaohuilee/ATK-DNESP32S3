#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

enum { FC_PCM_RATE = 24000, FC_PCM_SAMPLES = 400, FC_SPEAKER_MAX_LEVEL = 6 };

typedef struct {
    unsigned written, nonzero, dropped, errors;
} headphones_stats_t;

typedef struct {
    unsigned level;
    bool muted;
} speaker_state_t;

esp_err_t headphones_init(void);
void headphones_submit(const int16_t pcm[FC_PCM_SAMPLES]);
void headphones_discard_pending(void);
esp_err_t headphones_test_tone(void);
esp_err_t headphones_test_reference(void);
void headphones_adjust(int step);
void speaker_adjust(int direction);
void speaker_toggle_mute(void);
speaker_state_t speaker_state(void);
headphones_stats_t headphones_stats(void);
