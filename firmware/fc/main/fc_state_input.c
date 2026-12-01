#include "fc_state.h"
#include <nesinput.c>

void fc_input_state(int counts[4], bool restore)
{
    if (restore) {
        pad0_readcount = counts[0];
        pad1_readcount = counts[1];
        ppad_readcount = counts[2];
        ark_readcount = counts[3];
    } else {
        counts[0] = pad0_readcount;
        counts[1] = pad1_readcount;
        counts[2] = ppad_readcount;
        counts[3] = ark_readcount;
    }
}
