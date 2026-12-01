#include "fc_state.h"
#include <map004.c>

void fc_mmc3_state(int fields[7], bool restore)
{
    if (restore) {
        irq.counter = fields[0];
        irq.latch = fields[1];
        irq.enabled = fields[2];
        irq.reset = fields[3];
        reg = fields[4];
        command = fields[5];
        vrombase = fields[6];
    } else {
        fields[0] = irq.counter;
        fields[1] = irq.latch;
        fields[2] = irq.enabled;
        fields[3] = irq.reset;
        fields[4] = reg;
        fields[5] = command;
        fields[6] = vrombase;
    }
}
