#include "screen.h"

#include <stddef.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

enum { WIDTH = SCREEN_WIDTH, ROW_HEIGHT = 16, VIDEO_ROWS = 80, LCD_CS = 21, LCD_DC = 40,
       MARGIN = 8, GLYPH_BYTES = 34 };
static const char *TAG = "screen";
static esp_lcd_panel_handle_t panel;
static esp_lcd_panel_io_handle_t io;
static unsigned current_hz;
static SemaphoreHandle_t transfer_done;
static DMA_ATTR uint16_t pixels[WIDTH * ROW_HEIGHT];
static uint16_t *video_pixels;
static unsigned video_rows;
static spi_device_handle_t video_spi;

extern const uint8_t font_start[] asm("_binary_font16_bin_start");
extern const uint8_t font_end[] asm("_binary_font16_bin_end");

static bool color_sent(esp_lcd_panel_io_handle_t io,
                       esp_lcd_panel_io_event_data_t *event, void *context)
{
    (void)io;
    (void)event;
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(context, &wake);
    return wake == pdTRUE;
}

static void close_panel(void)
{
    if (panel) {
        esp_lcd_panel_del(panel);
        panel = NULL;
    }
    if (io) {
        esp_lcd_panel_io_del(io);
        io = NULL;
    }
}

static esp_err_t open_panel(unsigned hz)
{
    const esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = LCD_DC, .cs_gpio_num = LCD_CS, .pclk_hz = hz,
        .lcd_cmd_bits = 8, .lcd_param_bits = 8, .trans_queue_depth = 1,
        .on_color_trans_done = color_sent, .user_ctx = transfer_done,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &io), TAG, "LCD panel IO");

    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = -1,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(io, &panel_config, &panel), TAG, "ST7789");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "ST7789 init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(panel, true), TAG, "ST7789 inversion");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(panel, true), TAG, "ST7789 landscape");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(panel, true, false), TAG, "ST7789 orientation");
    return esp_lcd_panel_disp_on_off(panel, true);
}

esp_err_t screen_set_clock(unsigned hz)
{
    if (current_hz == hz && panel) {
        return ESP_OK;
    }
    close_panel();
    const esp_err_t err = open_panel(hz);
    if (err == ESP_OK) {
        current_hz = hz;
        return ESP_OK;
    }
    close_panel();
    current_hz = 0;
    if (hz != SCREEN_DEFAULT_HZ && open_panel(SCREEN_DEFAULT_HZ) == ESP_OK) {
        current_hz = SCREEN_DEFAULT_HZ;
    }
    return err;
}

esp_err_t screen_init(void)
{
    transfer_done = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(transfer_done, ESP_ERR_NO_MEM, TAG, "display semaphore");
    const spi_bus_config_t spi = {
        .sclk_io_num = 12, .mosi_io_num = 11, .miso_io_num = 13,
        .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = WIDTH * VIDEO_ROWS * sizeof(*pixels),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &spi, SPI_DMA_CH_AUTO), TAG, "LCD SPI");
    return screen_set_clock(SCREEN_DEFAULT_HZ);
}

static esp_err_t send_rows(unsigned y, unsigned rows, const uint16_t *buffer)
{
    ESP_RETURN_ON_ERROR(esp_lcd_panel_draw_bitmap(panel, 0, y, WIDTH, y + rows, buffer), TAG, "LCD draw");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(transfer_done, pdMS_TO_TICKS(500)) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "LCD DMA completion");
    return ESP_OK;
}

static esp_err_t send_video_command(uint8_t command, bool keep_cs)
{
    gpio_set_level(LCD_DC, 0);
    spi_transaction_t tx = {.length = 8, .tx_data = {command},
        .flags = SPI_TRANS_USE_TXDATA | (keep_cs ? SPI_TRANS_CS_KEEP_ACTIVE : 0)};
    return spi_device_polling_transmit(video_spi, &tx);
}

