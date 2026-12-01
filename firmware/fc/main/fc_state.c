#include "fc_state.h"
#include "display.h"
#include "fc_mappers.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <nes.h>
#include <vid_drv.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "nvs.h"
#include "nvs_flash.h"

enum {
    STATE_MAGIC = 0x31534346, STATE_VERSION = 1,
    CPU_RAM_BYTES = 2048, SRAM_BYTES = 8192, CHR_RAM_BYTES = 8192,
    CPU_PAGE_BYTES = 4096, PPU_PAGE_BYTES = 1024,
};
enum { PAGE_PRG = 1, PAGE_SRAM, PAGE_EXTRA };

typedef struct {
    uint32_t type, offset;
} page_ref_t;

typedef struct {
    uint32_t magic, version, size, rom_size, rom_crc, mapper, checksum;
    nes6502_context cpu;
    ppu_t ppu;
    apu_t apu;
    page_ref_t cpu_pages[10];
    uint32_t chr_pages[8], nametables[4];
    int input[4], mmc3[7], noise;
    int32_t filter;
    int scanline, fiq_cycles;
    float scanline_cycles;
    uint8_t fiq_state, fiq_occurred;
    uint8_t cpu_ram[CPU_RAM_BYTES], sram[SRAM_BYTES], chr_ram[CHR_RAM_BYTES];
    uint8_t frame[FC_NES_WIDTH * FC_HEIGHT];
} state_t;

static const char *const TAG = "FC_STATE";
static nvs_handle_t storage;

esp_err_t fc_states_init(void)
{
    const char *partition = "fc_states";
    esp_err_t err = nvs_flash_init_partition(partition);
    if (err == ESP_OK) err = nvs_open_from_partition(partition, "frame_v1", NVS_READWRITE, &storage);
    return err;
}

bool fc_state_supported(unsigned mapper)
{
    return storage && (mapper == 0 || mapper == 2 || mapper == 3 || mapper == 4 || mapper == 5 || mapper == 85);
}

static size_t state_size(unsigned mapper)
{
    size_t size = sizeof(state_t);
    if (mapper == 5) {
        size_t extra_size;
        fc_mmc5_extra_ram(&extra_size);
        size += fc_mmc5_state_size() + extra_size;
    }
    if (mapper == 85) size += fc_vrc7_state_size();
    return size;
}

static void make_key(const fc_rom_info_t *rom, char key[16])
{
    snprintf(key, 16, "%08" PRIx32 "%06" PRIx32, rom->crc32, rom->size);
}

static bool page_offset(uintptr_t address, const uint8_t *base, size_t size, size_t page, uint32_t *offset)
{
    const uintptr_t start = (uintptr_t)base;
    if (!base || size < page || address < start || address - start > size - page ||
        (address - start) % page != 0) return false;
    *offset = address - start;
    return true;
}

static bool capture_pages(state_t *state, const rominfo_t *cart)
{
    size_t extra_size = 0;
    const uint8_t *extra = state->mapper == 5 ? fc_mmc5_extra_ram(&extra_size) : NULL;
    for (unsigned i = 6; i < 16; ++i) {
        const uintptr_t address = (uintptr_t)nes_cpu->mem_page[i];
        page_ref_t *ref = &state->cpu_pages[i - 6];
        if (page_offset(address, cart->rom, cart->rom_banks * 16384U, CPU_PAGE_BYTES, &ref->offset)) {
            ref->type = PAGE_PRG;
        } else if (page_offset(address, cart->sram, SRAM_BYTES, CPU_PAGE_BYTES, &ref->offset)) {
            ref->type = PAGE_SRAM;
        } else if (page_offset(address, extra, extra_size, CPU_PAGE_BYTES, &ref->offset)) {
            ref->type = PAGE_EXTRA;
        } else {
            return false;
        }
    }
    const uint8_t *chr = cart->vrom_banks ? cart->vrom : cart->vram;
    const size_t chr_size = cart->vrom_banks ? cart->vrom_banks * 8192U : CHR_RAM_BYTES;
    for (unsigned page = 0; page < 8; ++page) {
        if (!page_offset((uintptr_t)ppu_getpage(page) + page * PPU_PAGE_BYTES,
                         chr, chr_size, PPU_PAGE_BYTES, &state->chr_pages[page])) return false;
    }
    for (unsigned page = 0; page < 4; ++page) {
        const uintptr_t address = (uintptr_t)state->ppu.page[8 + page] + 0x2000 + page * PPU_PAGE_BYTES;
        if (!page_offset(address, state->ppu.nametab, sizeof(state->ppu.nametab), PPU_PAGE_BYTES,
                         &state->nametables[page])) return false;
    }
    return true;
}

