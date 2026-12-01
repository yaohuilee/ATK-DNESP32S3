#include "fc_game.h"
#include "display.h"
#include "fc_mappers.h"
#include "fc_roms.h"
#include "fc_saves.h"
#include "fc_state.h"
#include "headphones.h"
#include "keyboard.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nes.h"
#include "nes_pal.h"
#include "nesinput.h"
#include "nvs.h"
#include "osd.h"
#include "vid_drv.h"

enum {
    GAME_WIDTH = NES_SCREEN_WIDTH, GAME_HEIGHT = NES_VISIBLE_HEIGHT,
    FRAME_BYTES = FC_WIDTH * FC_HEIGHT * sizeof(uint16_t),
    GAME_RATE = FC_PCM_RATE, FRAME_SAMPLES = GAME_RATE / NES_REFRESH_RATE,
    FRAME_SLOTS = 3, ALL_SLOTS = (1U << FRAME_SLOTS) - 1,
    POOL_BYTES = 576 * 1024, REPORT_US = 2000000,
    LONG_LCD_GAP_US = 25000,
};
_Static_assert(GAME_RATE == NES_REFRESH_RATE * FC_PCM_SAMPLES, "PCM block must match the emulated frame");
_Static_assert(GAME_HEIGHT == NES_SCREEN_HEIGHT, "Display all PPU scanlines");
_Static_assert((int)GAME_WIDTH == (int)FC_NES_WIDTH, "LCD index stride must match the NES");
_Static_assert(GAME_WIDTH % 8 == 0 && GAME_WIDTH * 5 == FC_WIDTH * 4 &&
               (int)GAME_HEIGHT == (int)FC_HEIGHT, "Support 5:4 horizontal scaling only");
_Static_assert((int)PAD_A == INP_PAD_A && (int)PAD_B == INP_PAD_B &&
    (int)PAD_START == INP_PAD_START && (int)PAD_SELECT == INP_PAD_SELECT &&
    (int)PAD_UP == INP_PAD_UP && (int)PAD_DOWN == INP_PAD_DOWN &&
    (int)PAD_LEFT == INP_PAD_LEFT && (int)PAD_RIGHT == INP_PAD_RIGHT, "NES controller bit mapping mismatch");

extern void nes6502_release_memory(void);
extern void ppu_release_memory(void);
void fc_core_step(bool draw);
void fc_core_begin(void);
extern int32 *decay_lut;
extern int *vbl_lut, *trilength_lut;
extern mapintf_t map0_intf, map2_intf, map3_intf, map4_intf, map5_intf, map85_intf;
const mapintf_t *mappers[] = {&map0_intf, &map2_intf, &map3_intf, &map4_intf, &map5_intf, &map85_intf, NULL};
nes_t *nes_context;
bool forceConsoleReset;

static const char *const TAG = "FC_GAME";
static TaskHandle_t worker, display_worker;
static SemaphoreHandle_t pause_frame_lock;
static atomic_uint request, test_pulse, lcd_count, lcd_us, lcd_errors, ready_slot, free_slots;
static atomic_uint lcd_max_gap_us, lcd_long_gaps;
static atomic_bool running, failed, save_failed, suppress_enter, pause_request, paused, reset_request;
static atomic_uint lcd_epoch;
enum { EXIT_KEEP = 1, EXIT_WRITE, EXIT_DISCARD };
static atomic_uint state_operation, state_notice, state_slot, exit_action;
static atomic_bool state_supported, cartridge_choice;
static unsigned generation;
static nes6502_context cpu_work;
static struct {
    uint8_t *pool, *rom, *internal_bitmap, *internal_cpu_ram;
    uint16_t *frames[FRAME_SLOTS];
    uint16_t frame_colors[FRAME_SLOTS][256];
    bool indexed_frames, save_available, save_protected;
    int writing_slot;
    size_t used;
    void (*apu)(void *, int);
    nesinput_t pad;
    uint16_t palette_rgb565[256], palette[256];
    unsigned palette_level;
    uint32_t pcm_guard_head;
    int16_t pcm[FRAME_SAMPLES];
    uint32_t pcm_guard_tail;
    unsigned session, rendered, queued, emulated, samples, nonzero, peak, errors, missed, chord;
    unsigned skipped_draws, dropped_busy, dropped_replaced;
    unsigned previous_pad, hit_mask, released;
    unsigned resume_blocked;
    unsigned conversion_us, core_us, apu_us;
} game;

