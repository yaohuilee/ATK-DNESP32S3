#include "headphones.h"

#include <math.h>
#include <stdatomic.h>

#include "board_io.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/pulse_cnt.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

enum {
    DEFAULT_VOLUME = 20, MAX_VOLUME = 60, VOLUME_STEP = 5, DAC_PCM_GAIN = 60,
    DAC_POWER = 0x04, HEADPHONE_OUTPUTS = 0x30, SPEAKER_OUTPUTS = 0x0c,
    HEADPHONE_GAIN = 0x2e, SPEAKER_GAIN = 0x30, DEFAULT_SPEAKER_LEVEL = 2,
};
static const char *const TAG = "FC_PHONE";
static const gpio_num_t audio_pins[] = {GPIO_NUM_3, GPIO_NUM_46, GPIO_NUM_9, GPIO_NUM_10};
static i2c_master_dev_handle_t codec;
static i2s_chan_handle_t tx, rx;
static QueueHandle_t blocks;
// Separate analog output gains keep the two volumes independent on the shared DAC.
static const uint8_t headphone_gain[] = {0, 8, 11, 14, 17, 18, 19, 20, 21, 22, 23, 24, 25};
static const uint8_t speaker_gain[] = {0, 6, 9, 12, 15, 18, 21};
static int volume = DEFAULT_VOLUME, speaker_level = DEFAULT_SPEAKER_LEVEL;
static bool speaker_muted = true;
static atomic_uint written, nonzero_blocks, dropped, errors;

static esp_err_t write_register(uint8_t reg, uint8_t value)
{
    const uint8_t packet[] = {reg, value};
    return i2c_master_transmit(codec, packet, sizeof(packet), 20);
}

static esp_err_t read_register(uint8_t reg, uint8_t *value)
{
    return i2c_master_transmit_receive(codec, &reg, 1, value, 1, 20);
}

static esp_err_t set_output_gain(uint8_t reg, uint8_t gain)
{
    ESP_RETURN_ON_ERROR(write_register(reg, gain), TAG, "Left output gain");
    return write_register(reg + 1, gain);
}

static void output_task(void *arg)
{
    (void)arg;
    int16_t mono[FC_PCM_SAMPLES], stereo[FC_PCM_SAMPLES][2];
    for (;;) {
        xQueueReceive(blocks, mono, portMAX_DELAY);
        bool nonzero = false;
        for (unsigned i = 0; i < FC_PCM_SAMPLES; ++i) {
            const int16_t sample = (int32_t)mono[i] * DAC_PCM_GAIN / 100;
            stereo[i][0] = stereo[i][1] = sample;
            nonzero |= sample != 0;
        }
        size_t bytes = 0;
        const esp_err_t err = i2s_channel_write(tx, stereo, sizeof(stereo), &bytes, 30);
        if (err == ESP_OK && bytes == sizeof(stereo)) {
            atomic_fetch_add(&written, 1);
            if (nonzero) atomic_fetch_add(&nonzero_blocks, 1);
        } else if (atomic_fetch_add(&errors, 1) == 0) {
            ESP_LOGW(TAG, "I2S output: %s, %u/%u bytes",
                     esp_err_to_name(err), (unsigned)bytes, (unsigned)sizeof(stereo));
        }
    }
}