static bool capture(state_t *state)
{
    const rominfo_t *cart = nes_context->rominfo;
    state->cpu = *nes_cpu;
    ppu_getcontext(&state->ppu);
    apu_getcontext(&state->apu);
    if (!capture_pages(state, cart)) return false;
    memset(state->cpu.mem_page, 0, sizeof(state->cpu.mem_page));
    state->cpu.read_handler = NULL;
    state->cpu.write_handler = NULL;
    memset(state->ppu.page, 0, sizeof(state->ppu.page));
    state->ppu.latchfunc = NULL;
    state->ppu.vromswitch = NULL;
    state->apu.buffer = NULL;
    state->apu.process = NULL;
    state->apu.irq_callback = NULL;
    state->apu.irqclear_callback = NULL;
    state->apu.ext = NULL;
    fc_apu_state(&state->noise, &state->filter, false);
    fc_input_state(state->input, false);
    if (state->mapper == 4) fc_mmc3_state(state->mmc3, false);
    state->fiq_state = nes_context->fiq_state;
    state->fiq_occurred = nes_context->fiq_occurred;
    state->fiq_cycles = nes_context->fiq_cycles;
    state->scanline = nes_context->scanline;
    state->scanline_cycles = nes_context->scanline_cycles;
    memcpy(state->cpu_ram, nes_cpu->mem_page[0], sizeof(state->cpu_ram));
    memcpy(state->sram, cart->sram, sizeof(state->sram));
    if (cart->vram) memcpy(state->chr_ram, cart->vram, sizeof(state->chr_ram));
    uint8_t *extension = (uint8_t *)(state + 1);
    if (state->mapper == 5) {
        size_t extra_size;
        const uint8_t *extra = fc_mmc5_extra_ram(&extra_size);
        fc_mmc5_save_state(extension);
        memcpy(extension + fc_mmc5_state_size(), extra, extra_size);
    } else if (state->mapper == 85 && !fc_vrc7_save_state(extension)) {
        return false;
    }
    for (unsigned row = 0; row < FC_HEIGHT; ++row) {
        memcpy(state->frame + row * FC_NES_WIDTH, nes_context->vidbuf->line[row], FC_NES_WIDTH);
    }
    return true;
}

static bool valid_offset(uint32_t offset, size_t size, size_t page)
{
    return size >= page && offset <= size - page && offset % page == 0;
}

