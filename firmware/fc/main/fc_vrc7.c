#include "fc_mappers.h"
#include "headphones.h"

#include <nes.h>
#include <nes_mmc.h>
#include <string.h>
#include "emu2413.h"

enum {
    VRC7_CLOCK = 3579545, VRC7_NATIVE_RATE = (VRC7_CLOCK + 36) / 72,
    CPU_CYCLES_PER_FRAME = 29781,
};
static OPLL *opll;
typedef struct {
    int16_t samples[FC_PCM_SAMPLES];
    unsigned generated, mixed, nonzero, register_writes, sample_phase;
    uint32_t frame_cycles, irq_cycles;
    unsigned irq_latch, irq_counter, irq_prescaler;
    bool muted, ram_enabled, irq_enabled, irq_after_ack, irq_cpu_mode;
} vrc7_mapper_t;
static vrc7_mapper_t vrc7;

typedef struct {
    vrc7_mapper_t registers;
    OPLL_VRC7_STATE sound;
} vrc7_snapshot_t;

bool fc_vrc7_open(void)
{
    opll = OPLL_new(VRC7_CLOCK, VRC7_NATIVE_RATE);
    return opll != NULL;
}

void fc_vrc7_close(void)
{
    if (opll) OPLL_delete(opll);
    opll = NULL;
}

static void vrc7_reset_sound(void)
{
    OPLL_reset(opll);
    OPLL_setChipType(opll, OPLL_VRC7_TONE);
    OPLL_resetPatch(opll, OPLL_VRC7_TONE);
    OPLL_setMask(opll, OPLL_MASK_CH(6) | OPLL_MASK_CH(7) | OPLL_MASK_CH(8) | OPLL_MASK_RHYTHM);
}

void fc_vrc7_begin_frame(void)
{
    if (!opll) return;
    vrc7.frame_cycles = nes6502_getcycles(false);
    vrc7.generated = vrc7.mixed = 0;
}

static void synthesize_until(unsigned count)
{
    if (vrc7.generated >= count) return;
    if (!vrc7.register_writes) {
        memset(vrc7.samples + vrc7.generated, 0, (count - vrc7.generated) * sizeof(vrc7.samples[0]));
        vrc7.generated = count;
        return;
    }
    while (vrc7.generated < count) {
        int sum = 0;
        unsigned ticks = 0;
        vrc7.sample_phase += VRC7_NATIVE_RATE;
        do {
            sum += OPLL_calcVRC7Native(opll);
            ++ticks;
            vrc7.sample_phase -= FC_PCM_RATE;
        } while (vrc7.sample_phase >= FC_PCM_RATE);
        const int sample = ticks == 3 ? sum / 3 : sum / 2;
        vrc7.samples[vrc7.generated++] = vrc7.muted ? 0 : sample;
    }
}

static void flush_register_time(void)
{
    const uint32_t elapsed = nes6502_getcycles(false) - vrc7.frame_cycles;
    const unsigned count = elapsed >= CPU_CYCLES_PER_FRAME ? FC_PCM_SAMPLES :
                           elapsed * FC_PCM_SAMPLES / CPU_CYCLES_PER_FRAME;
    synthesize_until(count);
}

static int32 vrc7_sample(void)
{
    synthesize_until(vrc7.mixed + 1);
    const int16_t sample = vrc7.samples[vrc7.mixed++];
    vrc7.nonzero += sample != 0;
    return 3 * (int32)sample;
}

unsigned fc_vrc7_nonzero_samples(void)
{
    return opll ? vrc7.nonzero : 0;
}

unsigned fc_vrc7_register_writes(void)
{
    return vrc7.register_writes;
}

size_t fc_vrc7_state_size(void)
{
    return sizeof(vrc7_snapshot_t);
}

bool fc_vrc7_save_state(void *buffer)
{
    vrc7_snapshot_t *state = buffer;
    state->registers = vrc7;
    return OPLL_saveVRC7State(opll, &state->sound);
}

bool fc_vrc7_load_state(const void *buffer, bool apply)
{
    const vrc7_snapshot_t *state = buffer;
    if (state->registers.generated > FC_PCM_SAMPLES || state->registers.mixed > FC_PCM_SAMPLES ||
        state->registers.sample_phase >= FC_PCM_RATE ||
        !OPLL_loadVRC7State(opll, &state->sound, apply)) return false;
    if (apply) vrc7 = state->registers;
    return true;
}