esp_err_t headphones_init(void)
{
    i2c_master_bus_handle_t bus;
    const i2c_device_config_t device = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x10, .scl_speed_hz = 100000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_get_bus_handle(I2C_NUM_0, &bus), TAG, "Audio I2C bus");
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &device, &codec), TAG, "ES8388");
    ESP_RETURN_ON_ERROR(write_register(0x00, 0x80), TAG, "Codec reset");
    ESP_RETURN_ON_ERROR(write_register(0x00, 0x00), TAG, "Codec reset release");
    vTaskDelay(pdMS_TO_TICKS(100));
    static const uint8_t setup[][2] = {
        {0x01, 0x58}, {0x01, 0x50}, {0x02, 0xf3}, {0x02, 0xf0},
        {0x03, 0x09}, {0x00, 0x06}, {0x04, 0x00}, {0x08, 0x00},
        {0x2b, 0x80}, {0x09, 0x88}, {0x0a, 0x00}, {0x0c, 0x4c}, {0x0d, 0x02},
        {0x10, 0x00}, {0x11, 0x00},
        {0x17, 0x18}, {0x18, 0x02}, {0x1a, 0x00}, {0x1b, 0x00},
        {0x27, 0xb8}, {0x2a, 0xb8}, {0x02, 0x00}, {0x04, 0x3c},
        {0x2e, 0x12}, {0x2f, 0x12}, {0x30, 0x18}, {0x31, 0x18}, {0x19, 0x02},
    };
    for (unsigned i = 0; i < sizeof(setup) / sizeof(setup[0]); ++i) {
        ESP_RETURN_ON_ERROR(write_register(setup[i][0], setup[i][1]),
                            TAG, "Codec register 0x%02x", setup[i][0]);
    }

    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = 4;
    channel.dma_frame_num = FC_PCM_RATE / 100;
    channel.auto_clear_after_cb = true;
    // Use the same shared-clock I2S pin routing as the board audio self-test.
    ESP_RETURN_ON_ERROR(i2s_new_channel(&channel, &tx, &rx), TAG, "I2S channels");
    const i2s_std_config_t stream = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(FC_PCM_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = audio_pins[0], .bclk = audio_pins[1], .ws = audio_pins[2],
            .dout = audio_pins[3], .din = GPIO_NUM_14,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &stream), TAG, "I2S stereo");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(rx, &stream), TAG, "I2S shared clock");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "Enable I2S clocks and silence");
    ESP_RETURN_ON_ERROR(set_output_gain(HEADPHONE_GAIN, headphone_gain[volume / VOLUME_STEP]),
                        TAG, "Initial headphone gain");
    ESP_RETURN_ON_ERROR(set_output_gain(SPEAKER_GAIN, speaker_gain[speaker_level]),
                        TAG, "Initial speaker gain");
    uint8_t power;
    ESP_RETURN_ON_ERROR(read_register(DAC_POWER, &power),
                        TAG, "Read back DAC output selection");
    ESP_RETURN_ON_FALSE(power == (HEADPHONE_OUTPUTS | SPEAKER_OUTPUTS), ESP_ERR_INVALID_RESPONSE,
                        TAG, "Unexpected DAC outputs: 0x%02x", power);

    blocks = xQueueCreate(3, FC_PCM_SAMPLES * sizeof(int16_t));
    ESP_RETURN_ON_FALSE(blocks, ESP_ERR_NO_MEM, TAG, "PCM queue");
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(output_task, "fc_phone", 5120, NULL, 6, NULL, 0) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "PCM task");
    ESP_LOGI(TAG, "DAC outputs 0x%02x, %u Hz; headphone volume %d%%; speaker muted (level %d/%d)",
             power, FC_PCM_RATE, volume, speaker_level, FC_SPEAKER_MAX_LEVEL);
    return ESP_OK;
}

enum { REF_FRAMES = FC_PCM_RATE / 100, REF_BLOCKS = 50 };

static void observe_i2s_pins(void);

static float mic_tone_power(const int16_t pcm[REF_FRAMES][2], float coefficient)
{
    float previous = 0, older = 0;
    for (unsigned i = 0; i < REF_FRAMES; ++i) {
        const float next = pcm[i][0] + coefficient * previous - older;
        older = previous;
        previous = next;
    }
    return previous * previous + older * older - coefficient * previous * older;
}