static bool bind_pages(state_t *state, const rominfo_t *cart)
{
    size_t extra_size = 0;
    uint8_t *extra = state->mapper == 5 ? fc_mmc5_extra_ram(&extra_size) : NULL;
    memcpy(state->cpu.mem_page, nes_cpu->mem_page, sizeof(state->cpu.mem_page));
    for (unsigned i = 6; i < 16; ++i) {
        const page_ref_t ref = state->cpu_pages[i - 6];
        if (ref.type == PAGE_PRG && valid_offset(ref.offset, cart->rom_banks * 16384U, CPU_PAGE_BYTES)) {
            state->cpu.mem_page[i] = cart->rom + ref.offset;
        } else if (ref.type == PAGE_SRAM && valid_offset(ref.offset, SRAM_BYTES, CPU_PAGE_BYTES)) {
            state->cpu.mem_page[i] = cart->sram + ref.offset;
        } else if (ref.type == PAGE_EXTRA && extra && valid_offset(ref.offset, extra_size, CPU_PAGE_BYTES)) {
            state->cpu.mem_page[i] = extra + ref.offset;
        } else {
            return false;
        }
    }
    uint8_t *chr = cart->vrom_banks ? cart->vrom : cart->vram;
    const size_t chr_size = cart->vrom_banks ? cart->vrom_banks * 8192U : CHR_RAM_BYTES;
    for (unsigned page = 0; page < 8; ++page) {
        if (!valid_offset(state->chr_pages[page], chr_size, PPU_PAGE_BYTES)) return false;
        state->ppu.page[page] = (uint8_t *)((uintptr_t)chr + state->chr_pages[page] - page * PPU_PAGE_BYTES);
    }
    for (unsigned page = 0; page < 4; ++page) {
        if (!valid_offset(state->nametables[page], sizeof(state->ppu.nametab), PPU_PAGE_BYTES)) return false;
        state->ppu.page[page + 8] = (uint8_t *)((uintptr_t)state->ppu.nametab + state->nametables[page]
                                             - 0x2000 - page * PPU_PAGE_BYTES);
    }
    return true;
}

static bool validate_extension(const state_t *state)
{
    const void *extension = state + 1;
    if (state->mapper == 5) return fc_mmc5_load_state(extension, false);
    if (state->mapper == 85) return fc_vrc7_load_state(extension, false);
    return true;
}

static void restore(state_t *state)
{
    rominfo_t *cart = nes_context->rominfo;
    state->cpu.read_handler = nes_cpu->read_handler;
    state->cpu.write_handler = nes_cpu->write_handler;
    state->apu.process = nes_context->apu->process;
    state->apu.irq_callback = nes_context->apu->irq_callback;
    state->apu.irqclear_callback = nes_context->apu->irqclear_callback;
    state->apu.ext = nes_context->apu->ext;
    memcpy(nes_cpu->mem_page[0], state->cpu_ram, sizeof(state->cpu_ram));
    memcpy(cart->sram, state->sram, sizeof(state->sram));
    if (cart->vram) memcpy(cart->vram, state->chr_ram, sizeof(state->chr_ram));
    nes6502_setcontext(&state->cpu);
    ppu_setcontext(&state->ppu);
    *nes_context->apu = state->apu;
    fc_apu_state(&state->noise, &state->filter, true);
    fc_input_state(state->input, true);
    if (state->mapper == 4) fc_mmc3_state(state->mmc3, true);
    const uint8_t *extension = (const uint8_t *)(state + 1);
    if (state->mapper == 5) {
        size_t extra_size;
        uint8_t *extra = fc_mmc5_extra_ram(&extra_size);
        memcpy(extra, extension + fc_mmc5_state_size(), extra_size);
        fc_mmc5_load_state(extension, true);
    } else if (state->mapper == 85) {
        fc_vrc7_load_state(extension, true);
    }
    nes_context->fiq_state = state->fiq_state;
    nes_context->fiq_occurred = state->fiq_occurred;
    nes_context->fiq_cycles = state->fiq_cycles;
    nes_context->scanline = state->scanline;
    nes_context->scanline_cycles = state->scanline_cycles;
    vid_setpalette(state->ppu.curpal);
    for (unsigned row = 0; row < FC_HEIGHT; ++row) {
        memcpy(nes_context->vidbuf->line[row], state->frame + row * FC_NES_WIDTH, FC_NES_WIDTH);
    }
}

static uint32_t checksum(const state_t *state)
{
    return esp_rom_crc32_le(0, (const uint8_t *)&state->cpu, state->size - offsetof(state_t, cpu));
}

