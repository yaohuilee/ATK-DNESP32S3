#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "board_checks.h"
#include "net_radio.h"
#include "screen.h"
#include "video_bench.h"
#include "wifi_station.h"

enum {
    XL_INPUT1 = 0x01, XL_OUTPUT0 = 0x02, XL_OUTPUT1 = 0x03,
    XL_CONFIG0 = 0x06, XL_CONFIG1 = 0x07,
    AMP = 1 << 2, BEEP = 1 << 3, CAM_PWDN = 1 << 4, CAM_RESET = 1 << 5,
    LCD_RESET = 1 << 2, LCD_BACKLIGHT = 1 << 3,
    GPIO_BOOT = GPIO_NUM_0, GPIO_USER_LED = GPIO_NUM_1, KEY2_INDEX = 2, KEY3_INDEX = 3,
    SAMPLE_RATE = 24000, FRAMES = SAMPLE_RATE / 100,
    AUDIO_BLOCKS = 52, DEBOUNCE_US = 25000, PAGE_HOLD_US = 700000,
    WHITE = 0xffff, NAVY = 0x10c5, BLUE = 0x0352, GREEN = 0x04ca,
    RED = 0xa9a5, YELLOW = 0xfd40,
};

typedef enum { READY, ACTIVE, SENT, FAILED } test_state_t;

typedef struct {
    bool pressed;
    bool sample;
    int64_t changed_at;
} button_t;

static const char *TAG = "selftest";
static const char *const button_labels[] = {"KEY0 BEEP", "KEY1 SPEAKER", "KEY2 LED", "KEY3", "BOOT"};
static i2c_master_dev_handle_t expander;
static i2s_chan_handle_t speaker, microphone;
static uint8_t output0 = 0xff & ~CAM_RESET;
static uint8_t output1 = 0xff & ~(LCD_RESET | LCD_BACKLIGHT);
static int16_t pcm[FRAMES][2];
static unsigned current_page = CHECK_PAGE_KEYS;
static test_state_t test_states[2];
static bool microphone_running;
static int mic_peak;
static char extra_rows[SCREEN_ROWS][SCREEN_TEXT_BYTES];

static esp_err_t write_reg(i2c_master_dev_handle_t device, uint8_t reg, uint8_t value)
{
    const uint8_t data[] = {reg, value};
    return i2c_master_transmit(device, data, sizeof(data), 20);
}

static esp_err_t set_output(uint8_t reg, uint8_t *shadow, uint8_t mask, bool high)
{
    const uint8_t next = high ? *shadow | mask : *shadow & ~mask;
    esp_err_t err = write_reg(expander, reg, next);
    if (err == ESP_OK) {
        *shadow = next;
    }
    return err;
}

static esp_err_t add_i2c_device(i2c_master_bus_handle_t bus, uint8_t address,
                                i2c_master_dev_handle_t *device)
{
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = address,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(bus, &config, device);
}

static esp_err_t expander_init(i2c_master_bus_handle_t bus)
{
    ESP_RETURN_ON_ERROR(add_i2c_device(bus, 0x20, &expander), TAG, "XL9555 address");
    // Set output latches before switching the pins to outputs to avoid a beep or a flash.
    ESP_RETURN_ON_ERROR(write_reg(expander, XL_OUTPUT0, output0), TAG, "XL9555 output 0");
    ESP_RETURN_ON_ERROR(write_reg(expander, XL_OUTPUT1, output1), TAG, "XL9555 output 1");
    ESP_RETURN_ON_ERROR(write_reg(expander, XL_CONFIG0, (uint8_t)~(AMP | BEEP | CAM_PWDN | CAM_RESET)),
                        TAG, "XL9555 config 0");
    ESP_RETURN_ON_ERROR(write_reg(expander, XL_CONFIG1, (uint8_t)~(LCD_RESET | LCD_BACKLIGHT)), TAG, "XL9555 config 1");
    vTaskDelay(pdMS_TO_TICKS(30));
    ESP_RETURN_ON_ERROR(set_output(XL_OUTPUT1, &output1, LCD_RESET, true), TAG, "LCD reset release");
    vTaskDelay(pdMS_TO_TICKS(120));
    return ESP_OK;
}