void *_my_malloc(int size)
{
    const size_t aligned = ((size_t)size + 15) & ~(size_t)15;
    if (size <= 0 || aligned > POOL_BYTES - game.used) return NULL;
    void *result = game.pool + game.used;
    game.used += aligned;
    return result;
}

uint8_t *osd_render_buffer(size_t size)
{
    if (game.indexed_frames) {
        game.internal_bitmap = heap_caps_calloc(1, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (game.internal_bitmap) return game.internal_bitmap;
    }
    return size <= INT_MAX ? _my_malloc((int)size) : NULL;
}

char *osd_getromdata(void)
{
    return (char *)game.rom;
}

void osd_getsoundinfo(sndinfo_t *info)
{
    info->sample_rate = GAME_RATE;
    info->bps = 16;
}

void osd_setsound(void (*process)(void *, int))
{
    game.apu = process;
}

void load_sram(char *filename, nes_t *machine)
{
    (void)filename;
    (void)machine;
}

void osd_getinput(void)
{
    // The worker snapshots held keys once for every emulated frame.
}

void vid_setpalette(rgb_t *colors)
{
    for (unsigned i = 0; i < 256; ++i) {
        game.palette_rgb565[i] = ((colors[i].r & 0xf8) << 8) | ((colors[i].g & 0xfc) << 3) | (colors[i].b >> 3);
    }
    game.palette_level = 0;
}

void vid_blit(bitmap_t *bitmap, int x, int y, int dest_x, int dest_y, int width, int height)
{
    (void)dest_x;
    (void)dest_y;
    if (width != GAME_WIDTH || height != GAME_HEIGHT) return;
    ++game.rendered;
    unsigned available = atomic_load(&free_slots);
    unsigned bit;
    do {
        if (!available) {
            ++game.dropped_busy;
            return;
        }
        bit = available & (0U - available);
    } while (!atomic_compare_exchange_weak(&free_slots, &available, available & ~bit));
    game.writing_slot = __builtin_ctz(bit);
    const int64_t start = esp_timer_get_time();
    const unsigned level = display_brightness_level();
    if (game.palette_level != level) {
        for (unsigned i = 0; i < 256; ++i) {
            game.palette[i] = __builtin_bswap16(display_dim_rgb565(game.palette_rgb565[i], level));
        }
        game.palette_level = level;
    }
    uint16_t *frame = game.frames[game.writing_slot];
    if (game.indexed_frames) {
        memcpy(game.frame_colors[game.writing_slot], game.palette, sizeof(game.palette));
        uint8_t *target = (uint8_t *)frame;
        for (int row = 0; row < height; ++row) {
            memcpy(target + row * GAME_WIDTH, bitmap->line[y + row] + x, GAME_WIDTH);
        }
    } else {
        for (int row = 0; row < height; ++row) {
            display_expand_nes_row((uint32_t *)(frame + row * FC_WIDTH), bitmap->line[y + row] + x, game.palette);
        }
    }
    game.conversion_us += (unsigned)(esp_timer_get_time() - start);
}

void vid_flush(void)
{
    if (game.writing_slot < 0) return;
    const unsigned published = (unsigned)game.writing_slot;
    game.writing_slot = -1;
    const unsigned replaced = atomic_exchange(&ready_slot, published + 1);
    if (replaced) {
        ++game.dropped_replaced;
        atomic_fetch_or(&free_slots, 1U << (replaced - 1));
    }
    ++game.queued;
    xTaskNotifyGive(display_worker);
}

static void render_worker(void *arg)
{
    (void)arg;
    unsigned last_session = 0, last_epoch = 0;
    int64_t last_complete = 0;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        unsigned pending;
        while ((pending = atomic_exchange(&ready_slot, 0))) {
            const unsigned slot = pending - 1;
            const unsigned session = game.session;
            if (atomic_load(&request) == session) {
                const int64_t start = esp_timer_get_time();
                const esp_err_t result = game.indexed_frames ?
                    display_indexed_frame((const uint8_t *)game.frames[slot], game.frame_colors[slot]) :
                    display_frame(game.frames[slot]);
                const int64_t complete = esp_timer_get_time();
                atomic_fetch_add(&lcd_us, (unsigned)(complete - start));
                if (result == ESP_OK) {
                    const unsigned epoch = atomic_load(&lcd_epoch);
                    if (last_session == session && last_epoch == epoch) {
                        const unsigned gap = (unsigned)(complete - last_complete);
                        if (gap > atomic_load(&lcd_max_gap_us)) atomic_store(&lcd_max_gap_us, gap);
                        if (gap > LONG_LCD_GAP_US) atomic_fetch_add(&lcd_long_gaps, 1);
                    }
                    last_session = session;
                    last_epoch = epoch;
                    last_complete = complete;
                    atomic_fetch_add(&lcd_count, 1);
                } else if (atomic_fetch_add(&lcd_errors, 1) == 0) {
                    ESP_LOGE(TAG, "LCD frame failed: %s", esp_err_to_name(result));
                }
            }
            atomic_fetch_or(&free_slots, 1U << slot);
        }
    }
}