static esp_err_t set_video_window(uint8_t command, unsigned end)
{
    esp_err_t err = send_video_command(command, true);
    if (err != ESP_OK) {
        return err;
    }
    gpio_set_level(LCD_DC, 1);
    spi_transaction_t tx = {.length = 32, .flags = SPI_TRANS_USE_TXDATA,
        .tx_data = {0, 0, end >> 8, end & 0xff}};
    return spi_device_polling_transmit(video_spi, &tx);
}

esp_err_t screen_video_open(unsigned hz, unsigned *stripe_rows, int *clock_khz)
{
    if (!video_pixels) {
        size_t max_bytes;
        ESP_RETURN_ON_ERROR(spi_bus_get_max_transaction_len(SPI2_HOST, &max_bytes), TAG, "Video DMA limit");
        const unsigned max_rows = max_bytes / (WIDTH * sizeof(*video_pixels));
        for (unsigned rows = max_rows < VIDEO_ROWS ? max_rows : VIDEO_ROWS; rows >= ROW_HEIGHT; rows /= 2) {
            video_pixels = heap_caps_aligned_alloc(16, 2 * WIDTH * rows * sizeof(*video_pixels),
                                                   MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
            if (video_pixels) {
                video_rows = rows;
                break;
            }
        }
    }
    if (!video_pixels) {
        return ESP_ERR_NO_MEM;
    }
    if (video_spi) {
        ESP_RETURN_ON_ERROR(spi_bus_remove_device(video_spi), TAG, "Remove video SPI device");
        video_spi = NULL;
    }
    close_panel();
    current_hz = 0;
    ESP_RETURN_ON_ERROR(gpio_set_direction(LCD_DC, GPIO_MODE_OUTPUT), TAG, "LCD D/C");
    const spi_device_interface_config_t config = {
        .clock_speed_hz = hz, .spics_io_num = LCD_CS, .queue_size = 1,
        .flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_NO_DUMMY,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(SPI2_HOST, &config, &video_spi), TAG, "Video SPI device");
    ESP_RETURN_ON_ERROR(spi_device_get_actual_freq(video_spi, clock_khz), TAG, "Video SPI clock");
    *stripe_rows = video_rows;

    // The ordinary LCD driver has already set landscape orientation and RGB565 mode.
    ESP_RETURN_ON_ERROR(spi_device_acquire_bus(video_spi, portMAX_DELAY), TAG, "Acquire video SPI");
    esp_err_t err = set_video_window(LCD_CMD_CASET, SCREEN_WIDTH - 1);
    if (err == ESP_OK) {
        err = set_video_window(LCD_CMD_RASET, SCREEN_HEIGHT - 1);
    }
    spi_device_release_bus(video_spi);
    return err;
}

esp_err_t screen_video_close(void)
{
    if (video_spi) {
        ESP_RETURN_ON_ERROR(spi_bus_remove_device(video_spi), TAG, "Close video SPI");
        video_spi = NULL;
    }
    heap_caps_free(video_pixels);
    video_pixels = NULL;
    video_rows = 0;
    return screen_set_clock(SCREEN_DEFAULT_HZ);
}

esp_err_t screen_frame(const uint8_t *rgb565_be)
{
    const size_t row_bytes = WIDTH * sizeof(*video_pixels);
    const size_t stripe_bytes = row_bytes * video_rows;
    uint16_t *buffers[] = {video_pixels, video_pixels + WIDTH * video_rows};
    memcpy(buffers[0], rgb565_be, stripe_bytes);
    ESP_RETURN_ON_ERROR(spi_device_acquire_bus(video_spi, portMAX_DELAY), TAG, "Acquire LCD frame");
    esp_err_t err = send_video_command(LCD_CMD_RAMWR, true);
    gpio_set_level(LCD_DC, 1);
    for (unsigned y = 0, i = 0; y < SCREEN_HEIGHT && err == ESP_OK; y += video_rows, i ^= 1) {
        const unsigned end = y + video_rows < SCREEN_HEIGHT ? y + video_rows : SCREEN_HEIGHT;
        spi_transaction_t tx = {.tx_buffer = buffers[i], .length = (end - y) * row_bytes * 8,
                                 .flags = end < SCREEN_HEIGHT ? SPI_TRANS_CS_KEEP_ACTIVE : 0};
        err = spi_device_polling_start(video_spi, &tx, portMAX_DELAY);
        if (err == ESP_OK) {
            if (end < SCREEN_HEIGHT) {
                const unsigned rows = SCREEN_HEIGHT - end < video_rows ? SCREEN_HEIGHT - end : video_rows;
                memcpy(buffers[i ^ 1], rgb565_be + end * row_bytes, rows * row_bytes);
            }
            err = spi_device_polling_end(video_spi, portMAX_DELAY);
        }
    }
    spi_device_release_bus(video_spi);
    return err;
}

static uint32_t next_codepoint(const char **text)
{
    const uint8_t lead = (uint8_t)*(*text)++;
    if (lead < 0x80) {
        return lead >= 0x20 && lead < 0x7f ? lead : '?';
    }
    const unsigned length = lead >= 0xc2 && lead <= 0xdf ? 2 :
                            lead >= 0xe0 && lead <= 0xef ? 3 :
                            lead >= 0xf0 && lead <= 0xf4 ? 4 : 0;
    if (!length) {
        return 0xfffd;
    }
    uint32_t code = lead & (0x7f >> length);
    const uint8_t *rest = (const uint8_t *)*text;
    for (unsigned i = 0; i < length - 1; ++i) {
        if ((rest[i] & 0xc0) != 0x80) {
            return 0xfffd;
        }
        code = (code << 6) | (rest[i] & 0x3f);
    }
    *text += length - 1;
    const uint32_t minimum[] = {0, 0, 0x80, 0x800, 0x10000};
    return code >= minimum[length] && code <= 0x10ffff && !(code >= 0xd800 && code <= 0xdfff) ? code : 0xfffd;
}

static const uint8_t *glyph(uint32_t code)
{
    size_t low = 0, high = ((uintptr_t)font_end - (uintptr_t)font_start) / GLYPH_BYTES;
    while (low < high) {
        const size_t middle = low + (high - low) / 2;
        const uint8_t *record = font_start + middle * GLYPH_BYTES;
        const uint32_t key = record[0] | ((uint32_t)record[1] << 8);
        if (key == code) {
            return record + 2;
        }
        if (key < code) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return NULL;
}

esp_err_t screen_line(unsigned row, const char *text, uint16_t foreground,
                      uint16_t background)
{
    ESP_RETURN_ON_FALSE(row < SCREEN_ROWS, ESP_ERR_INVALID_ARG, TAG, "LCD row out of range");
    // The ST7789 receives the high byte of each RGB565 pixel first.
    const uint16_t fg = __builtin_bswap16(foreground);
    const uint16_t bg = __builtin_bswap16(background);
    for (size_t i = 0; i < WIDTH * ROW_HEIGHT; ++i) {
        pixels[i] = bg;
    }

    for (unsigned x = MARGIN; *text;) {
        const uint32_t code = next_codepoint(&text);
        const unsigned cell = code < 0x80 ? 8 : 16;
        if (x + cell > WIDTH - MARGIN) {
            break;
        }
        const uint8_t *bits = glyph(code);
        if (!bits) {
            bits = glyph(0xfffd);
        }
        if (bits) {
            for (unsigned y = 0; y < ROW_HEIGHT; ++y) {
                const uint16_t mask = ((uint16_t)bits[y * 2] << 8) | bits[y * 2 + 1];
                for (unsigned column = 0; column < cell; ++column) {
                    if (mask & (0x8000U >> column)) {
                        pixels[y * WIDTH + x + column] = fg;
                    }
                }
            }
        }
        x += cell;
    }

    return send_rows(row * ROW_HEIGHT, ROW_HEIGHT, pixels);
}