static void check_camera(void)
{
    esp_err_t err = set_output(XL_OUTPUT0, &output0, CAM_PWDN, false);
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(20));
        err = set_output(XL_OUTPUT0, &output0, CAM_RESET, true);
    }
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(30));
        board_checks_camera();
    } else {
        ESP_LOGE(TAG, "Camera reset or power control: %s", esp_err_to_name(err));
    }
    set_output(XL_OUTPUT0, &output0, CAM_RESET, false);
    set_output(XL_OUTPUT0, &output0, CAM_PWDN, true);
}

static esp_err_t speaker_init(i2c_master_bus_handle_t bus)
{
    i2c_master_dev_handle_t codec;
    ESP_RETURN_ON_ERROR(add_i2c_device(bus, 0x10, &codec), TAG, "ES8388 address");

    // The codec runs as an I2S slave with 16-bit Philips slots and MCLK at 256 fs.
    ESP_RETURN_ON_ERROR(write_reg(codec, 0x00, 0x80), TAG, "ES8388 reset");
    ESP_RETURN_ON_ERROR(write_reg(codec, 0x00, 0x00), TAG, "ES8388 reset release");
    vTaskDelay(pdMS_TO_TICKS(100));
    static const uint8_t codec_config[][2] = {
        {0x01, 0x58}, {0x01, 0x50}, // Analog references
        {0x02, 0xf3}, {0x02, 0xf0}, {0x03, 0x09}, {0x00, 0x06},
        {0x04, 0x00}, {0x08, 0x00}, {0x2b, 0x80}, // Outputs off, clock slave
        {0x09, 0x88}, {0x0a, 0x00}, {0x0c, 0x4c}, {0x0d, 0x02}, // MIC via LIN1/RIN1
        {0x10, 0x00}, {0x11, 0x00},
        {0x17, 0x18}, {0x18, 0x02}, // 16-bit I2S, 256 fs
        {0x1a, 0x00}, {0x1b, 0x00}, {0x27, 0xb8}, {0x2a, 0xb8},
        {0x02, 0x00}, {0x04, 0x3c}, // Enable ADC/DAC and both headphone/speaker outputs
        {0x2e, 0x12}, {0x2f, 0x12}, {0x30, 0x18}, {0x31, 0x18},
        {0x19, 0x02}, // DAC unmute with soft ramp
    };
    for (size_t i = 0; i < sizeof(codec_config) / sizeof(codec_config[0]); ++i) {
        ESP_RETURN_ON_ERROR(write_reg(codec, codec_config[i][0], codec_config[i][1]),
                            TAG, "ES8388 register 0x%02x", codec_config[i][0]);
    }

    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = 4;
    channel.dma_frame_num = FRAMES;
    channel.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&channel, &speaker, &microphone), TAG, "I2S channels");

    const i2s_std_config_t stream = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_3, .bclk = GPIO_NUM_46, .ws = GPIO_NUM_9,
            .dout = GPIO_NUM_10, .din = GPIO_NUM_14,
        },
    };
    esp_err_t err = i2s_channel_init_std_mode(speaker, &stream);
    if (err == ESP_OK) {
        err = i2s_channel_init_std_mode(microphone, &stream);
    }
    if (err != ESP_OK) {
        i2s_del_channel(speaker);
        i2s_del_channel(microphone);
        speaker = NULL;
        microphone = NULL;
    }
    return err;
}

static esp_err_t set_microphone(bool enabled)
{
    if (!microphone || microphone_running == enabled) {
        return ESP_OK;
    }
    // TX is the full-duplex clock master. Run it silently during microphone capture.
    esp_err_t err;
    if (enabled) {
        err = i2s_channel_enable(speaker);
        if (err == ESP_OK) {
            err = i2s_channel_enable(microphone);
            if (err != ESP_OK) {
                i2s_channel_disable(speaker);
            }
        }
    } else {
        err = i2s_channel_disable(microphone);
        if (err == ESP_OK) {
            microphone_running = false;
            err = i2s_channel_disable(speaker);
        }
    }
    if (err == ESP_OK) {
        microphone_running = enabled;
    } else {
        ESP_LOGE(TAG, "Microphone %s: %s", enabled ? "start" : "stop", esp_err_to_name(err));
    }
    return err;
}

