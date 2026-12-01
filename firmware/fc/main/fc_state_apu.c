#include "fc_state.h"
#include <nes_apu_state_source.c>

void fc_apu_state(int *noise, int32_t *filter, bool restore)
{
    if (restore) {
        sreg = *noise;
        prev_sample = *filter;
    } else {
        *noise = sreg;
        *filter = prev_sample;
    }
}