esp_err_t fc_state_save(const fc_rom_info_t *rom)
{
    if (!fc_state_supported(rom->mapper)) return ESP_ERR_NOT_SUPPORTED;
    const size_t size = state_size(rom->mapper);
    state_t *state = heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!state) return ESP_ERR_NO_MEM;
    state->magic = STATE_MAGIC;
    state->version = STATE_VERSION;
    state->size = size;
    state->rom_size = rom->size;
    state->rom_crc = rom->crc32;
    state->mapper = rom->mapper;
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (capture(state)) {
        char key[16];
        make_key(rom, key);
        state->checksum = checksum(state);
        err = nvs_set_blob(storage, key, state, size);
        if (err == ESP_OK) err = nvs_commit(storage);
        if (err == ESP_OK) ESP_LOGI(TAG, "Saved state game=%s bytes=%u crc=%08" PRIx32,
                                   rom->id, (unsigned)size, state->checksum);
    }
    heap_caps_free(state);
    return err;
}

static esp_err_t read_state(const fc_rom_info_t *rom, state_t **result)
{
    if (!fc_state_supported(rom->mapper)) return ESP_ERR_NOT_SUPPORTED;
    const size_t expected_size = state_size(rom->mapper);
    char key[16];
    make_key(rom, key);
    size_t size;
    esp_err_t err = nvs_get_blob(storage, key, NULL, &size);
    if (err != ESP_OK) return err;
    if (size < offsetof(state_t, cpu)) return ESP_ERR_INVALID_RESPONSE;
    state_t *state = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!state) return ESP_ERR_NO_MEM;
    err = nvs_get_blob(storage, key, state, &size);
    if (err == ESP_OK) {
        if (size < offsetof(state_t, cpu) || state->size != size || state->magic != STATE_MAGIC ||
                state->rom_size != rom->size || state->rom_crc != rom->crc32 || state->mapper != rom->mapper) {
            err = ESP_ERR_INVALID_RESPONSE;
        } else if (state->version != STATE_VERSION) {
            err = ESP_ERR_INVALID_VERSION;
        } else if (size != expected_size) {
            err = ESP_ERR_INVALID_RESPONSE;
        } else if (state->checksum != checksum(state)) {
            err = ESP_ERR_INVALID_CRC;
        } else if (!bind_pages(state, nes_context->rominfo) || !validate_extension(state)) {
            err = ESP_ERR_INVALID_STATE;
        }
    }
    if (err == ESP_OK) *result = state;
    else heap_caps_free(state);
    return err;
}

fc_slot_t fc_state_slot(const fc_rom_info_t *rom)
{
    state_t *state = NULL;
    const esp_err_t err = read_state(rom, &state);
    heap_caps_free(state);
    switch (err) {
    case ESP_OK: return FC_SLOT_READY;
    case ESP_ERR_NVS_NOT_FOUND: return FC_SLOT_EMPTY;
    case ESP_ERR_INVALID_VERSION: return FC_SLOT_OLD;
    case ESP_ERR_INVALID_RESPONSE:
    case ESP_ERR_INVALID_CRC:
    case ESP_ERR_INVALID_STATE:
    case ESP_ERR_NVS_TYPE_MISMATCH: return FC_SLOT_DAMAGED;
    default: return FC_SLOT_UNKNOWN;
    }
}

esp_err_t fc_state_load(const fc_rom_info_t *rom)
{
    state_t *state = NULL;
    const esp_err_t err = read_state(rom, &state);
    if (err == ESP_OK) {
        restore(state);
        ESP_LOGI(TAG, "Loaded state game=%s bytes=%u crc=%08" PRIx32, rom->id, state->size, state->checksum);
        heap_caps_free(state);
    }
    return err;
}

esp_err_t fc_state_delete(const fc_rom_info_t *rom)
{
    if (!fc_state_supported(rom->mapper)) return ESP_ERR_NOT_SUPPORTED;
    char key[16];
    make_key(rom, key);
    esp_err_t err = nvs_erase_key(storage, key);
    if (err == ESP_OK) err = nvs_commit(storage);
    if (err == ESP_OK) ESP_LOGI(TAG, "Deleted state game=%s", rom->id);
    return err;
}