static void sample_microphone(void)
{
    size_t bytes = 0;
    if (i2s_channel_read(microphone, pcm, sizeof(pcm), &bytes, 20) != ESP_OK || bytes != sizeof(pcm)) {
        mic_peak = -1;
        return;
    }
    int peak = 0;
    for (unsigned i = 0; i < FRAMES; ++i) {
        for (unsigned slot = 0; slot < 2; ++slot) {
            const int value = pcm[i][slot];
            const int magnitude = value < 0 ? -value : value;
            if (magnitude > peak) {
                peak = magnitude;
            }
        }
    }
    if (peak > mic_peak) {
        mic_peak = peak;
    }
}

static esp_err_t speaker_block(unsigned block)
{
    // Silence before/after the tones lets the amplifier settle and the last DMA blocks drain.
    const unsigned start = block < 26 ? 6 : 26;
    const bool tone = (block >= 6 && block < 22) || (block >= 26 && block < 44);
    const unsigned tone_frames = (start == 6 ? 16 : 18) * FRAMES;
    const float step = 6.2831853f * (start == 6 ? 800.0f : 1200.0f) / SAMPLE_RATE;
    for (unsigned i = 0; i < FRAMES; ++i) {
        int16_t sample = 0;
        if (tone) {
            const unsigned pos = (block - start) * FRAMES + i;
            // Both pitches have a whole number of periods per DMA block.
            const unsigned edge = pos < tone_frames / 2 ? pos : tone_frames - 1 - pos;
            const float gain = edge < FRAMES ? (float)edge / FRAMES : 1.0f;
            sample = (int16_t)(5000.0f * gain * sinf(step * i));
        }
        pcm[i][0] = pcm[i][1] = sample;
    }
    size_t written = 0;
    const esp_err_t err = i2s_channel_write(speaker, pcm, sizeof(pcm), &written, 100);
    return err == ESP_OK && written != sizeof(pcm) ? ESP_ERR_INVALID_SIZE : err;
}

static void draw_button(unsigned index, bool pressed)
{
    static const char *const captions[] = {"KEY0  蜂鸣器", "KEY1  扬声器和耳机", "KEY2  红灯", "KEY3  翻页键", "BOOT  启动键"};
    char text[SCREEN_TEXT_BYTES];
    snprintf(text, sizeof(text), "%s    %s", captions[index], pressed ? "按下" : "松开");
    ESP_ERROR_CHECK(screen_line(index + 1, text, WHITE, pressed ? GREEN : NAVY));
}

static void draw_test(bool is_speaker, test_state_t state)
{
    test_states[is_speaker] = state;
    if (current_page != CHECK_PAGE_KEYS) {
        return;
    }
    static const char *const status[] = {"待测试", "测试中", "已发送", "故障"};
    char text[SCREEN_TEXT_BYTES];
    snprintf(text, sizeof(text), "%s  %s", is_speaker ? "双音输出" : "蜂鸣脉冲", status[state]);
    ESP_ERROR_CHECK(screen_line(is_speaker ? 7 : 6, text,
                               state == ACTIVE ? YELLOW : WHITE,
                               state == FAILED ? RED : BLUE));
}

static void draw_keys_page(const button_t *buttons, bool key_read_failed)
{
    ESP_ERROR_CHECK(screen_line(0, key_read_failed ? "1/8  按键总线故障" : "1/8  DNESP32S3 基础自检",
                               WHITE, key_read_failed ? RED : BLUE));
    for (unsigned i = 0; i < sizeof(button_labels) / sizeof(button_labels[0]); ++i) {
        draw_button(i, buttons[i].pressed);
    }
    draw_test(false, test_states[false]);
    draw_test(true, test_states[true]);
    static const char *const notes[] = {
        "红灯随 KEY2 按住点亮", "蓝灯为电源指示", "RESET 复位  BOOT 读取按键",
        "左口 UART  右口 USB/JTAG", "", "",
    };
    for (unsigned i = 0; i < sizeof(notes) / sizeof(notes[0]); ++i) {
        ESP_ERROR_CHECK(screen_line(8 + i, notes[i], WHITE, NAVY));
    }
    ESP_ERROR_CHECK(screen_line(SCREEN_ROWS - 1, "长按 KEY3 切换页面", WHITE, BLUE));
}