void fc_vrc7_clock_irq(void)
{
    if (!opll) return;
    const uint32_t now = nes6502_getcycles(false);
    unsigned clocks = now - vrc7.irq_cycles;
    vrc7.irq_cycles = now;
    if (!vrc7.irq_enabled) return;
    if (!vrc7.irq_cpu_mode) {
        const unsigned dots = vrc7.irq_prescaler + 3 * clocks;
        vrc7.irq_prescaler = dots % 341;
        clocks = dots / 341;
    }
    if (clocks < 256 - vrc7.irq_counter) {
        vrc7.irq_counter += clocks;
        return;
    }
    clocks -= 256 - vrc7.irq_counter;
    vrc7.irq_counter = vrc7.irq_latch + clocks % (256 - vrc7.irq_latch);
    nes_irq();
}

static void vrc7_write(uint32 address, uint8 value)
{
    if (address < 0x8000) {
        if (vrc7.ram_enabled) mmc_getinfo()->sram[address & 0x1fff] = value;
        return;
    }
    const unsigned port = address & 0xf010;
    if ((address & 0xf000) == 0x9000) {
        switch (address & 0xf030) {
        case 0x9000: mmc_bankrom(8, 0xc000, value & 0x7f); break;
        case 0x9010: OPLL_writeIO(opll, 0, value); break;
        case 0x9030:
            flush_register_time();
            OPLL_writeIO(opll, 1, value);
            ++vrc7.register_writes;
            break;
        }
        return;
    }
    if (port == 0x8000 || port == 0x8010) {
        mmc_bankrom(8, port == 0x8000 ? 0x8000 : 0xa000, value & 0x7f);
    } else if (port >= 0xa000 && port <= 0xd010) {
        const unsigned page = 2 * ((port >> 12) - 0xa) + ((port >> 4) & 1);
        const unsigned bank = value & 7;
        // This cartridge maps its 8 KiB of CHR-RAM in 1 KiB pages.
        ppu_setpage(1, page, mmc_getinfo()->vram + bank * 0x400 - page * 0x400);
    } else if (port == 0xe000) {
        static const uint8_t mirror[][4] = {{0, 1, 0, 1}, {0, 0, 1, 1}, {0, 0, 0, 0}, {1, 1, 1, 1}};
        const uint8_t *pages = mirror[value & 3];
        ppu_mirror(pages[0], pages[1], pages[2], pages[3]);
        flush_register_time();
        vrc7.muted = (value & 0x40) != 0;
        vrc7.ram_enabled = (value & 0x80) != 0;
    } else {
        fc_vrc7_clock_irq();
        switch (port) {
        case 0xe010:
            vrc7.irq_latch = value;
            break;
        case 0xf000:
            vrc7.irq_after_ack = (value & 1) != 0;
            vrc7.irq_enabled = (value & 2) != 0;
            vrc7.irq_cpu_mode = (value & 4) != 0;
            if (vrc7.irq_enabled) {
                vrc7.irq_counter = vrc7.irq_latch;
                vrc7.irq_prescaler = 0;
            }
            break;
        case 0xf010:
            vrc7.irq_enabled = vrc7.irq_after_ack;
            break;
        }
    }
}

static uint8 vrc7_read_ram(uint32 address)
{
    return vrc7.ram_enabled ? mmc_getinfo()->sram[address & 0x1fff] : 0xff;
}

static void vrc7_init(void)
{
    // The tested iNES translation uses WRAM in its reset trampoline before programming $E000.
    vrc7 = (__typeof__(vrc7)){.ram_enabled = true};
    vrc7.irq_cycles = nes6502_getcycles(false);
    // mmc_reset() has already mapped the first and last 16 KiB banks.
}

static map_memread vrc7_reads[] = {{0x6000, 0x7fff, vrc7_read_ram}, {-1, -1, NULL}};
static map_memwrite vrc7_writes[] = {{0x6000, 0xffff, vrc7_write}, {-1, -1, NULL}};
static apuext_t vrc7_audio = {.reset = vrc7_reset_sound, .process = vrc7_sample};
mapintf_t map85_intf = {
    .number = 85, .name = "Konami VRC7", .init = vrc7_init,
    .mem_read = vrc7_reads, .mem_write = vrc7_writes, .sound_ext = &vrc7_audio,
};
