#pragma once

#include <stdbool.h>
#include <stdint.h>

enum {
    PAD_A = 1 << 0, PAD_B = 1 << 1, PAD_SELECT = 1 << 2, PAD_START = 1 << 3,
    PAD_UP = 1 << 4, PAD_DOWN = 1 << 5, PAD_LEFT = 1 << 6, PAD_RIGHT = 1 << 7,
    PAD_ESCAPE = 1 << 8, PAD_VOLUME_DOWN = 1 << 9, PAD_VOLUME_UP = 1 << 10,
    PAD_HELP = 1 << 11,
    PAD_DIM = 1 << 12, PAD_BRIGHTEN = 1 << 13,
    PAD_SPEAKER_DOWN = 1 << 14, PAD_SPEAKER_UP = 1 << 15, PAD_SPEAKER_MUTE = 1 << 16,
    PAD_DELETE = 1 << 17,
    PAD_AUDIO_TEST = 1 << 18,
    PAD_AUDIO_REFERENCE = 1 << 19,
};

void keyboard_start(void);
uint32_t keyboard_held(void);
uint32_t keyboard_take_pressed(void);
bool keyboard_connected(void);
