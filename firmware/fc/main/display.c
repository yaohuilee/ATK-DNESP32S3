#include "display.h"

#include <stdatomic.h>
#include <string.h>
#include "board_io.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

enum {
    LCD_CS = 21, LCD_DC = 40, FIRST_STRIPE_ROWS = 16, SECOND_STRIPE_ROWS = 32, STRIPE_ROWS = 48,
    LCD_ROW_BYTES = FC_WIDTH * sizeof(uint16_t), DMA_BYTES = STRIPE_ROWS * LCD_ROW_BYTES,
};
static const char *const TAG = "FC_LCD";
static spi_device_handle_t spi_device;
static uint16_t *dma[2];
static atomic_uint brightness = FC_BRIGHTNESS_LEVELS;

unsigned display_brightness_level(void)
{
    return atomic_load(&brightness);
}

uint16_t display_dim_rgb565(uint16_t color, unsigned level)
{
    const unsigned round = FC_BRIGHTNESS_LEVELS / 2;
    const unsigned red = ((color >> 11) * level + round) / FC_BRIGHTNESS_LEVELS;
    const unsigned green = (((color >> 5) & 63) * level + round) / FC_BRIGHTNESS_LEVELS;
    const unsigned blue = ((color & 31) * level + round) / FC_BRIGHTNESS_LEVELS;
    return (red << 11) | (green << 5) | blue;
}

void display_brightness_adjust(int direction)
{
    const int next = (int)display_brightness_level() + direction;
    if (next < 1 || next > FC_BRIGHTNESS_LEVELS) return;
    atomic_store(&brightness, next);
    ESP_LOGI(TAG, "Screen brightness %d%% (fixed backlight)", next * 100 / FC_BRIGHTNESS_LEVELS);
}

static esp_err_t initialize_panel(void)
{
    vTaskDelay(pdMS_TO_TICKS(30));
    ESP_RETURN_ON_ERROR(board_lcd_reset(true), TAG, "Release LCD reset");
    vTaskDelay(pdMS_TO_TICKS(120));

    esp_lcd_panel_io_handle_t io;
    esp_lcd_panel_handle_t panel;
    const esp_lcd_panel_io_spi_config_t panel_io = {
        .dc_gpio_num = LCD_DC, .cs_gpio_num = LCD_CS, .pclk_hz = 20000000,
        .lcd_cmd_bits = 8, .lcd_param_bits = 8, .trans_queue_depth = 1,
    };
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = -1, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB, .bits_per_pixel = 16,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi(SPI2_HOST, &panel_io, &io), TAG, "Panel bus");
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(io, &panel_config, &panel), TAG, "ST7789");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "Panel init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(panel, true), TAG, "Panel inversion");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(panel, true), TAG, "Landscape");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(panel, true, false), TAG, "Orientation");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), TAG, "Panel on");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_del(panel), TAG, "Release panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_del(io), TAG, "Release panel bus");
    return ESP_OK;
}

static esp_err_t command(uint8_t code)
{
    gpio_set_level(LCD_DC, 0);
    spi_transaction_t transfer = {.length = 8, .tx_data = {code},
        .flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_CS_KEEP_ACTIVE};
    return spi_device_polling_transmit(spi_device, &transfer);
}

static esp_err_t address(uint8_t code, unsigned start, unsigned end)
{
    ESP_RETURN_ON_ERROR(command(code), TAG, "Set LCD address");
    gpio_set_level(LCD_DC, 1);
    spi_transaction_t transfer = {.length = 32, .flags = SPI_TRANS_USE_TXDATA,
        .tx_data = {start >> 8, start & 0xff, end >> 8, end & 0xff}};
    return spi_device_polling_transmit(spi_device, &transfer);
}

static esp_err_t full_screen_window(void)
{
    ESP_RETURN_ON_ERROR(spi_device_acquire_bus(spi_device, portMAX_DELAY), TAG, "Acquire LCD bus");
    esp_err_t err = address(LCD_CMD_CASET, 0, FC_WIDTH - 1);
    if (err == ESP_OK) {
        err = address(LCD_CMD_RASET, 0, FC_HEIGHT - 1);
    }
    spi_device_release_bus(spi_device);
    return err;
}

