#include "video_bench.h"
#include "screen.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

enum { MAX_FRAMES = 120, RGB565_BYTES = SCREEN_WIDTH * SCREEN_HEIGHT * 2, MODES = 2,
       TARGET_FPS = 24,
       FRAME_BUFFERS = 2, DECODER_STOP = BIT0, DECODER_DONE = BIT1 };
static const unsigned spi_clocks_mhz[MODES] = {40, 80};
static const char *TAG = "video_bench";
extern const uint8_t clip_start[] asm("_binary_motion_mjpeg_bin_start");
extern const uint8_t clip_end[] asm("_binary_motion_mjpeg_bin_end");

typedef struct {
    uint32_t frame_count, first_us, span_us, p95_us;
    uint64_t decode_us, transfer_us;
    uint32_t intervals[MAX_FRAMES - 1];
} result_t;

typedef struct {
    uint8_t *pixels;
    uint32_t decode_us;
    int error;
} decoded_t;

static uint8_t *frames[FRAME_BUFFERS];
static QueueHandle_t free_frames, ready_frames;
static EventGroupHandle_t decoder_events;
static SemaphoreHandle_t frame_ready;
static esp_timer_handle_t frame_timer;
static bool worker_active;
static result_t results[MODES];
static unsigned mode, clip_frames;
static int64_t started, first_complete, last_complete, switch_at, schedule_start;
static bool running, failed;

static uint32_t little_endian_u32(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int compare_us(const void *a, const void *b)
{
    const uint32_t left = *(const uint32_t *)a;
    const uint32_t right = *(const uint32_t *)b;
    return (left > right) - (left < right);
}

static unsigned fps10(const result_t *result)
{
    return ((result->frame_count - 1) * UINT64_C(10000000) + result->span_us / 2) / result->span_us;
}

static void frame_due(void *context)
{
    xSemaphoreGive(context);
}

bool video_bench_running(void)
{
    return running;
}

static void stop_worker(void)
{
    if (worker_active) {
        xEventGroupSetBits(decoder_events, DECODER_STOP);
        xEventGroupWaitBits(decoder_events, DECODER_DONE, pdFALSE, pdTRUE, portMAX_DELAY);
        worker_active = false;
    }
}

void video_bench_stop(void)
{
    stop_worker();
    for (unsigned i = 0; i < FRAME_BUFFERS; ++i) {
        heap_caps_free(frames[i]);
        frames[i] = NULL;
    }
    if (free_frames) {
        vQueueDelete(free_frames);
        free_frames = NULL;
    }
    if (ready_frames) {
        vQueueDelete(ready_frames);
        ready_frames = NULL;
    }
    if (decoder_events) {
        vEventGroupDelete(decoder_events);
        decoder_events = NULL;
    }
    if (frame_timer) {
        esp_timer_delete(frame_timer);
        frame_timer = NULL;
    }
    if (frame_ready) {
        vSemaphoreDelete(frame_ready);
        frame_ready = NULL;
    }
    running = false;
    if (screen_video_close() != ESP_OK) {
        failed = true;
        ESP_LOGE(TAG, "Could not restore LCD clock");
    }
}

static bool fail(const char *stage, int error)
{
    ESP_LOGE(TAG, "%s: %d", stage, error);
    failed = true;
    video_bench_stop();
    return true;
}

static bool announce_pass(void)
{
    esp_err_t err = screen_video_close();
    if (err == ESP_OK) {
        char title[SCREEN_TEXT_BYTES];
        snprintf(title, sizeof(title), "%u MHz  固定 24 FPS", spi_clocks_mhz[mode]);
        err = screen_line(0, title, 0xffff, 0x0352);
    }
    if (err != ESP_OK) {
        fail("Draw playback mode", err);
        return false;
    }
    switch_at = esp_timer_get_time() + 1500000;
    return true;
}

static bool decoder_stopping(void)
{
    return (xEventGroupGetBits(decoder_events) & DECODER_STOP) != 0;
}

static void decode_clip(void *context)
{
    (void)context;
    jpeg_dec_handle_t decoder = NULL;
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    int err = jpeg_dec_open(&config, &decoder);
    const uint8_t *input = clip_start + 4;
    for (unsigned index = 0; index < clip_frames && err == 0 && !decoder_stopping(); ++index) {
        uint8_t *pixels = NULL;
        while (xQueueReceive(free_frames, &pixels, pdMS_TO_TICKS(20)) != pdTRUE) {
            if (decoder_stopping()) {
                break;
            }
        }
        if (!pixels || decoder_stopping()) {
            break;
        }
        if ((uintptr_t)clip_end - (uintptr_t)input < 4) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        const uint32_t length = little_endian_u32(input);
        input += 4;
        if (!length || length > (uintptr_t)clip_end - (uintptr_t)input) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }

        const int64_t before = esp_timer_get_time();
        jpeg_dec_io_t data = {.inbuf = (uint8_t *)input, .inbuf_len = length, .outbuf = pixels};
        jpeg_dec_header_info_t header;
        err = jpeg_dec_parse_header(decoder, &data, &header);
        if (err == 0 && (header.width != SCREEN_WIDTH || header.height != SCREEN_HEIGHT)) {
            err = ESP_ERR_INVALID_SIZE;
        }
        if (err == 0) {
            err = jpeg_dec_process(decoder, &data);
        }
        input += length;
        if (err == 0 && !decoder_stopping()) {
            const decoded_t frame = {.pixels = pixels, .decode_us = esp_timer_get_time() - before};
            xQueueSend(ready_frames, &frame, 0);
        }
    }
    if (decoder) {
        jpeg_dec_close(decoder);
    }
    if (err && !decoder_stopping()) {
        const decoded_t frame = {.error = err};
        while (xQueueSend(ready_frames, &frame, pdMS_TO_TICKS(20)) != pdTRUE && !decoder_stopping()) {
        }
    }
    xEventGroupSetBits(decoder_events, DECODER_DONE);
    vTaskDelete(NULL);
}