static void draw_extra_page(bool force)
{
    for (unsigned row = 0; row < SCREEN_ROWS; ++row) {
        char text[sizeof(extra_rows[0])];
        if (row == SCREEN_ROWS - 1) {
            snprintf(text, sizeof(text), "%s", "长按 KEY3 切换页面");
        } else if (current_page == CHECK_PAGE_RECEIVER) {
            net_radio_row(row, text, sizeof(text));
        } else if (current_page == CHECK_PAGE_VIDEO) {
            video_bench_row(row, text, sizeof(text));
        } else if (current_page == CHECK_PAGE_SENSORS && row == 6) {
            if (microphone_running && mic_peak >= 0) {
                snprintf(text, sizeof(text), "麦克风峰值  %d", mic_peak);
            } else {
                snprintf(text, sizeof(text), "%s", microphone_running || !microphone ? "麦克风故障" : "麦克风暂歇");
            }
            mic_peak = 0;
        } else {
            board_checks_row(current_page, row, text, sizeof(text));
        }
        if (force || strcmp(text, extra_rows[row]) != 0) {
            const bool section = row == 0 || row == SCREEN_ROWS - 1 ||
                                 (current_page == CHECK_PAGE_RADIO && (row == 1 || row == 7));
            ESP_ERROR_CHECK(screen_line(row, text, WHITE, section ? BLUE : NAVY));
            strcpy(extra_rows[row], text);
        }
    }
}

static bool start_radio_output(void)
{
    if (!speaker || set_microphone(false) != ESP_OK || i2s_channel_enable(speaker) != ESP_OK) {
        ESP_LOGE(TAG, "Radio audio channel unavailable");
        return false;
    }
    if (set_output(XL_OUTPUT0, &output0, AMP, false) == ESP_OK && net_radio_start(speaker)) {
        return true;
    }
    set_output(XL_OUTPUT0, &output0, AMP, true);
    i2s_channel_disable(speaker);
    return false;
}

static void stop_radio_output(void)
{
    net_radio_stop();
    set_output(XL_OUTPUT0, &output0, AMP, true);
}

static bool video_command_received(void)
{
    static const char command[] = "video";
    static unsigned length;
    uint8_t bytes[24];
    bool requested = false;
    const int count = usb_serial_jtag_read_bytes(bytes, sizeof(bytes), 0);
    for (int i = 0; i < count; ++i) {
        const uint8_t value = bytes[i];
        if (value == '\r' || value == '\n') {
            requested |= length == sizeof(command) - 1;
            length = 0;
        } else if (length < sizeof(command) - 1 && value == command[length]) {
            ++length;
        } else {
            length = sizeof(command); // Ignore the remainder of an invalid command line.
        }
    }
    return requested;
}

static bool update_button(button_t *button, bool sample, int64_t now)
{
    if (button->sample != sample) {
        button->sample = sample;
        button->changed_at = now;
    }
    if (button->pressed == sample || now - button->changed_at < DEBOUNCE_US) {
        return false;
    }
    button->pressed = sample;
    return true;
}

