#include "external_temp.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

enum { PIN = GPIO_NUM_0 };
enum temp_result { WAITING, CONVERTING, DS18B20, DHT11, NO_REPLY, BUS_LOW, INVALID };
static const char *TAG = "external_temp";
static portMUX_TYPE timing = portMUX_INITIALIZER_UNLOCKED;
static enum temp_result result;
static int64_t conversion_at, last_request_at;
static int temperature_tenths, humidity_tenths;

static void release_pin(void)
{
    gpio_set_level(PIN, 1);
    gpio_set_direction(PIN, GPIO_MODE_INPUT);
    gpio_pullup_en(PIN);
}

static void enable_pin(void)
{
    gpio_set_level(PIN, 1);
    gpio_set_direction(PIN, GPIO_MODE_INPUT_OUTPUT_OD);
    gpio_pullup_en(PIN);
}

static bool ow_reset(void)
{
    gpio_set_level(PIN, 0);
    esp_rom_delay_us(500);
    gpio_set_level(PIN, 1);
    esp_rom_delay_us(70);
    const bool present = !gpio_get_level(PIN);
    esp_rom_delay_us(430);
    return present && gpio_get_level(PIN);
}

static void ow_write(uint8_t value)
{
    for (unsigned bit = 0; bit < 8; ++bit, value >>= 1) {
        gpio_set_level(PIN, 0);
        const unsigned low = (value & 1) ? 6 : 60;
        esp_rom_delay_us(low);
        gpio_set_level(PIN, 1);
        esp_rom_delay_us(70 - low);
    }
}

static uint8_t ow_read(void)
{
    uint8_t value = 0;
    for (unsigned bit = 0; bit < 8; ++bit) {
        gpio_set_level(PIN, 0);
        esp_rom_delay_us(3);
        gpio_set_level(PIN, 1);
        esp_rom_delay_us(10);
        value |= gpio_get_level(PIN) << bit;
        esp_rom_delay_us(57);
    }
    return value;
}

static uint8_t ow_crc(const uint8_t *bytes, size_t count)
{
    uint8_t crc = 0;
    for (size_t i = 0; i < count; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) ? 0x8c : 0);
        }
    }
    return crc;
}

static bool wait_level(int level, unsigned timeout_us)
{
    const int64_t until = esp_timer_get_time() + timeout_us;
    while (gpio_get_level(PIN) != level) {
        if (esp_timer_get_time() >= until) {
            return false;
        }
    }
    return true;
}

static enum temp_result read_dht(void)
{
    uint8_t bytes[5] = {0};
    gpio_set_level(PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(30));
    portENTER_CRITICAL(&timing);
    gpio_set_level(PIN, 1);
    esp_rom_delay_us(15);
    bool ok = wait_level(0, 120) && wait_level(1, 120) && wait_level(0, 120);
    for (unsigned bit = 0; ok && bit < 40; ++bit) {
        ok = wait_level(1, 100);
        const int64_t start = esp_timer_get_time();
        ok = ok && wait_level(0, 120);
        bytes[bit / 8] = (bytes[bit / 8] << 1) | (esp_timer_get_time() - start > 45);
    }
    portEXIT_CRITICAL(&timing);
    if (!ok) {
        return NO_REPLY;
    }
    if ((uint8_t)(bytes[0] + bytes[1] + bytes[2] + bytes[3]) != bytes[4] ||
        bytes[0] == 0 || bytes[0] > 100 || bytes[1] > 9 || bytes[3] > 9) {
        return INVALID;
    }
    humidity_tenths = bytes[0] * 10 + bytes[1];
    temperature_tenths = ((bytes[2] & 0x7f) * 10 + bytes[3]) * ((bytes[2] & 0x80) ? -1 : 1);
    return DHT11;
}

void external_temp_start(void)
{
    const int64_t now = esp_timer_get_time();
    if (result == CONVERTING || (last_request_at && now - last_request_at < 2000000)) {
        return;
    }
    last_request_at = now;
    if (!gpio_get_level(PIN)) {
        result = BUS_LOW;
        return;
    }
    enable_pin();
    portENTER_CRITICAL(&timing);
    const bool present = ow_reset();
    if (present) {
        ow_write(0xcc); // Skip ROM: the board socket accepts one sensor.
        ow_write(0x44);
    }
    portEXIT_CRITICAL(&timing);
    if (present) {
        conversion_at = esp_timer_get_time() + 800000;
        result = CONVERTING;
    } else {
        result = read_dht();
        ESP_LOGI(TAG, "DHT11 result %d, temperature %d, humidity %d (tenths)",
                 result, temperature_tenths, humidity_tenths);
    }
    release_pin();
}

void external_temp_poll(void)
{
    if (result != CONVERTING || esp_timer_get_time() < conversion_at) {
        return;
    }
    if (!gpio_get_level(PIN)) {
        result = BUS_LOW;
        return;
    }
    uint8_t bytes[9];
    enable_pin();
    portENTER_CRITICAL(&timing);
    const bool present = ow_reset();
    if (present) {
        ow_write(0xcc);
        ow_write(0xbe);
        for (unsigned i = 0; i < sizeof(bytes); ++i) {
            bytes[i] = ow_read();
        }
    }
    portEXIT_CRITICAL(&timing);
    release_pin();
    if (!present) {
        result = NO_REPLY;
    } else if (bytes[7] != 0x10 || ow_crc(bytes, sizeof(bytes) - 1) != bytes[sizeof(bytes) - 1]) {
        result = INVALID;
    } else {
        const int16_t raw = (int16_t)(((uint16_t)bytes[1] << 8) | bytes[0]);
        temperature_tenths = raw * 10 / 16;
        result = DS18B20;
    }
    ESP_LOGI(TAG, "DS18B20 result %d, temperature %d tenths C", result, temperature_tenths);
}

void external_temp_row(unsigned row, char *text, size_t size)
{
    static const char *const results[] = {
        "按 KEY2 开始测试", "DS18B20 转换中", "DS18B20 校验通过", "DHT11 校验通过",
        "传感器未响应", "GPIO0 为低  松开 BOOT", "数据校验失败",
    };
    const char *label = "";
    switch (row) {
    case 0: label = "5/8  外接温湿度"; break;
    case 1: label = results[result]; break;
    case 2:
        if (result == DHT11 || result == DS18B20) {
            const int magnitude = temperature_tenths < 0 ? -temperature_tenths : temperature_tenths;
            snprintf(text, size, "温度  %s%d.%d °C", temperature_tenths < 0 ? "-" : "", magnitude / 10, magnitude % 10);
            return;
        }
        break;
    case 3:
        if (result == DHT11) {
            snprintf(text, size, "湿度  %d.%d %%", humidity_tenths / 10, humidity_tenths % 10);
            return;
        }
        break;
    case 4: label = "P5 短接 3-5  数据 GPIO0"; break;
    case 5: label = "测试期间松开 BOOT"; break;
    case 6: label = "关电安装 DHT11 或 DS18B20"; break;
    case 8: label = "DHT11 测温湿度"; break;
    case 9: label = "DS18B20 只测温度"; break;
    }
    snprintf(text, size, "%s", label);
}
