#include "board_io.h"

#include "driver/i2c_master.h"
#include "esp_check.h"

enum {
    INPUT0 = 0x00, OUTPUT0 = 0x02, OUTPUT1 = 0x03, CONFIG0 = 0x06, CONFIG1 = 0x07,
    SPEAKER = 1 << 2, BUZZER = 1 << 3, LCD_RESET = 1 << 2, LCD_BACKLIGHT = 1 << 3,
};
static const char *const TAG = "FC_BOARD";
static i2c_master_dev_handle_t expander;
static uint8_t lcd_pins = (uint8_t)~(LCD_RESET | LCD_BACKLIGHT);

static esp_err_t write_port(uint8_t reg, uint8_t value)
{
    const uint8_t packet[] = {reg, value};
    return i2c_master_transmit(expander, packet, sizeof(packet), 20);
}

esp_err_t board_speaker_set(bool enabled)
{
    const uint8_t outputs = enabled ? (uint8_t)~SPEAKER : 0xff;
    const uint8_t input = INPUT0;
    uint8_t pins;
    esp_err_t err = write_port(OUTPUT0, outputs);
    if (err == ESP_OK) err = i2c_master_transmit_receive(expander, &input, 1, &pins, 1, 20);
    ESP_RETURN_ON_ERROR(err, TAG, "Speaker amp write/read");
    ESP_RETURN_ON_FALSE((pins & (SPEAKER | BUZZER)) == (outputs & (SPEAKER | BUZZER)),
                        ESP_ERR_INVALID_RESPONSE, TAG, "Unexpected sound pin levels");
    return ESP_OK;
}

esp_err_t board_io_init(void)
{
    i2c_master_bus_handle_t bus;
    const i2c_master_bus_config_t i2c = {
        .i2c_port = I2C_NUM_0, .sda_io_num = GPIO_NUM_41, .scl_io_num = GPIO_NUM_42,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    const i2c_device_config_t xl = {.dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x20, .scl_speed_hz = 100000};
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c, &bus), TAG, "I2C");
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &xl, &expander), TAG, "XL9555");
    // Load the safe output levels before changing pin direction.
    ESP_RETURN_ON_ERROR(write_port(OUTPUT0, 0xff), TAG, "Mute amp and buzzer");
    ESP_RETURN_ON_ERROR(write_port(CONFIG0, (uint8_t)~(SPEAKER | BUZZER)), TAG, "Sound pin directions");
    ESP_RETURN_ON_ERROR(board_speaker_set(false), TAG, "Verify amp muted");
    ESP_RETURN_ON_ERROR(write_port(OUTPUT1, lcd_pins), TAG, "Hold LCD reset and keep backlight off");
    return write_port(CONFIG1, (uint8_t)~(LCD_RESET | LCD_BACKLIGHT));
}

static esp_err_t lcd_set(uint8_t mask, bool enabled)
{
    const uint8_t next = enabled ? lcd_pins | mask : lcd_pins & ~mask;
    const esp_err_t err = write_port(OUTPUT1, next);
    if (err == ESP_OK) lcd_pins = next;
    return err;
}

esp_err_t board_lcd_reset(bool released)
{
    return lcd_set(LCD_RESET, released);
}

esp_err_t board_backlight_set(bool enabled)
{
    return lcd_set(LCD_BACKLIGHT, enabled);
}