void do_audio_frame(void)
{
    if (!game.apu) return;
    const int64_t synth = esp_timer_get_time();
    game.apu(game.pcm, FRAME_SAMPLES);
    game.apu_us += (unsigned)(esp_timer_get_time() - synth);
    unsigned peak = 0, nonzero = 0;
    for (unsigned i = 0; i < FRAME_SAMPLES; ++i) {
        const unsigned level = abs(game.pcm[i]);
        if (level > peak) peak = level;
        nonzero += level != 0;
    }
    if (game.pcm_guard_head != 0x42e8a55a || game.pcm_guard_tail != 0x195ac377) {
        if (++game.errors == 1) ESP_LOGE(TAG, "PCM buffer guards corrupted");
        return;
    }
    game.samples += FRAME_SAMPLES;
    game.nonzero += nonzero;
    if (peak > game.peak) game.peak = peak;
    headphones_submit(game.pcm);
}

static void sample_input(void)
{
    unsigned held = keyboard_held() & 0xff;
    game.resume_blocked &= held;
    held &= ~game.resume_blocked;
    if (atomic_load(&suppress_enter)) {
        if (!(held & PAD_START)) atomic_store(&suppress_enter, false);
        held &= ~PAD_START;
    }
    unsigned pulse = atomic_load(&test_pulse);
    if ((pulse & 0xff) && atomic_compare_exchange_strong(&test_pulse, &pulse, pulse - 1)) {
        held |= pulse >> 8;
    }
    game.pad.data = held;
    game.hit_mask |= held;
    game.released |= game.previous_pad & ~held;
    const unsigned directions = PAD_UP | PAD_DOWN | PAD_LEFT | PAD_RIGHT;
    const unsigned actions = PAD_A | PAD_B;
    if ((held & directions) && (held & actions)) game.chord |= held;
    game.previous_pad = held;
}

static void tick(void *task)
{
    xTaskNotifyGive(task);
}