void app_main(void)
{
    const i2c_master_bus_config_t i2c = {
        .i2c_port = I2C_NUM_0, .sda_io_num = GPIO_NUM_41, .scl_io_num = GPIO_NUM_42,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    ESP_ERROR_CHECK(i2c_new_master_bus(&i2c, &bus));
    ESP_ERROR_CHECK(expander_init(bus));
    ESP_ERROR_CHECK(gpio_set_direction(GPIO_BOOT, GPIO_MODE_INPUT));
    ESP_ERROR_CHECK(gpio_pullup_en(GPIO_BOOT));
    // Set the output latch high before enabling the active-low LED output.
    ESP_ERROR_CHECK(gpio_set_level(GPIO_USER_LED, 1));
    ESP_ERROR_CHECK(gpio_set_direction(GPIO_USER_LED, GPIO_MODE_OUTPUT));
    ESP_ERROR_CHECK(screen_init());

    const esp_err_t audio_init = speaker_init(bus);
    if (audio_init != ESP_OK) {
        ESP_LOGE(TAG, "Speaker init failed: %s", esp_err_to_name(audio_init));
    }
    board_checks_init(bus);
    ESP_ERROR_CHECK(wifi_station_init());

    button_t buttons[sizeof(button_labels) / sizeof(button_labels[0])] = {0};
    test_states[true] = audio_init == ESP_OK ? READY : FAILED;
    bool radio_audio = false;
    if (audio_init == ESP_OK && net_radio_provisioned()) {
        current_page = CHECK_PAGE_RECEIVER;
        radio_audio = start_radio_output();
        draw_extra_page(true);
    } else {
        draw_keys_page(buttons, false);
    }
    ESP_ERROR_CHECK(set_output(XL_OUTPUT1, &output1, LCD_BACKLIGHT, true));
    ESP_LOGI(TAG, "KEY0: buzzer. KEY1: speaker/headphones. KEY2: red LED. Hold KEY3 to change pages.");

    int64_t beep_until = 0;
    unsigned block = AUDIO_BLOCKS;
    bool key_read_failed = false;
    bool page_key_handled = false;
    bool usb_video_pending = false;
    int64_t next_page_update = 0;
    usb_serial_jtag_driver_config_t usb = {.rx_buffer_size = 128, .tx_buffer_size = 1024};
    const bool usb_control = usb_serial_jtag_driver_install(&usb) == ESP_OK;
    if (usb_control) {
        usb_serial_jtag_vfs_use_driver();
        ESP_LOGI(TAG, "USB test command ready: video");
    }
    for (;;) {
        const int64_t now = esp_timer_get_time();
        board_checks_poll();
        if (radio_audio && !net_radio_busy()) {
            set_output(XL_OUTPUT0, &output0, AMP, true);
            i2s_channel_disable(speaker);
            radio_audio = false;
        }
        if (usb_control && video_command_received() && !video_bench_running()) {
            usb_video_pending = true;
        }
        if (usb_video_pending && !beep_until && block == AUDIO_BLOCKS) {
            if (current_page != CHECK_PAGE_VIDEO) {
                if (current_page == CHECK_PAGE_RECEIVER && radio_audio) {
                    stop_radio_output();
                }
                set_microphone(false);
                current_page = CHECK_PAGE_VIDEO;
                draw_extra_page(true);
            }
            if (!radio_audio) {
                usb_video_pending = false;
                video_bench_start();
                next_page_update = 0;
            }
        }
        if (beep_until && now >= beep_until) {
            const esp_err_t err = set_output(XL_OUTPUT0, &output0, BEEP, true);
            if (err == ESP_OK) {
                beep_until = 0;
                draw_test(false, SENT);
                ESP_LOGI(TAG, "Buzzer pulse sent");
            } else {
                ESP_LOGE(TAG, "Buzzer off failed: %s", esp_err_to_name(err));
                draw_test(false, FAILED);
                beep_until = now + 100000;
            }
        }

        uint8_t input;
        const uint8_t reg = XL_INPUT1;
        const esp_err_t keys_err = i2c_master_transmit_receive(expander, &reg, 1, &input, 1, 20);
        if ((keys_err != ESP_OK) != key_read_failed) {
            key_read_failed = keys_err != ESP_OK;
            if (current_page == CHECK_PAGE_KEYS) {
                draw_keys_page(buttons, key_read_failed);
            }
            if (key_read_failed) {
                ESP_LOGE(TAG, "Key read failed: %s", esp_err_to_name(keys_err));
            }
        }
        for (unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
            const bool boot = i == 4;
            if (!boot && keys_err != ESP_OK) {
                continue;
            }
            const bool sample = boot ? gpio_get_level(GPIO_BOOT) == 0 : !(input & (0x80 >> i));
            if (!update_button(&buttons[i], sample, now)) {
                continue;
            }
            if (i == KEY2_INDEX) {
                ESP_ERROR_CHECK(gpio_set_level(GPIO_USER_LED, !sample));
                ESP_LOGI(TAG, "Red LED GPIO1 set to %s", sample ? "LOW" : "HIGH");
            }
            if (current_page == CHECK_PAGE_KEYS) {
                draw_button(i, sample);
            }
            ESP_LOGI(TAG, "%s %s", button_labels[i], sample ? "pressed" : "released");
            if (!sample || beep_until || block < AUDIO_BLOCKS) {
                continue;
            }
            if (current_page == CHECK_PAGE_VIDEO) {
                if (i == KEY2_INDEX) {
                    if (video_bench_running()) {
                        video_bench_stop();
                        draw_extra_page(true);
                    } else {
                        video_bench_start();
                        next_page_update = 0;
                    }
                }
                continue;
            }
            if (current_page == CHECK_PAGE_RECEIVER) {
                if (i == 0 || i == 1) {
                    net_radio_adjust(i == 0 ? -10 : 10);
                } else if (boot) {
                    net_radio_next_station();
                } else if (i == KEY2_INDEX) {
                    if (radio_audio) {
                        stop_radio_output();
                    } else if (audio_init == ESP_OK) {
                        radio_audio = start_radio_output();
                    }
                }
                next_page_update = 0;
                continue;
            }
            if (i == 0) {
                const esp_err_t err = set_output(XL_OUTPUT0, &output0, BEEP, false);
                if (err == ESP_OK) {
                    beep_until = esp_timer_get_time() + 180000;
                } else {
                    ESP_LOGE(TAG, "Buzzer on failed: %s", esp_err_to_name(err));
                }
                draw_test(false, err == ESP_OK ? ACTIVE : FAILED);
            } else if (i == 1 && audio_init == ESP_OK && !radio_audio) {
                esp_err_t err = set_microphone(false);
                if (err == ESP_OK) {
                    err = i2s_channel_enable(speaker);
                }
                if (err == ESP_OK) {
                    err = set_output(XL_OUTPUT0, &output0, AMP, false);
                    if (err != ESP_OK) {
                        i2s_channel_disable(speaker);
                    }
                }
                if (err == ESP_OK) {
                    block = 0;
                } else {
                    ESP_LOGE(TAG, "Speaker start failed: %s", esp_err_to_name(err));
                }
                draw_test(true, err == ESP_OK ? ACTIVE : FAILED);
            } else if (i == KEY2_INDEX) {
                board_checks_key2(current_page);
                next_page_update = 0;
            } else if (boot && current_page == CHECK_PAGE_ACCESSORIES) {
                check_camera();
                next_page_update = 0;
            }
        }

        if (!buttons[KEY3_INDEX].pressed) {
            page_key_handled = false;
        } else if (!page_key_handled && !beep_until && block == AUDIO_BLOCKS &&
                   now - buttons[KEY3_INDEX].changed_at >= PAGE_HOLD_US) {
            page_key_handled = true;
            if (current_page == CHECK_PAGE_RECEIVER && radio_audio) {
                stop_radio_output();
            }
            if (current_page == CHECK_PAGE_VIDEO && video_bench_running()) {
                video_bench_stop();
            }
            current_page = (current_page + 1) % CHECK_PAGE_COUNT;
            ESP_LOGI(TAG, "Check page %u", current_page + 1);
            board_checks_page_enter(current_page);
            set_microphone(current_page == CHECK_PAGE_SENSORS && !radio_audio);
            if (current_page == CHECK_PAGE_RECEIVER && audio_init == ESP_OK && !radio_audio) {
                radio_audio = start_radio_output();
            }
            if (current_page == CHECK_PAGE_KEYS) {
                draw_keys_page(buttons, key_read_failed);
            } else {
                draw_extra_page(true);
                next_page_update = esp_timer_get_time() + 400000;
            }
        }

        if (current_page == CHECK_PAGE_VIDEO && video_bench_running()) {
            if (video_bench_step()) {
                draw_extra_page(true);
            }
            continue;
        }
        if (block < AUDIO_BLOCKS) {
            const esp_err_t play = speaker_block(block++);
            if (play != ESP_OK || block == AUDIO_BLOCKS) {
                const esp_err_t mute = set_output(XL_OUTPUT0, &output0, AMP, true);
                const esp_err_t stop = i2s_channel_disable(speaker);
                block = AUDIO_BLOCKS;
                const bool sent = play == ESP_OK && mute == ESP_OK && stop == ESP_OK;
                draw_test(true, sent ? SENT : FAILED);
                ESP_LOG_LEVEL(sent ? ESP_LOG_INFO : ESP_LOG_ERROR, TAG,
                              "Speaker tone: %s (I2S %s, amp %s, stop %s)",
                              sent ? "sent" : "failed", esp_err_to_name(play),
                              esp_err_to_name(mute), esp_err_to_name(stop));
            }
        } else if (current_page == CHECK_PAGE_SENSORS && !beep_until && microphone && !radio_audio) {
            if (set_microphone(true) == ESP_OK) {
                sample_microphone();
            } else {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (current_page != CHECK_PAGE_KEYS && !beep_until && block == AUDIO_BLOCKS && now >= next_page_update) {
            draw_extra_page(false);
            next_page_update = esp_timer_get_time() + 400000;
        }
    }
}
