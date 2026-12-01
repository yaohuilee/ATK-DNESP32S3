#include "headphones.h"

#include <stdatomic.h>

#include "board_io.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

enum {
    DEFAULT_VOLUME = 20, MAX_VOLUME = 60, VOLUME_STEP = 5, DAC_PCM_GAIN = 60,
    DAC_POWER = 0x04, HEADPHONE_OUTPUTS = 0x30, SPEAKER_OUTPUTS = 0x0c,
    HEADPHONE_GAIN = 0x2e, SPEAKER_GAIN = 0x30, DEFAULT_SPEAKER_LEVEL = 2,
};
static const char *const TAG = "FC_PHONE";
static i2c_master_dev_handle_t codec;
static i2s_chan_handle_t tx;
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
        {0x03, 0xfc}, {0x00, 0x06}, {0x04, 0xc0}, {0x08, 0x00},
        {0x2b, 0x80}, {0x17, 0x18}, {0x18, 0x02}, {0x19, 0x06}, // 16-bit I2S, 256 fs, DAC muted
        {0x1a, 0x00}, {0x1b, 0x00}, {0x27, 0xb8}, {0x2a, 0xb8},
        {0x02, 0x00},
    };
    for (unsigned i = 0; i < sizeof(setup) / sizeof(setup[0]); ++i) {
        ESP_RETURN_ON_ERROR(write_register(setup[i][0], setup[i][1]),
                            TAG, "Codec register 0x%02x", setup[i][0]);
    }

    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = 4;
    channel.dma_frame_num = FC_PCM_SAMPLES / 2;
    channel.auto_clear_after_cb = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&channel, &tx, NULL), TAG, "I2S channel");
    const i2s_std_config_t stream = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(FC_PCM_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_3, .bclk = GPIO_NUM_46, .ws = GPIO_NUM_9,
            .dout = GPIO_NUM_10, .din = I2S_GPIO_UNUSED,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &stream), TAG, "I2S stereo");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "Enable I2S clocks and silence");
    ESP_RETURN_ON_ERROR(set_output_gain(HEADPHONE_GAIN, headphone_gain[volume / VOLUME_STEP]),
                        TAG, "Initial headphone gain");
    ESP_RETURN_ON_ERROR(set_output_gain(SPEAKER_GAIN, speaker_gain[speaker_level]),
                        TAG, "Initial speaker gain");
    // Leave the board amplifier gated off while the codec output settles.
    ESP_RETURN_ON_ERROR(write_register(DAC_POWER, HEADPHONE_OUTPUTS | SPEAKER_OUTPUTS),
                        TAG, "Enable analog outputs");
    vTaskDelay(pdMS_TO_TICKS(35));
    ESP_RETURN_ON_ERROR(write_register(0x19, 0x02), TAG, "DAC soft unmute");
    const uint8_t power_reg = DAC_POWER;
    uint8_t power;
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(codec, &power_reg, 1, &power, 1, 20),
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