static bool prepare(unsigned index, const fc_rom_info_t *cartridge)
{
    if (cartridge->mapper == 5) fc_mmc5_prepare_audio();
    if (cartridge->mapper == 85 && !fc_vrc7_open()) return false;
    const size_t bytes = cartridge->size;
    game.rom = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!game.rom) return false;
    const esp_err_t rom_status = fc_rom_read(index, game.rom, bytes);
    if (rom_status != ESP_OK) {
        ESP_LOGE(TAG, "ROM partition read failed for %s: %s", cartridge->id, esp_err_to_name(rom_status));
        return false;
    }
    game.pool = heap_caps_calloc(1, POOL_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!game.pool) return false;
    ESP_LOGI(TAG, "ROM PSRAM load and CRC verified bytes=%u", (unsigned)bytes);
    game.indexed_frames = cartridge->mapper == 5 || cartridge->mapper == 85;
    const unsigned frame_size = game.indexed_frames ? GAME_WIDTH * GAME_HEIGHT : FRAME_BYTES;
    for (unsigned i = 0; i < FRAME_SLOTS; ++i) {
        game.frames[i] = _my_malloc(frame_size);
        if (!game.frames[i]) return false;
    }
    nes_palette = _my_malloc(256 * sizeof(*nes_palette));
    decay_lut = _my_malloc(16 * sizeof(*decay_lut));
    vbl_lut = _my_malloc(32 * sizeof(*vbl_lut));
    trilength_lut = _my_malloc(128 * sizeof(*trilength_lut));
    memset(&cpu_work, 0, sizeof(cpu_work));
    nes_cpu = &cpu_work;
    if (!nes_palette || !decay_lut || !vbl_lut || !trilength_lut) return false;
    game.pad = (nesinput_t){.type = INP_JOYPAD0};
    input_register(&game.pad);
    nes_context = nes_create();
    if (nes_context) {
        // Zero page and stack accesses are on the CPU interpreter's hot path.
        game.internal_cpu_ram = heap_caps_malloc(FC_CPU_RAM_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (game.internal_cpu_ram) nes_context->cpu->mem_page[0] = game.internal_cpu_ram;
    }
    // The upstream loader copies a full PATH_MAX-sized slot from the caller.
    static const char title[PATH_MAX + 1] = "game.nes";
    if (!nes_context || nes_insertcart(title, nes_context) != 0 ||
            (cartridge->mapper == 5 && !fc_mmc5_ready())) return false;

    if (cartridge->battery) {
        size_t extra_size = 0;
        uint8_t *extra = cartridge->mapper == 5 ? fc_mmc5_extra_ram(&extra_size) : NULL;
        rominfo_t *rom = nes_context->rominfo;
        const esp_err_t err = fc_save_open(cartridge, rom->sram, rom->sram_banks * 1024U, extra, extra_size);
        game.save_available = err == ESP_OK;
        if (!game.save_available) {
            atomic_store(&save_failed, true);
            ESP_LOGW(TAG, "Could not restore save for %s: %s", cartridge->id, esp_err_to_name(err));
        }
    }

    game.pcm_guard_head = 0x42e8a55a;
    game.pcm_guard_tail = 0x195ac377;
    ESP_LOGI(TAG, "start game=%s mapper=%u rom=%u source=%ux%u viewport=%ux%u sample_hz=%u audio=i2s pool=%u",
             cartridge->id, cartridge->mapper, (unsigned)bytes, GAME_WIDTH, GAME_HEIGHT, FC_WIDTH, FC_HEIGHT,
             GAME_RATE, (unsigned)game.used);
    fc_core_begin();
    return true;
}

static void drain_display(void)
{
    const unsigned waiting = atomic_exchange(&ready_slot, 0);
    if (waiting) atomic_fetch_or(&free_slots, 1U << (waiting - 1));
    while (atomic_load(&free_slots) != ALL_SLOTS) vTaskDelay(1);
}

static void release_game(void)
{
    drain_display();
    fc_save_close();
    fc_vrc7_close();
    fc_mmc5_deactivate();
    nes6502_release_memory();
    ppu_release_memory();
    nes_context = NULL;
    nes_cpu = NULL;
    heap_caps_free(game.rom);
    heap_caps_free(game.pool);
    heap_caps_free(game.internal_bitmap);
    heap_caps_free(game.internal_cpu_ram);
}

static void log_session_memory(const fc_rom_info_t *cartridge, const char *stage)
{
    multi_heap_info_t dma;
    heap_caps_get_info(&dma, MALLOC_CAP_DMA);
    ESP_LOGI(TAG, "memory game=%s stage=%s dma_free=%u dma_largest=%u psram_free=%u heap_ok=%u",
        cartridge->id, stage, (unsigned)dma.total_free_bytes, (unsigned)dma.largest_free_block,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        heap_caps_check_integrity_all(true));
}

static bool sync_game_save(const fc_rom_info_t *cartridge, bool exiting)
{
    const esp_err_t err = fc_save_sync(exiting);
    if (err != ESP_OK) {
        atomic_store(&save_failed, true);
        ESP_LOGW(TAG, "Could not save %s: %s", cartridge->id, esp_err_to_name(err));
    }
    return err == ESP_OK;
}

