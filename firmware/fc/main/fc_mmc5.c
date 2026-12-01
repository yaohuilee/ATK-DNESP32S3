#include "fc_mappers.h"

#include <string.h>
#include <nes.h>
#include <nes_mmc.h>
#include "mmc5_snd.h"

enum { PRG_PAGE = 8192, EXTRA_PRG_RAM = 7 * PRG_PAGE };
extern void *_my_malloc(int size);
extern mmc5_t *mmc5;
extern int32 *mmc5_decay_lut;
extern int *mmc5_vbl_lut;

static apuext_t mmc5_audio;
static const uint8_t prg_register_for_slot[4][4] = {
    {4, 4, 4, 4}, {2, 2, 4, 4}, {2, 2, 3, 4}, {1, 2, 3, 4},
};
typedef struct {
    rominfo_t *cart;
    uint8_t *exram, *fill, *prg_ram;
    uint8_t prg[5], prg_mode, protect_a, protect_b;
    uint16_t chr[12];
    uint8_t chr_mode, chr_high, exram_mode;
    uint8_t fill_tile, fill_color, multiplier[2], irq_line;
    bool last_chr_bg, irq_enabled, irq_pending, in_frame, ready;
    int chr_set;
    unsigned split_writes;
} mmc5_mapper_t;
static mmc5_mapper_t mapper;

typedef struct {
    mmc5_mapper_t registers;
    mmc5_t audio;
} mmc5_snapshot_t;

static void prg_bank(unsigned slot, unsigned reg, bool rom)
{
    const unsigned address = 0x6000 + slot * PRG_PAGE;
    if (rom) {
        mmc_bankrom(8, address, reg & 0x7f);
    } else {
        const unsigned bank = reg & 7;
        uint8_t *ram = bank && mapper.prg_ram ? mapper.prg_ram + (bank - 1) * PRG_PAGE : mapper.cart->sram;
        nes_cpu->mem_page[address >> 12] = ram;
        nes_cpu->mem_page[(address >> 12) + 1] = ram + 0x1000;
    }
}

static void sync_prg(void)
{
    static const uint8_t alignment[4][4] = {
        {3, 3, 3, 3}, {1, 1, 1, 1}, {1, 1, 0, 0}, {0, 0, 0, 0},
    };
    prg_bank(0, mapper.prg[0], false);
    for (unsigned slot = 0; slot < 4; ++slot) {
        const unsigned reg = prg_register_for_slot[mapper.prg_mode][slot];
        const unsigned mask = alignment[mapper.prg_mode][slot];
        const unsigned val = mapper.prg[reg];
        prg_bank(slot + 1, (val & ~mask) | (slot & mask), reg == 4 || (val & 0x80));
    }
}

static void sync_chr(bool bg)
{
    if (mapper.chr_set == (int)bg) return;
    mapper.chr_set = bg;
    const unsigned size = 8 >> mapper.chr_mode;
    for (unsigned slot = 0; slot < 8; slot += size) {
        const unsigned end = slot + size - 1;
        const unsigned reg = bg ? 8 + (end & 3) : end;
        mmc_bankvrom(size, slot * 0x400, mapper.chr[reg]);
    }
}

bool fc_mmc5_bg_begin(unsigned sprite_height)
{
    if (!mapper.ready) return false;
    sync_chr(sprite_height == 16 || mapper.last_chr_bg);
    return mapper.exram_mode == 1;
}

void fc_mmc5_sprite_begin(unsigned sprite_height)
{
    if (mapper.ready) sync_chr(sprite_height != 16 && mapper.last_chr_bg);
}

const uint8_t *fc_mmc5_bg_tile(unsigned nametable_address, unsigned tile, unsigned row,
                               uint8_t *palette_offset)
{
    const unsigned attribute = mapper.exram[nametable_address & 0x3ff];
    const unsigned bank = ((mapper.chr_high << 6) | (attribute & 63)) % (mapper.cart->vrom_banks * 2);
    *palette_offset = (attribute >> 6) * 4;
    return mapper.cart->vrom + bank * 4096 + tile * 16 + row;
}

static void update_fill(void)
{
    memset(mapper.fill, mapper.fill_tile, 0x3c0);
    memset(mapper.fill + 0x3c0, mapper.fill_color * 0x55, 0x40);
}

static void acknowledge_irq(void)
{
    if (mapper.irq_pending && mapper.irq_enabled) nes_cpu->int_pending = 0;
    mapper.irq_pending = false;
}

static void mmc5_write(uint32 address, uint8 value)
{
    if (address >= 0x6000) {
        const unsigned slot = (address - 0x6000) / PRG_PAGE;
        const unsigned reg = slot ? prg_register_for_slot[mapper.prg_mode][slot - 1] : 0;
        if (mapper.protect_a == 2 && mapper.protect_b == 1 && reg != 4 &&
                (!slot || !(mapper.prg[reg] & 0x80))) {
            nes_cpu->mem_page[address >> 12][address & 0xfff] = value;
        }
    } else if (address >= 0x5c00) {
        if (mapper.exram_mode != 3) {
            mapper.exram[address & 0x3ff] = mapper.exram_mode == 2 || mapper.in_frame ? value : 0;
        }
    } else if (address >= 0x5113 && address <= 0x5117) {
        mapper.prg[address - 0x5113] = value;
        sync_prg();
    } else if (address >= 0x5120 && address <= 0x512b) {
        mapper.chr[address - 0x5120] = value | (mapper.chr_high << 8);
        mapper.last_chr_bg = address >= 0x5128;
        mapper.chr_set = -1;
        sync_chr(mapper.last_chr_bg);
    } else {
        switch (address) {
        case 0x5100: mapper.prg_mode = value & 3; sync_prg(); break;
        case 0x5101: mapper.chr_mode = value & 3; mapper.chr_set = -1; sync_chr(mapper.last_chr_bg); break;
        case 0x5102: mapper.protect_a = value & 3; break;
        case 0x5103: mapper.protect_b = value & 3; break;
        case 0x5104: mapper.exram_mode = value & 3; break;
        case 0x5105: ppu_mirror(value & 3, (value >> 2) & 3, (value >> 4) & 3, value >> 6); break;
        case 0x5106: mapper.fill_tile = value; update_fill(); break;
        case 0x5107: mapper.fill_color = value & 3; update_fill(); break;
        case 0x5130: mapper.chr_high = value & 3; break;
        case 0x5200: mapper.split_writes += (value & 0x80) != 0; break;
        case 0x5203: acknowledge_irq(); mapper.irq_line = value; break;
        case 0x5204:
            acknowledge_irq();
            mapper.irq_enabled = (value & 0x80) != 0;
            break;
        case 0x5205: mapper.multiplier[0] = value; break;
        case 0x5206: mapper.multiplier[1] = value; break;
        }
    }
}

