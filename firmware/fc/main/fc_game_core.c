// Keep upstream CPU/PPU timing and choose whether to draw independently of audio.
#include <nes6502.h>
#include "fc_mappers.h"

static int execute_with_mapper_clock(int cycles)
{
    const int elapsed = nes6502_execute(cycles);
    fc_vrc7_clock_irq();
    return elapsed;
}

#define nes6502_execute execute_with_mapper_clock
#define nes_setfiq upstream_nes_setfiq
#include <nes.c>
#undef nes6502_execute
#undef nes_setfiq

void nes_setfiq(uint8 value)
{
    // Inhibiting the frame IRQ acknowledges a pending APU frame interrupt.
    if ((value & 0x40) && nes_context->fiq_occurred) {
        nes_context->fiq_occurred = false;
        nes_cpu->int_pending = 0;
    }
    upstream_nes_setfiq(value);
}

void fc_core_step(bool draw)
{
    fc_vrc7_begin_frame();
    nes_renderframe(draw);
    system_video(draw);
}

void fc_core_begin(void)
{
    osd_setsound(nes_context->apu->process);
    nes_context->scanline_cycles = 0;
    nes_setfiq(nes_context->fiq_state);
}