static void await_resume(unsigned session, const fc_rom_info_t *rom, esp_timer_handle_t clock)
{
    esp_timer_stop(clock);
    drain_display();
    headphones_discard_pending();
    // The last submitted I2S descriptors drain into the driver's automatic silence.
    vTaskDelay(pdMS_TO_TICKS(60));
    ulTaskNotifyTake(pdTRUE, 0);
    atomic_store(&cartridge_choice, game.save_protected && fc_save_has_changes());
    atomic_store(&paused, true);
    ESP_LOGI(TAG, "Paused game=%s frame=%u", rom->id, game.emulated);
    while (atomic_load(&request) == session && atomic_load(&pause_request)) {
        const unsigned exit = atomic_exchange(&exit_action, 0);
        if (exit) {
            const bool write = exit == EXIT_WRITE || (exit == EXIT_KEEP && !game.save_protected);
            const bool saved = !write || !rom->battery ||
                               (game.save_available && sync_game_save(rom, true));
            if (!saved) {
                atomic_store(&state_notice, FC_STATE_EXIT_FAILED);
                continue;
            }
            if (write) atomic_store(&save_failed, false);
            if (exit == EXIT_DISCARD) ESP_LOGW(TAG, "Discarded unsaved cartridge changes game=%s", rom->id);
            else if (!write) ESP_LOGI(TAG, "Kept cartridge save game=%s", rom->id);
            atomic_store(&request, 0);
            break;
        }
        const unsigned operation = atomic_exchange(&state_operation, 0);
        if (!operation) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        xSemaphoreTake(pause_frame_lock, portMAX_DELAY);
        const esp_err_t err = operation == FC_STATE_LOAD ? fc_state_load(rom) :
                              operation == FC_STATE_DELETE ? fc_state_delete(rom) : fc_state_save(rom);
        if (err == ESP_OK) {
            atomic_store(&state_slot, operation == FC_STATE_DELETE ? FC_SLOT_EMPTY : FC_SLOT_READY);
            if (operation == FC_STATE_LOAD && game.save_available) {
                game.save_protected = true;
                atomic_store(&cartridge_choice, fc_save_has_changes());
            }
            atomic_store(&state_notice, operation == FC_STATE_LOAD ? FC_STATE_LOADED :
                         operation == FC_STATE_DELETE ? FC_STATE_DELETED : FC_STATE_SAVED);
        } else {
            ESP_LOGW(TAG, "State operation %u for %s: %s", operation, rom->id, esp_err_to_name(err));
            atomic_store(&state_slot, fc_state_slot(rom));
            atomic_store(&state_notice, err == ESP_ERR_NVS_NOT_ENOUGH_SPACE ? FC_STATE_FULL : FC_STATE_FAILED);
        }
        xSemaphoreGive(pause_frame_lock);
    }
    xSemaphoreTake(pause_frame_lock, portMAX_DELAY);
    atomic_store(&paused, false);
    xSemaphoreGive(pause_frame_lock);
    if (atomic_load(&request) != session) return;
    if (atomic_exchange(&reset_request, false)) {
        nes_reset(SOFT_RESET);
        fc_core_begin();
        ESP_LOGI(TAG, "Reset game=%s", rom->id);
    }
    game.resume_blocked = keyboard_held() & 0xff;
    atomic_store(&test_pulse, 0);
    atomic_fetch_add(&lcd_epoch, 1);
    ulTaskNotifyTake(pdTRUE, 0);
    ESP_ERROR_CHECK(esp_timer_start_periodic(clock, (1000000 + NES_REFRESH_RATE / 2) / NES_REFRESH_RATE));
    ESP_LOGI(TAG, "Resumed game=%s frame=%u", rom->id, game.emulated);
}