static bool begin_pass(void)
{
    unsigned stripe;
    int clock_khz;
    const esp_err_t err = screen_video_open(spi_clocks_mhz[mode] * 1000000, &stripe, &clock_khz);
    if (err != ESP_OK) {
        fail("Open LCD video path", err);
        return false;
    }
    xQueueReset(ready_frames);
    xQueueReset(free_frames);
    xEventGroupClearBits(decoder_events, DECODER_STOP | DECODER_DONE);
    for (unsigned i = 0; i < FRAME_BUFFERS; ++i) {
        xQueueSend(free_frames, &frames[i], 0);
    }
    if (clock_khz != spi_clocks_mhz[mode] * 1000) {
        ESP_LOGE(TAG, "Requested %u MHz, driver selected %d kHz", spi_clocks_mhz[mode], clock_khz);
        fail("Verify LCD clock", ESP_ERR_NOT_SUPPORTED);
        return false;
    }
    ESP_LOGI(TAG, "Starting fixed 24 FPS, %u frames at 320x240, SPI %d kHz, DMA stripe %u lines",
             clip_frames, clock_khz, stripe);
    started = esp_timer_get_time();
    schedule_start = 0;
    if (xTaskCreatePinnedToCore(decode_clip, "video_jpeg", 4608, NULL, 2, NULL, 1) != pdPASS) {
        fail("Start JPEG worker", ESP_ERR_NO_MEM);
        return false;
    }
    worker_active = true;
    return true;
}

void video_bench_start(void)
{
    memset(results, 0, sizeof(results));
    failed = false;
    mode = 0;
    if ((uintptr_t)clip_end - (uintptr_t)clip_start < 4) {
        fail("Clip header", ESP_ERR_INVALID_SIZE);
        return;
    }
    clip_frames = little_endian_u32(clip_start);
    if (clip_frames < 2 || clip_frames > MAX_FRAMES) {
        fail("Clip frame count", ESP_ERR_INVALID_SIZE);
        return;
    }
    for (unsigned i = 0; i < FRAME_BUFFERS; ++i) {
        frames[i] = heap_caps_aligned_alloc(16, RGB565_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!frames[i]) {
            fail("PSRAM video buffer", ESP_ERR_NO_MEM);
            return;
        }
    }
    free_frames = xQueueCreate(FRAME_BUFFERS, sizeof(frames[0]));
    ready_frames = xQueueCreate(FRAME_BUFFERS, sizeof(decoded_t));
    decoder_events = xEventGroupCreate();
    frame_ready = xSemaphoreCreateBinary();
    if (!free_frames || !ready_frames || !decoder_events || !frame_ready) {
        fail("Video task resources", ESP_ERR_NO_MEM);
        return;
    }
    const esp_timer_create_args_t timer = {.callback = frame_due, .arg = frame_ready, .name = "video_frame"};
    const esp_err_t err = esp_timer_create(&timer, &frame_timer);
    if (err != ESP_OK) {
        fail("Create frame timer", err);
        return;
    }
    running = announce_pass();
}