static esp_err_t reference_tones(bool measure, float power[2])
{
    int16_t pcm[REF_FRAMES][2];
    for (unsigned block = 0; block < REF_BLOCKS; ++block) {
        const unsigned pitch = block >= 26;
        const bool sounding = (block >= 6 && block < 22) || (block >= 26 && block < 44);
        const float step = 6.2831853f * (pitch ? 1200.0f : 800.0f) / FC_PCM_RATE;
        for (unsigned i = 0; i < REF_FRAMES; ++i) {
            const int16_t sample = sounding ? (int16_t)(5000.0f * sinf(step * i)) : 0;
            pcm[i][0] = pcm[i][1] = sample;
        }
        size_t bytes;
        ESP_RETURN_ON_ERROR(i2s_channel_write(tx, pcm, sizeof(pcm), &bytes, 100), TAG, "Reference I2S write");
        ESP_RETURN_ON_FALSE(bytes == sizeof(pcm), ESP_ERR_INVALID_SIZE, TAG, "Reference I2S write size");
        if (measure) {
            ESP_RETURN_ON_ERROR(i2s_channel_read(rx, pcm, sizeof(pcm), &bytes, 100), TAG, "Reference I2S read");
            ESP_RETURN_ON_FALSE(bytes == sizeof(pcm), ESP_ERR_INVALID_SIZE, TAG, "Reference I2S read size");
            if ((block >= 12 && block < 23) || (block >= 32 && block < 43)) {
                const float value = mic_tone_power(pcm, 2.0f * cosf(step));
                if (value > power[pitch]) power[pitch] = value;
            }
        }
        if (block == 14 && !measure) observe_i2s_pins();
    }
    return ESP_OK;
}

esp_err_t headphones_test_reference(void)
{
    // The game is idle. Restart TX and send the same direct stereo blocks as the board self-test.
    const uint8_t normal_outputs = SPEAKER_OUTPUTS | (volume ? HEADPHONE_OUTPUTS : 0);
    ESP_RETURN_ON_ERROR(i2s_channel_disable(tx), TAG, "Restart reference I2S");
    esp_err_t err = i2s_channel_enable(tx);
    if (err != ESP_OK) return err;

    bool measuring = false;
    float muted[2] = {0}, enabled[2] = {0};
    if (!speaker_muted) {
        err = set_output_gain(SPEAKER_GAIN, 0x18);
        if (err == ESP_OK) err = board_speaker_set(false);
        if (err == ESP_OK) err = write_register(DAC_POWER, SPEAKER_OUTPUTS);
        if (err == ESP_OK) err = i2s_channel_enable(rx);
        measuring = err == ESP_OK;
        if (err == ESP_OK) err = reference_tones(true, muted);
        if (err == ESP_OK) err = board_speaker_set(true);
    }
    if (err == ESP_OK) err = write_register(DAC_POWER, normal_outputs);
    if (err == ESP_OK && volume) err = set_output_gain(HEADPHONE_GAIN, 0x12);
    if (err == ESP_OK) err = reference_tones(measuring, enabled);
    if (measuring) i2s_channel_disable(rx);
    const esp_err_t restore_outputs = write_register(DAC_POWER, normal_outputs);
    const esp_err_t restore_phone = volume ? set_output_gain(HEADPHONE_GAIN, headphone_gain[volume / VOLUME_STEP]) : ESP_OK;
    const esp_err_t restore_gain = set_output_gain(SPEAKER_GAIN, speaker_gain[speaker_level]);
    const esp_err_t restore_amp = board_speaker_set(!speaker_muted);
    if (err == ESP_OK && (restore_outputs != ESP_OK || restore_phone != ESP_OK ||
                          restore_gain != ESP_OK || restore_amp != ESP_OK)) err = ESP_FAIL;
    if (measuring && err == ESP_OK) {
        ESP_LOGI(TAG, "Reference mic amplitude amp muted/enabled: 800Hz %.1f/%.1f, 1200Hz %.1f/%.1f",
                 sqrtf(muted[0]) * 2 / REF_FRAMES, sqrtf(enabled[0]) * 2 / REF_FRAMES,
                 sqrtf(muted[1]) * 2 / REF_FRAMES, sqrtf(enabled[1]) * 2 / REF_FRAMES);
    }
    ESP_LOGI(TAG, "Reference audio complete: %s", esp_err_to_name(err));
    return err;
}