static void prepare_stripe(uint16_t *target, const void *pixels, const uint16_t *palette,
                           unsigned first_row, unsigned rows)
{
    if (palette) {
        const uint8_t *source = pixels;
        for (unsigned row = 0; row < rows; ++row) {
            display_expand_nes_row((uint32_t *)(target + row * FC_WIDTH),
                                   source + (first_row + row) * FC_NES_WIDTH, palette);
        }
    } else if (pixels) {
        memcpy(target, (const uint16_t *)pixels + first_row * FC_WIDTH, rows * LCD_ROW_BYTES);
    }
}

static esp_err_t write_pixels(const void *pixels, const uint16_t *palette)
{
    // Only the first stripe must be prepared before SPI starts.
    unsigned rows = FIRST_STRIPE_ROWS;
    prepare_stripe(dma[0], pixels, palette, 0, rows);
    ESP_RETURN_ON_ERROR(spi_device_acquire_bus(spi_device, portMAX_DELAY), TAG, "Acquire game frame");
    esp_err_t err = command(LCD_CMD_RAMWR);
    gpio_set_level(LCD_DC, 1);
    for (unsigned y = 0, i = 0; y < FC_HEIGHT && err == ESP_OK; i ^= 1) {
        const unsigned next = y + rows;
        const unsigned remaining = FC_HEIGHT - next;
        // The second copy must fit within the shorter first SPI transfer.
        const unsigned limit = y == 0 ? SECOND_STRIPE_ROWS : STRIPE_ROWS;
        const unsigned next_rows = remaining < limit ? remaining : limit;
        spi_transaction_t transfer = {.length = rows * LCD_ROW_BYTES * 8, .tx_buffer = dma[i],
            .flags = next < FC_HEIGHT ? SPI_TRANS_CS_KEEP_ACTIVE : 0};
        err = spi_device_polling_start(spi_device, &transfer, portMAX_DELAY);
        if (err == ESP_OK) {
            if (next < FC_HEIGHT) prepare_stripe(dma[i ^ 1], pixels, palette, next, next_rows);
            err = spi_device_polling_end(spi_device, portMAX_DELAY);
        }
        y = next;
        rows = next_rows;
    }
    spi_device_release_bus(spi_device);
    return err;
}

esp_err_t display_init(void)
{
    const spi_bus_config_t bus = {
        .sclk_io_num = 12, .mosi_io_num = 11, .miso_io_num = -1,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = DMA_BYTES,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "SPI2");
    ESP_RETURN_ON_ERROR(initialize_panel(), TAG, "Board display");
    ESP_RETURN_ON_ERROR(gpio_set_direction(LCD_DC, GPIO_MODE_OUTPUT), TAG, "LCD D/C");
    const spi_device_interface_config_t config = {
        .clock_speed_hz = 80000000, .spics_io_num = LCD_CS, .queue_size = 1,
        .flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_NO_DUMMY,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(SPI2_HOST, &config, &spi_device), TAG, "SPI LCD");
    int khz;
    size_t max_transfer;
    ESP_RETURN_ON_ERROR(spi_device_get_actual_freq(spi_device, &khz), TAG, "Read SPI clock");
    ESP_RETURN_ON_ERROR(spi_bus_get_max_transaction_len(SPI2_HOST, &max_transfer), TAG, "DMA limit");
    ESP_RETURN_ON_FALSE(khz == 80000 && max_transfer >= DMA_BYTES,
                        ESP_ERR_NOT_SUPPORTED, TAG, "Required SPI operating point unavailable");
    for (unsigned i = 0; i < 2; ++i) {
        dma[i] = heap_caps_aligned_alloc(16, DMA_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        ESP_RETURN_ON_FALSE(dma[i], ESP_ERR_NO_MEM, TAG, "DMA stripe");
        memset(dma[i], 0, DMA_BYTES);
    }
    ESP_RETURN_ON_ERROR(full_screen_window(), TAG, "Full screen");
    ESP_RETURN_ON_ERROR(write_pixels(NULL, NULL), TAG, "Clear LCD");
    ESP_RETURN_ON_ERROR(board_backlight_set(true), TAG, "Backlight on");
    ESP_LOGI(TAG, "SPI %d kHz, viewport %ux%u, DMA first %u lines, then up to %u; fixed backlight, brightness 100%%",
             khz, FC_WIDTH, FC_HEIGHT, FIRST_STRIPE_ROWS, STRIPE_ROWS);
    return ESP_OK;
}

esp_err_t display_frame(const uint16_t *pixels)
{
    return write_pixels(pixels, NULL);
}

esp_err_t display_indexed_frame(const uint8_t *pixels, const uint16_t *palette)
{
    return write_pixels(pixels, palette);
}