static void run_game(unsigned session)
{
    if (atomic_load(&request) != session) return;
    const unsigned index = session & (FC_ROM_MAX_ENTRIES - 1);
    fc_rom_info_t info;
    if (fc_rom_info(index, &info) != ESP_OK || !info.supported) {
        if (atomic_compare_exchange_strong(&request, &session, 0)) atomic_store(&failed, true);
        return;
    }
    const fc_rom_info_t *cartridge = &info;
    atomic_store(&state_supported, fc_state_supported(cartridge->mapper));
    atomic_store(&cartridge_choice, false);
    atomic_store(&save_failed, false);
    game = (__typeof__(game)){.session = session, .writing_slot = -1};
    atomic_store(&ready_slot, 0);
    atomic_store(&free_slots, ALL_SLOTS);
    atomic_store(&lcd_count, 0);
    atomic_store(&lcd_us, 0);
    atomic_store(&lcd_errors, 0);
    atomic_store(&lcd_max_gap_us, 0);
    atomic_store(&lcd_long_gaps, 0);
    const headphones_stats_t audio_start = headphones_stats();
    log_session_memory(cartridge, "before");
    esp_timer_handle_t clock = NULL;
    const esp_timer_create_args_t config = {
        .callback = tick, .arg = xTaskGetCurrentTaskHandle(), .name = "fc_frame", .skip_unhandled_events = true,
    };
    const bool prepared = atomic_load(&request) == session && prepare(index, cartridge);
    if (prepared && fc_game_state_supported()) atomic_store(&state_slot, fc_state_slot(cartridge));
    if (!prepared || esp_timer_create(&config, &clock) != ESP_OK ||
            esp_timer_start_periodic(clock, (1000000 + NES_REFRESH_RATE / 2) / NES_REFRESH_RATE) != ESP_OK) {
        ESP_LOGE(TAG, "Could not initialize local emulator");
        if (clock) esp_timer_delete(clock);
        release_game();
        log_session_memory(cartridge, "after");
        if (atomic_compare_exchange_strong(&request, &session, 0)) atomic_store(&failed, true);
        return;
    }
    int64_t last = esp_timer_get_time();
    log_session_memory(cartridge, "active");
    unsigned last_rendered = game.rendered, last_queued = game.queued;
    unsigned last_lcd = atomic_load(&lcd_count), last_emulated = 0, last_samples = game.samples, last_nonzero = game.nonzero;
    unsigned last_lcd_us = 0, last_core = 0, last_conversion = 0, last_apu = 0;
    unsigned last_skipped = 0, last_busy = 0, last_replaced = 0;
    unsigned last_lcd_gaps = 0, last_audio_drops = 0;
    while (atomic_load(&request) == session) {
        const unsigned periods = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
        if (atomic_load(&request) != session) break;
        if (atomic_load(&pause_request)) {
            const int64_t before_pause = esp_timer_get_time();
            await_resume(session, cartridge, clock);
            last += esp_timer_get_time() - before_pause;
            continue;
        }
        if (!periods) continue;
        const unsigned due = periods > 3 ? 3 : periods;
        game.missed += periods - due;
        for (unsigned i = 0; i < due && atomic_load(&request) == session && !atomic_load(&pause_request); ++i) {
            sample_input();
            const bool draw = i + 1 == due;
            if (!draw) ++game.skipped_draws;
            const int64_t start = esp_timer_get_time();
            const unsigned conversion_before = game.conversion_us;
            fc_core_step(draw);
            game.core_us += (unsigned)(esp_timer_get_time() - start) - (game.conversion_us - conversion_before);
            do_audio_frame();
            ++game.emulated;
            // Give the idle task CPU time even if display work keeps frame notifications pending.
            if ((game.emulated & 15U) == 0) vTaskDelay(1);
        }
        if (game.save_available && !game.save_protected) sync_game_save(cartridge, false);
        const int64_t now = esp_timer_get_time();
        const int64_t interval = now - last;
        if (interval < REPORT_US) continue;
        const unsigned lcd = atomic_load(&lcd_count);
        const unsigned lcd_time = atomic_load(&lcd_us);
        const unsigned lcd_gaps = atomic_load(&lcd_long_gaps);
        const unsigned audio_drops = headphones_stats().dropped - audio_start.dropped;
        const unsigned frames = game.emulated - last_emulated;
        const unsigned rendered = game.rendered - last_rendered;
        const unsigned shown = lcd - last_lcd;
        ESP_LOGI(TAG, "health game=%s emu_fps=%.1f render_fps=%.1f lcd_fps=%.1f queued=%u pcm=%u nonzero=%u peak=%u "
            "pcm_guard_errors=%u missed=%u held=0x%02x seen=0x%02x released=0x%02x chord=0x%02x",
            cartridge->id, frames * 1000000.0 / interval, rendered * 1000000.0 / interval,
            shown * 1000000.0 / interval, game.queued - last_queued,
            game.samples - last_samples, game.nonzero - last_nonzero, game.peak,
            game.errors, game.missed, game.previous_pad, game.hit_mask, game.released, game.chord);
        ESP_LOGI(TAG, "timing game=%s core_us=%u convert_us=%u apu_us=%u lcd_us=%u lcd_errors=%u "
            "skip_draw=%u no_buffer=%u replaced=%u lcd_gaps_25ms=%u audio_drops=%u",
            cartridge->id,
            (game.core_us - last_core) / (frames ? frames : 1),
            (game.conversion_us - last_conversion) / (rendered ? rendered : 1),
            (game.apu_us - last_apu) / (frames ? frames : 1),
            (lcd_time - last_lcd_us) / (shown ? shown : 1), atomic_load(&lcd_errors),
            game.skipped_draws - last_skipped, game.dropped_busy - last_busy,
            game.dropped_replaced - last_replaced, lcd_gaps - last_lcd_gaps, audio_drops - last_audio_drops);
        last = now;
        last_emulated = game.emulated;
        last_rendered = game.rendered;
        last_queued = game.queued;
        last_lcd = lcd;
        last_samples = game.samples;
        last_nonzero = game.nonzero;
        last_lcd_us = lcd_time;
        last_core = game.core_us;
        last_conversion = game.conversion_us;
        last_apu = game.apu_us;
        last_skipped = game.skipped_draws;
        last_busy = game.dropped_busy;
        last_replaced = game.dropped_replaced;
        last_lcd_gaps = lcd_gaps;
        last_audio_drops = audio_drops;
        game.peak = 0;
    }
    esp_timer_stop(clock);
    esp_timer_delete(clock);
    if (cartridge->mapper == 85) {
        ESP_LOGI(TAG, "VRC7 FM game=%s register_writes=%u nonzero_samples=%u",
                 cartridge->id, fc_vrc7_register_writes(), fc_vrc7_nonzero_samples());
    } else if (cartridge->mapper == 5) {
        ESP_LOGI(TAG, "MMC5 game=%s vertical_split_enable_writes=%u", cartridge->id, fc_mmc5_split_writes());
    }
    release_game();
    log_session_memory(cartridge, "after");
    const headphones_stats_t audio_end = headphones_stats();
    ESP_LOGI(TAG, "audio game=%s written=%u nonzero=%u dropped=%u errors=%u",
             cartridge->id, audio_end.written - audio_start.written,
             audio_end.nonzero - audio_start.nonzero, audio_end.dropped - audio_start.dropped,
             audio_end.errors - audio_start.errors);
    ESP_LOGI(TAG, "display game=%s frames=%u max_gap_us=%u gaps_over_25ms=%u lcd_errors=%u",
             cartridge->id, atomic_load(&lcd_count), atomic_load(&lcd_max_gap_us),
             atomic_load(&lcd_long_gaps), atomic_load(&lcd_errors));
    ESP_LOGI(TAG, "stop game=%s frames=%u rendered=%u audio_samples=%u errors=%u seen=0x%02x released=0x%02x chord=0x%02x",
        cartridge->id, game.emulated, game.rendered, game.samples, game.errors, game.hit_mask, game.released, game.chord);
}