bool video_bench_step(void)
{
    if (switch_at) {
        if (esp_timer_get_time() < switch_at) {
            vTaskDelay(1);
            return false;
        }
        switch_at = 0;
        if (!begin_pass()) {
            return true;
        }
    }

    decoded_t frame;
    if (xQueueReceive(ready_frames, &frame, 1) != pdTRUE) {
        return decoder_events && (xEventGroupGetBits(decoder_events) & DECODER_DONE) &&
               !uxQueueMessagesWaiting(ready_frames) ? fail("Missing decoded frame", ESP_ERR_INVALID_STATE) : false;
    }
    if (frame.error) {
        return fail("JPEG decode", frame.error);
    }

    result_t *result = &results[mode];
    if (result->frame_count > 0) {
        // Derive every deadline from the first frame so fractional microseconds do not drift.
        const int64_t offset = result->frame_count * INT64_C(1000000) / TARGET_FPS;
        const int64_t now = esp_timer_get_time();
        const int64_t delay = schedule_start + offset - now;
        if (delay > 0) {
            const esp_err_t err = esp_timer_start_once(frame_timer, delay);
            if (err != ESP_OK) {
                return fail("Schedule video frame", err);
            }
            xSemaphoreTake(frame_ready, portMAX_DELAY);
        } else if (delay < -(INT64_C(1000000) / TARGET_FPS)) {
            // Keep every frame for the A/B clip, but avoid a burst to make up a long pause.
            schedule_start = now - offset;
        }
    }
    const int64_t before_transfer = esp_timer_get_time();
    if (result->frame_count == 0) {
        schedule_start = before_transfer;
    }
    const esp_err_t err = screen_frame(frame.pixels);
    if (err != ESP_OK) {
        return fail("LCD frame output", err);
    }
    const int64_t complete = esp_timer_get_time();
    xQueueSend(free_frames, &frame.pixels, 0);
    if (result->frame_count == 0) {
        result->first_us = complete - started;
        first_complete = complete;
    } else {
        result->intervals[result->frame_count - 1] = complete - last_complete;
    }
    last_complete = complete;
    result->decode_us += frame.decode_us;
    result->transfer_us += complete - before_transfer;
    if (++result->frame_count < clip_frames) {
        return false;
    }

    result->span_us = complete - first_complete;
    qsort(result->intervals, clip_frames - 1, sizeof(result->intervals[0]), compare_us);
    const unsigned p95_index = (95 * (clip_frames - 1) + 99) / 100 - 1;
    result->p95_us = result->intervals[p95_index];
    const unsigned rate = fps10(result);
    ESP_LOGI(TAG, "%u MHz: %u frames, %u.%u FPS, decode mean %" PRIu64 " us, LCD mean %" PRIu64
             " us, frame P95 %" PRIu32 " us, first frame %" PRIu32 " us",
             spi_clocks_mhz[mode], (unsigned)result->frame_count, rate / 10, rate % 10,
             result->decode_us / result->frame_count, result->transfer_us / result->frame_count,
             result->p95_us, result->first_us);

    if (++mode == MODES) {
        video_bench_stop();
        return true;
    }
    stop_worker();
    return !announce_pass();
}

void video_bench_row(unsigned row, char *text, size_t size)
{
    const char *caption = "";
    if (row == 0) {
        caption = "8/8  视频刷新测试";
    } else if (row == 1) {
        caption = "320x240  90 帧  固定 24 FPS";
    } else if (row == 12) {
        caption = "观察移动竖线、拖影和撕裂";
    } else if (row == 13) {
        caption = failed ? "测试故障  可按 KEY2 重试" : "KEY2 测试或停止";
    } else if (row >= 2 && row < 12) {
        const unsigned index = (row - 2) / 5;
        const unsigned field = (row - 2) % 5;
        const result_t *result = &results[index];
        if (field == 0) {
            if (result->span_us) {
                const unsigned rate = fps10(result);
                snprintf(text, size, "%u MHz  %u.%u FPS", spi_clocks_mhz[index], rate / 10, rate % 10);
            } else {
                snprintf(text, size, "%u MHz  待测试", spi_clocks_mhz[index]);
            }
            return;
        }
        if (result->span_us) {
            const uint32_t values[] = {0, result->decode_us / result->frame_count,
                                      result->transfer_us / result->frame_count,
                                      result->p95_us, result->first_us};
            static const char *const names[] = {"", "解码均值", "刷屏均值", "帧间 P95", "首帧耗时"};
            const uint32_t tenths = (values[field] + 50) / 100;
            snprintf(text, size, "%s  %" PRIu32 ".%" PRIu32 " ms", names[field], tenths / 10, tenths % 10);
            return;
        }
    }
    snprintf(text, size, "%s", caption);
}