static int measure_pin_hz(gpio_num_t pin)
{
    const pcnt_unit_config_t unit_config = {.low_limit = -1, .high_limit = INT16_MAX};
    pcnt_unit_handle_t unit;
    if (pcnt_new_unit(&unit_config, &unit) != ESP_OK) return -1;
    const pcnt_chan_config_t channel_config = {.edge_gpio_num = pin, .level_gpio_num = -1};
    pcnt_channel_handle_t channel = NULL;
    esp_err_t err = pcnt_new_channel(unit, &channel_config, &channel);
    if (err == ESP_OK) {
        err = pcnt_channel_set_edge_action(channel, PCNT_CHANNEL_EDGE_ACTION_INCREASE,
                                          PCNT_CHANNEL_EDGE_ACTION_HOLD);
    }
    if (err == ESP_OK) err = pcnt_unit_enable(unit);
    int hz = -1;
    if (err == ESP_OK) {
        if (pcnt_unit_clear_count(unit) == ESP_OK && pcnt_unit_start(unit) == ESP_OK) {
            int first, last;
            const esp_err_t first_read = pcnt_unit_get_count(unit, &first);
            const int64_t start = esp_timer_get_time();
            esp_rom_delay_us(3500);
            const esp_err_t last_read = pcnt_unit_get_count(unit, &last);
            const int64_t elapsed = esp_timer_get_time() - start;
            pcnt_unit_stop(unit);
            if (first_read == ESP_OK && last_read == ESP_OK && last >= first && elapsed > 0 && elapsed < 5000) {
                hz = (int)((last - first) * 1000000LL / elapsed);
            }
        }
        pcnt_unit_disable(unit);
    }
    if (channel) pcnt_del_channel(channel);
    pcnt_del_unit(unit);
    return hz;
}

static void observe_i2s_pins(void)
{
    int hz[sizeof(audio_pins) / sizeof(audio_pins[0])];
    for (unsigned i = 0; i < sizeof(hz) / sizeof(hz[0]); ++i) {
        hz[i] = measure_pin_hz(audio_pins[i]);
    }
    ESP_LOGI(TAG, "Tone I2S pins: MCLK=%d Hz BCLK=%d Hz WS=%d Hz DOUT=%d rising edges/s",
             hz[0], hz[1], hz[2], hz[3]);
}