static void game_worker(void *arg)
{
    (void)arg;
    unsigned last = 0;
    for (;;) {
        const unsigned next = atomic_load(&request);
        if (next && next != last) {
            last = next;
            atomic_store(&running, true);
            run_game(next);
            atomic_store(&running, false);
        } else {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
    }
}

void fc_game_init(void)
{
    pause_frame_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(pause_frame_lock ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreatePinnedToCoreWithCaps(render_worker, "fc_lcd", 4096, NULL, 4,
                    &display_worker, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
    // Partition reads temporarily disable the cache and require an internal stack.
    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(game_worker, "fc_game", 9216, NULL, 4, &worker, 1) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
}

void fc_game_open(unsigned index, bool wait_for_enter_release)
{
    if (index >= fc_rom_count() || fc_game_busy()) return;
    atomic_store(&test_pulse, 0);
    atomic_store(&pause_request, false);
    atomic_store(&reset_request, false);
    atomic_store(&suppress_enter, wait_for_enter_release);
    atomic_store(&failed, false);
    atomic_store(&state_notice, FC_STATE_IDLE);
    atomic_store(&state_operation, 0);
    atomic_store(&state_slot, FC_SLOT_UNKNOWN);
    atomic_store(&exit_action, 0);
    if (++generation > (UINT_MAX >> FC_ROM_INDEX_BITS)) generation = 1;
    atomic_store(&request, (generation << FC_ROM_INDEX_BITS) | index);
    xTaskNotifyGive(worker);
}

static void queue_exit(unsigned action)
{
    if (!fc_game_active() || fc_game_operation_pending()) return;
    atomic_store(&state_notice, FC_STATE_EXITING);
    atomic_store(&exit_action, action);
    atomic_store(&pause_request, true);
    xTaskNotifyGive(worker);
}

void fc_game_close(void)
{
    queue_exit(EXIT_KEEP);
}

void fc_game_exit(bool replace)
{
    queue_exit(replace ? EXIT_WRITE : EXIT_KEEP);
}

void fc_game_discard_and_exit(void)
{
    if (fc_game_state_notice() == FC_STATE_EXIT_FAILED) queue_exit(EXIT_DISCARD);
}

void fc_game_dismiss_exit_failure(void)
{
    if (fc_game_state_notice() == FC_STATE_EXIT_FAILED) atomic_store(&state_notice, FC_STATE_IDLE);
}

bool fc_game_protects_cartridge_save(void)
{
    return atomic_load(&cartridge_choice);
}

bool fc_game_paused(void)
{
    return atomic_load(&paused);
}

void fc_game_pause(void)
{
    if (fc_game_active() && !atomic_exchange(&pause_request, true)) {
        atomic_store(&state_notice, FC_STATE_IDLE);
        xTaskNotifyGive(worker);
    }
}

bool fc_game_state_supported(void)
{
    return atomic_load(&state_supported);
}

fc_slot_t fc_game_state_slot(void)
{
    return atomic_load(&state_slot);
}

fc_state_notice_t fc_game_state_notice(void)
{
    return atomic_load(&state_notice);
}

bool fc_game_operation_pending(void)
{
    const fc_state_notice_t notice = fc_game_state_notice();
    return notice == FC_STATE_SAVING || notice == FC_STATE_LOADING || notice == FC_STATE_DELETING ||
           notice == FC_STATE_EXITING;
}

void fc_game_request_state(fc_state_action_t action)
{
    const fc_slot_t slot = fc_game_state_slot();
    if (!fc_game_paused() || !atomic_load(&pause_request) || !fc_game_state_supported() ||
        fc_game_operation_pending() || (action == FC_STATE_LOAD && slot != FC_SLOT_READY) ||
        (action == FC_STATE_DELETE && slot == FC_SLOT_EMPTY)) return;
    atomic_store(&state_notice, action == FC_STATE_LOAD ? FC_STATE_LOADING :
                 action == FC_STATE_DELETE ? FC_STATE_DELETING : FC_STATE_SAVING);
    atomic_store(&state_operation, action);
    xTaskNotifyGive(worker);
}

void fc_game_resume(bool reset)
{
    if (fc_game_paused() && !fc_game_operation_pending()) {
        atomic_store(&reset_request, reset);
        atomic_store(&pause_request, false);
        xTaskNotifyGive(worker);
    }
}

bool fc_game_pause_frame(uint16_t *target)
{
    xSemaphoreTake(pause_frame_lock, portMAX_DELAY);
    if (!fc_game_paused() || !atomic_load(&pause_request) || !fc_game_active()) {
        xSemaphoreGive(pause_frame_lock);
        return false;
    }
    uint16_t palette[256];
    const unsigned level = display_brightness_level();
    for (unsigned i = 0; i < 256; ++i) {
        palette[i] = __builtin_bswap16(display_dim_rgb565(game.palette_rgb565[i], level));
    }
    for (unsigned row = 0; row < FC_HEIGHT; ++row) {
        display_expand_nes_row((uint32_t *)(target + row * FC_WIDTH), nes_context->vidbuf->line[row], palette);
    }
    xSemaphoreGive(pause_frame_lock);
    return true;
}

bool fc_game_active(void)
{
    return atomic_load(&request) != 0;
}

bool fc_game_busy(void)
{
    return atomic_load(&request) != 0 || atomic_load(&running);
}

bool fc_game_failed(void)
{
    return atomic_load(&failed);
}

bool fc_game_save_failed(void)
{
    return atomic_load(&save_failed);
}

void fc_game_test_start(void)
{
    if (fc_game_active()) atomic_store(&test_pulse, (PAD_START << 8) | 8);
}

void fc_game_test_a(void)
{
    if (fc_game_active()) atomic_store(&test_pulse, (PAD_A << 8) | 8);
}