static uint8 mmc5_read(uint32 address)
{
    if (address >= 0x5c00) return mapper.exram_mode >= 2 ? mapper.exram[address & 0x3ff] : 0xff;
    if (address == 0x5204) {
        const uint8_t status = (mapper.in_frame ? 0x40 : 0) | (mapper.irq_pending ? 0x80 : 0);
        acknowledge_irq();
        return status;
    }
    const unsigned result = mapper.multiplier[0] * mapper.multiplier[1];
    return address == 0x5205 ? result & 0xff : result >> 8;
}

static void mmc5_scanline(int vblank)
{
    const int line = nes_getcontextptr()->scanline;
    mapper.in_frame = !vblank && line < 240 && ppu_enabled();
    if (!mapper.in_frame || line == 0) {
        acknowledge_irq();
    } else if (line == mapper.irq_line) {
        mapper.irq_pending = true;
        if (mapper.irq_enabled) nes_irq();
    }
}

static void mmc5_init(void)
{
    uint8_t *ram = mapper.ready ? mapper.prg_ram : _my_malloc(EXTRA_PRG_RAM);
    mapper = (__typeof__(mapper)){.cart = mmc_getinfo(), .prg_mode = 3, .chr_set = -1};
    mapper.prg_ram = ram;
    ppu_mirror(0, 1, 2, 3);
    mapper.exram = ppu_getpage(10) + 0x2800;
    mapper.fill = ppu_getpage(11) + 0x2c00;
    memset(mapper.exram, 0, 0x400);
    update_fill();
    ppu_mirror(0, 0, 0, 0);
    memset(mapper.prg + 1, 0xff, 4);
    sync_prg();
    sync_chr(false);
    mapper.ready = mapper.prg_ram != NULL;
}

void fc_mmc5_deactivate(void)
{
    mapper.ready = false;
}

bool fc_mmc5_ready(void)
{
    return mapper.ready;
}

uint8_t *fc_mmc5_extra_ram(size_t *size)
{
    *size = EXTRA_PRG_RAM;
    return mapper.prg_ram;
}

size_t fc_mmc5_state_size(void)
{
    return sizeof(mmc5_snapshot_t);
}

void fc_mmc5_save_state(void *buffer)
{
    mmc5_snapshot_t *state = buffer;
    state->registers = mapper;
    state->registers.cart = NULL;
    state->registers.exram = NULL;
    state->registers.fill = NULL;
    state->registers.prg_ram = NULL;
    state->audio = *mmc5;
}

bool fc_mmc5_load_state(const void *buffer, bool apply)
{
    const mmc5_snapshot_t *state = buffer;
    if (!mapper.ready || !state->registers.ready || state->registers.prg_mode > 3 ||
            state->registers.chr_mode > 3 || state->registers.exram_mode > 3 ||
            state->registers.chr_high > 3) return false;
    if (apply) {
        mmc5_mapper_t next = state->registers;
        next.cart = mapper.cart;
        next.exram = mapper.exram;
        next.fill = mapper.fill;
        next.prg_ram = mapper.prg_ram;
        mapper = next;
        *mmc5 = state->audio;
    }
    return true;
}

unsigned fc_mmc5_split_writes(void)
{
    return mapper.split_writes;
}

static void audio_write(uint32 address, uint8 value)
{
    mmc5_ext.mem_write[0].write_func(address, value);
}

void fc_mmc5_prepare_audio(void)
{
    static mmc5_t sound_state;
    static int32 decay[16];
    static int length[32];
    memset(&sound_state, 0, sizeof(sound_state));
    mmc5 = &sound_state;
    mmc5_decay_lut = decay;
    mmc5_vbl_lut = length;
    // The upstream audio handler also claims two PRG registers and the multiplier.
    // Leave those ranges to the mapper.
    static apu_memwrite audio_writes[] = {{0x5000, 0x5015, audio_write}, {-1, -1, NULL}};
    mmc5_audio = mmc5_ext;
    mmc5_audio.mem_read = NULL;
    mmc5_audio.mem_write = audio_writes;
}

static map_memread mmc5_reads[] = {
    {0x5204, 0x5206, mmc5_read}, {0x5c00, 0x5fff, mmc5_read}, {-1, -1, NULL},
};
static map_memwrite mmc5_writes[] = {{0x5100, 0xffff, mmc5_write}, {-1, -1, NULL}};
mapintf_t map5_intf = {
    .number = 5, .name = "MMC5", .init = mmc5_init, .hblank = mmc5_scanline,
    .mem_read = mmc5_reads, .mem_write = mmc5_writes, .sound_ext = &mmc5_audio,
};