esp_err_t headphones_test_tone(void)
{
    uint8_t power, mute, left_mix, right_mix;
    ESP_RETURN_ON_ERROR(read_register(DAC_POWER, &power), TAG, "Read test outputs");
    ESP_RETURN_ON_ERROR(read_register(0x19, &mute), TAG, "Read test DAC mute");
    ESP_RETURN_ON_ERROR(read_register(0x27, &left_mix), TAG, "Read test left DAC mixer");
    ESP_RETURN_ON_ERROR(read_register(0x2a, &right_mix), TAG, "Read test right DAC mixer");
    ESP_LOGI(TAG, "Tone test: outputs=0x%02x mute=%u mixer=%02x/%02x headphone=%d%% speaker=%s level=%d",
             power, (mute >> 2) & 1U, left_mix, right_mix, volume, speaker_muted ? "muted" : "enabled",
             speaker_level);
    static const int16_t wave[] = {
        0, 1294, 2500, 3536, 4330, 4830, 5000, 4830, 4330, 3536, 2500, 1294,
        0, -1294, -2500, -3536, -4330, -4830, -5000, -4830, -4330, -3536, -2500, -1294,
    };
    enum { TONE_BLOCKS = 12, GAP_BLOCKS = 6, TEST_BLOCKS = 2 * TONE_BLOCKS + GAP_BLOCKS };
    const headphones_stats_t before = headphones_stats();
    unsigned phase = 0;
    for (unsigned block = 0; block < TEST_BLOCKS; ++block) {
        int16_t pcm[FC_PCM_SAMPLES];
        const bool silent = block >= TONE_BLOCKS && block < TONE_BLOCKS + GAP_BLOCKS;
        const unsigned step = block < TONE_BLOCKS ? 1 : 2;
        for (unsigned i = 0; i < FC_PCM_SAMPLES; ++i) {
            pcm[i] = silent ? 0 : wave[phase];
            phase = (phase + step) % (sizeof(wave) / sizeof(wave[0]));
        }
        ESP_RETURN_ON_FALSE(xQueueSend(blocks, pcm, pdMS_TO_TICKS(80)) == pdPASS, ESP_ERR_TIMEOUT,
                            TAG, "Tone test queue");
        if (block == TONE_BLOCKS / 2) observe_i2s_pins();
    }
    vTaskDelay(pdMS_TO_TICKS(120));
    const headphones_stats_t after = headphones_stats();
    ESP_LOGI(TAG, "Tone test complete: I2S blocks=%u nonzero=%u errors=%u",
             after.written - before.written, after.nonzero - before.nonzero, after.errors - before.errors);
    return after.written - before.written == TEST_BLOCKS && after.errors == before.errors ? ESP_OK : ESP_FAIL;
}

void headphones_submit(const int16_t pcm[FC_PCM_SAMPLES])
{
    if (xQueueSend(blocks, pcm, 0) != pdPASS) atomic_fetch_add(&dropped, 1);
}

void headphones_discard_pending(void)
{
    xQueueReset(blocks);
}

void headphones_adjust(int step)
{
    int next = volume + step;
    if (next < 0) next = 0;
    if (next > MAX_VOLUME) next = MAX_VOLUME;
    if (next == volume) return;
    esp_err_t err = next ? set_output_gain(HEADPHONE_GAIN, headphone_gain[next / VOLUME_STEP]) : ESP_OK;
    if (err == ESP_OK && (!next || !volume)) {
        err = write_register(DAC_POWER, SPEAKER_OUTPUTS | (next ? HEADPHONE_OUTPUTS : 0));
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Headphone volume: %s", esp_err_to_name(err));
        return;
    }
    volume = next;
    ESP_LOGI(TAG, "Headphone volume %d%%", next);
}

static void speaker_apply(int level, bool muted)
{
    esp_err_t err = ESP_OK;
    if (!muted && (speaker_muted || level != speaker_level)) {
        err = set_output_gain(SPEAKER_GAIN, speaker_gain[level]);
    }
    if (err == ESP_OK && muted != speaker_muted) err = board_speaker_set(!muted);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Speaker control: %s", esp_err_to_name(err));
        return;
    }
    speaker_level = level;
    speaker_muted = muted;
    ESP_LOGI(TAG, "Speaker %s (level %d/%d)", muted ? "muted" : "enabled", level, FC_SPEAKER_MAX_LEVEL);
}

void speaker_adjust(int direction)
{
    if (speaker_muted && direction > 0) {
        speaker_apply(speaker_level, false);
        return;
    }
    const int next = speaker_level + direction;
    if (next >= 1 && next <= FC_SPEAKER_MAX_LEVEL) speaker_apply(next, speaker_muted);
}

void speaker_toggle_mute(void)
{
    speaker_apply(speaker_level, !speaker_muted);
}

speaker_state_t speaker_state(void)
{
    return (speaker_state_t){.level = speaker_level, .muted = speaker_muted};
}

headphones_stats_t headphones_stats(void)
{
    return (headphones_stats_t){atomic_load(&written), atomic_load(&nonzero_blocks),
                                atomic_load(&dropped), atomic_load(&errors)};
}
