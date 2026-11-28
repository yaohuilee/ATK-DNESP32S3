#include "board_checks.h"
#include "external_temp.h"
#include "radio_check.h"

#include <inttypes.h>
#include <stdio.h>
#include "driver/gpio.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_rx.h"
#include "driver/rmt_tx.h"
#include "driver/sdspi_host.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_attr.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

static const char *TAG = "board_checks";
static i2c_master_dev_handle_t optical, motion, eeprom;
static esp_err_t optical_status, motion_status, eeprom_status, flash_status;
static esp_err_t ir_rx_status, ir_tx_status, sd_status, adc_status;
static uint16_t light, proximity, infrared;
static bool proximity_valid, infrared_valid, psram_ok, ir_tx_tried, sd_tried;
static bool optical_configured, motion_configured;
static int16_t acceleration[3];
static uint32_t flash_bytes, ir_frames;
static uint8_t motion_id;
static int adc_raw;
static uint16_t camera_id;
static bool camera_tried;
static adc_oneshot_unit_handle_t adc;
static rmt_channel_handle_t ir_rx;
static QueueHandle_t ir_events;
static rmt_symbol_word_t ir_symbols[64];

static esp_err_t reg_read(i2c_master_dev_handle_t device, uint8_t reg, void *out, size_t size)
{
    return i2c_master_transmit_receive(device, &reg, 1, out, size, 20);
}

static esp_err_t reg_write(i2c_master_dev_handle_t device, uint8_t reg, uint8_t value)
{
    const uint8_t pair[] = {reg, value};
    return i2c_master_transmit(device, pair, sizeof(pair), 20);
}

static i2c_master_dev_handle_t attach(i2c_master_bus_handle_t bus, uint8_t address)
{
    i2c_master_dev_handle_t dev = NULL;
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = address, .scl_speed_hz = 100000,
    };
    const esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C attach 0x%02x: %s", address, esp_err_to_name(err));
    }
    return dev;
}

static uint16_t read_camera_id(i2c_master_bus_handle_t bus, uint8_t address)
{
    if (i2c_master_probe(bus, address, 20) != ESP_OK) {
        return 0;
    }
    i2c_master_dev_handle_t sensor = attach(bus, address);
    if (!sensor) {
        return 0;
    }
    uint8_t id[2];
    esp_err_t err;
    if (address == 0x30) {
        err = reg_write(sensor, 0xff, 1); // OV2640 sensor register bank
        if (err == ESP_OK) {
            err = reg_read(sensor, 0x0a, &id[0], 1);
        }
        if (err == ESP_OK) {
            err = reg_read(sensor, 0x0b, &id[1], 1);
        }
    } else {
        const uint8_t reg[] = {0x30, 0x0a}; // OV5640 ID at 0x300a and 0x300b
        err = i2c_master_transmit_receive(sensor, reg, sizeof(reg), id, sizeof(id), 20);
    }
    i2c_master_bus_rm_device(sensor);
    return err == ESP_OK ? ((uint16_t)id[0] << 8) | id[1] : 0;
}

void board_checks_camera(void)
{
    camera_tried = true;
    camera_id = 0;
    const i2c_master_bus_config_t config = {
        .i2c_port = I2C_NUM_1, .sda_io_num = GPIO_NUM_39, .scl_io_num = GPIO_NUM_38,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7, .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    if (i2c_new_master_bus(&config, &bus) == ESP_OK) {
        camera_id = read_camera_id(bus, 0x30);
        if ((camera_id >> 8) != 0x26) {
            camera_id = read_camera_id(bus, 0x3c);
        }
        i2c_del_master_bus(bus);
    }
    ESP_LOGI(TAG, "Camera sensor ID 0x%04x", camera_id);
}

static esp_err_t init_motion(void)
{
    if (!motion) {
        return ESP_ERR_NOT_FOUND;
    }
    const struct { uint8_t reg; uint8_t value; unsigned delay_ms; } setup[] = {
        {0x36, 0xb6, 20}, {0x36, 0x00, 20}, {0x0f, 0x04, 0},
        {0x10, 0x00, 0}, {0x11, 0x84, 20},
    };
    for (unsigned i = 0; i < sizeof(setup) / sizeof(*setup); ++i) {
        esp_err_t err = reg_write(motion, setup[i].reg, setup[i].value);
        if (err != ESP_OK) {
            return err;
        }
        if (setup[i].delay_ms) {
            vTaskDelay(pdMS_TO_TICKS(setup[i].delay_ms));
        }
    }
    const esp_err_t err = reg_read(motion, 0, &motion_id, 1);
    return err == ESP_OK && (motion_id & 0xf0) != 0x90 ? ESP_ERR_INVALID_RESPONSE : err;
}

static bool test_psram(void)
{
    if (esp_psram_get_size() == 0) {
        return false;
    }
    const size_t words = 4096 / sizeof(uint32_t);
    uint32_t *memory = heap_caps_malloc(words * sizeof(*memory), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!memory) {
        return false;
    }
    volatile uint32_t *probe = memory;
    for (size_t i = 0; i < words; ++i) {
        probe[i] = 0xa5a55a5a ^ (uint32_t)i;
    }
    bool ok = true;
    for (size_t i = 0; i < words; ++i) {
        if (probe[i] != (0xa5a55a5a ^ (uint32_t)i)) {
            ok = false;
            break;
        }
    }
    heap_caps_free(memory);
    return ok;
}

static bool ir_received(rmt_channel_handle_t channel, const rmt_rx_done_event_data_t *data, void *context)
{
    (void)channel;
    BaseType_t wake = pdFALSE;
    const size_t count = data->num_symbols;
    xQueueSendFromISR(context, &count, &wake);
    return wake == pdTRUE;
}

static esp_err_t arm_ir(void)
{
    const rmt_receive_config_t cfg = {.signal_range_min_ns = 1000, .signal_range_max_ns = 12000000};
    return rmt_receive(ir_rx, ir_symbols, sizeof(ir_symbols), &cfg);
}

static esp_err_t start_ir(void)
{
    if (!ir_events) {
        return ESP_ERR_NO_MEM;
    }
    xQueueReset(ir_events);
    const rmt_rx_channel_config_t cfg = {
        .gpio_num = GPIO_NUM_2, .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 1000000, .mem_block_symbols = 64,
    };
    esp_err_t err = rmt_new_rx_channel(&cfg, &ir_rx);
    if (err != ESP_OK) {
        return err;
    }
    gpio_pullup_en(GPIO_NUM_2);
    const rmt_rx_event_callbacks_t callback = {.on_recv_done = ir_received};
    err = rmt_rx_register_event_callbacks(ir_rx, &callback, ir_events);
    if (err == ESP_OK) {
        err = rmt_enable(ir_rx);
        if (err == ESP_OK) {
            err = arm_ir();
            if (err != ESP_OK) {
                rmt_disable(ir_rx);
            }
        }
    }
    if (err != ESP_OK) {
        rmt_del_channel(ir_rx);
        ir_rx = NULL;
    }
    return err;
}

static esp_err_t send_ir(void)
{
    const rmt_tx_channel_config_t cfg = {
        .gpio_num = GPIO_NUM_8, .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 1000000, .mem_block_symbols = 64, .trans_queue_depth = 1,
    };
    rmt_channel_handle_t tx;
    esp_err_t err = rmt_new_tx_channel(&cfg, &tx);
    if (err != ESP_OK) {
        return err;
    }
    rmt_encoder_handle_t encoder = NULL;
    const rmt_copy_encoder_config_t encoder_cfg = {};
    const rmt_carrier_config_t carrier = {.frequency_hz = 38000, .duty_cycle = 0.33f};
    err = rmt_apply_carrier(tx, &carrier);
    if (err == ESP_OK) {
        err = rmt_new_copy_encoder(&encoder_cfg, &encoder);
    }
    if (err == ESP_OK) {
        err = rmt_enable(tx);
        if (err == ESP_OK) {
            // A distinct optical pulse train for bench testing the emitter.
            const rmt_symbol_word_t pulse[] = {
                {.level0 = 1, .duration0 = 9000, .level1 = 0, .duration1 = 4500},
                {.level0 = 1, .duration0 = 560, .level1 = 0, .duration1 = 560},
                {.level0 = 1, .duration0 = 560, .level1 = 0, .duration1 = 1690},
                {.level0 = 1, .duration0 = 560, .level1 = 0, .duration1 = 560},
                {.level0 = 1, .duration0 = 560, .level1 = 0, .duration1 = 100},
            };
            const rmt_transmit_config_t send = {0};
            err = rmt_transmit(tx, encoder, pulse, sizeof(pulse), &send);
            if (err == ESP_OK) {
                err = rmt_tx_wait_all_done(tx, 100);
            }
            rmt_disable(tx);
        }
    }
    if (encoder) {
        rmt_del_encoder(encoder);
    }
    rmt_del_channel(tx);
    gpio_reset_pin(GPIO_NUM_8);
    return err;
}

static esp_err_t test_sd(void)
{
    // GPIO2 is shared with the remote receiver. Release it while testing the card.
    if (ir_rx) {
        esp_err_t stop = rmt_disable(ir_rx);
        if (stop != ESP_OK) {
            return stop;
        }
        stop = rmt_del_channel(ir_rx);
        if (stop != ESP_OK) {
            rmt_enable(ir_rx);
            ir_rx_status = arm_ir();
            return stop;
        }
        ir_rx = NULL;
    }

    esp_err_t err = sdspi_host_init();
    if (err == ESP_OK) {
        sdspi_device_config_t cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
        cfg.host_id = SPI2_HOST;
        cfg.gpio_cs = GPIO_NUM_2;
        sdspi_dev_handle_t device;
        err = sdspi_host_init_device(&cfg, &device);
        if (err == ESP_OK) {
            sdmmc_host_t host = SDSPI_HOST_DEFAULT();
            host.slot = device;
            sdmmc_card_t card;
            err = sdmmc_card_init(&host, &card);
            if (err == ESP_OK) {
                DMA_ATTR static uint8_t sector[512];
                err = card.csd.sector_size == sizeof(sector) ? sdmmc_read_sectors(&card, sector, 0, 1)
                                                            : ESP_ERR_INVALID_SIZE;
            }
            const esp_err_t remove = sdspi_host_remove_device(device);
            if (err == ESP_OK) {
                err = remove;
            }
        }
    }
    ir_rx_status = start_ir();
    return err;
}

void board_checks_init(i2c_master_bus_handle_t bus)
{
    optical = attach(bus, 0x1e);
    motion = attach(bus, 0x12);
    eeprom = attach(bus, 0x50);

    optical_status = optical ? reg_write(optical, 0, 4) : ESP_ERR_NOT_FOUND;
    motion_status = init_motion();
    if (optical_status == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(50));
        optical_status = reg_write(optical, 0, 3);
    }
    optical_configured = optical_status == ESP_OK;
    motion_configured = motion_status == ESP_OK;
    uint8_t data;
    eeprom_status = eeprom ? reg_read(eeprom, 0, &data, 1) : ESP_ERR_NOT_FOUND;
    flash_status = esp_flash_get_physical_size(NULL, &flash_bytes);
    psram_ok = test_psram();

    ir_events = xQueueCreate(1, sizeof(size_t));
    ir_rx_status = start_ir();
    const adc_oneshot_unit_init_cfg_t adc_cfg = {.unit_id = ADC_UNIT_1};
    adc_status = adc_oneshot_new_unit(&adc_cfg, &adc);
    ESP_LOGI(TAG, "AP3216C=%s QMA6100P=%s ID=0x%02x EEPROM=%s IR_RX=%s PSRAM=%s",
             esp_err_to_name(optical_status), esp_err_to_name(motion_status), motion_id,
             esp_err_to_name(eeprom_status), esp_err_to_name(ir_rx_status), psram_ok ? "OK" : "ERROR");
}

void board_checks_poll(void)
{
    external_temp_poll();
    size_t count;
    if (ir_rx && xQueueReceive(ir_events, &count, 0) == pdTRUE) {
        // The supplied NEC remote and the test emitter both use a 9 ms / 4.5 ms header.
        if (count >= 4 && ir_symbols[0].duration0 >= 8000 && ir_symbols[0].duration0 <= 10000 &&
            ir_symbols[0].duration1 >= 3500 && ir_symbols[0].duration1 <= 5500) {
            ++ir_frames;
            ESP_LOGI(TAG, "IR RX frame %" PRIu32 " with %u symbols", ir_frames, (unsigned)count);
        }
        ir_rx_status = arm_ir();
    }
}

void board_checks_page_enter(unsigned page)
{
    if (page == CHECK_PAGE_ACCESSORIES && adc) {
        const adc_oneshot_chan_cfg_t cfg = {.bitwidth = ADC_BITWIDTH_DEFAULT, .atten = ADC_ATTEN_DB_12};
        adc_status = adc_oneshot_config_channel(adc, ADC_CHANNEL_7, &cfg); // GPIO8
    }
}

void board_checks_key2(unsigned page)
{
    if (page == CHECK_PAGE_IO) {
        ir_tx_tried = true;
        ir_tx_status = send_ir();
        ESP_LOGI(TAG, "IR TX: %s", esp_err_to_name(ir_tx_status));
    } else if (page == CHECK_PAGE_ACCESSORIES) {
        sd_tried = true;
        sd_status = test_sd();
        ESP_LOGI(TAG, "TF read: %s; IR RX resume: %s", esp_err_to_name(sd_status), esp_err_to_name(ir_rx_status));
    } else if (page == CHECK_PAGE_TEMP) {
        external_temp_start();
    } else if (page == CHECK_PAGE_RADIO) {
        radio_check_start();
    }
}

static void sample_optical(void)
{
    uint8_t data[6];
    for (unsigned i = 0; i < sizeof(data); ++i) {
        optical_status = reg_read(optical, 0x0a + i, &data[i], 1);
        if (optical_status != ESP_OK) {
            return;
        }
    }
    light = ((uint16_t)data[3] << 8) | data[2];
    infrared = ((uint16_t)data[1] << 2) | (data[0] & 3);
    proximity = ((uint16_t)(data[5] & 0x3f) << 4) | (data[4] & 0x0f);
    infrared_valid = (data[0] & 0x80) == 0;
    proximity_valid = (data[4] & 0x40) == 0;
}

void board_checks_row(unsigned page, unsigned row, char *text, size_t size)
{
    if (page == CHECK_PAGE_TEMP) {
        external_temp_row(row, text, size);
        return;
    }
    if (page == CHECK_PAGE_RADIO) {
        radio_check_row(row, text, size);
        return;
    }
    if (row >= 7) {
        const char *detail = "";
        if (row == 8) {
            detail = page == CHECK_PAGE_SENSORS ? "遮光、移动或说话观察读数" :
                     page == CHECK_PAGE_IO ? "对准接收头按遥控器" : "插入附件后再按键测试";
        } else if (row == 9) {
            detail = page == CHECK_PAGE_SENSORS ? "AP3216C 光照及接近" :
                     page == CHECK_PAGE_IO ? "发送为 38 kHz 测试脉冲" : "读卡期间暂歇红外接收";
        } else if (row == 10 && page == CHECK_PAGE_SENSORS) {
            snprintf(text, size, "QMA6100P 芯片 ID  %02X", motion_id);
            return;
        }
        snprintf(text, size, "%s", detail);
        return;
    }
    const char *label = "";
    if (page == CHECK_PAGE_SENSORS) {
        if (row == 0) {
            if (optical_configured) {
                sample_optical();
            }
            if (motion_configured) {
                uint8_t data[6];
                motion_status = reg_read(motion, 1, data, sizeof(data));
                if (motion_status == ESP_OK) {
                    for (unsigned i = 0; i < 3; ++i) {
                        acceleration[i] = (int16_t)(((uint16_t)data[i * 2 + 1] << 8) | (data[i * 2] & 0xfc)) / 4;
                    }
                }
            }
            label = "2/8  传感器原始读数";
        } else if (row == 1 && optical_status == ESP_OK) {
            snprintf(text, size, "环境光  %u", light);
            return;
        } else if (row == 2 && optical_status == ESP_OK && proximity_valid) {
            snprintf(text, size, "接近  %u", proximity);
            return;
        } else if (row == 3 && optical_status == ESP_OK && infrared_valid) {
            snprintf(text, size, "红外强度  %u", infrared);
            return;
        } else if (row == 4 && motion_status == ESP_OK) {
            snprintf(text, size, "三轴  X%+d  Y%+d  Z%+d", acceleration[0], acceleration[1], acceleration[2]);
            return;
        } else if (row == 5) {
            label = eeprom_status == ESP_OK ? "EEPROM 读取成功" : "EEPROM 读取故障";
        } else {
            static const char *const fallback[] = {"", "光照读取故障", "接近读数无效", "红外读数无效", "三轴读取故障", "", ""};
            label = fallback[row];
        }
    } else if (page == CHECK_PAGE_IO) {
        if (row == 1 && ir_rx_status == ESP_OK) {
            snprintf(text, size, "红外接收  %" PRIu32 " 帧", ir_frames);
            return;
        }
        if (row == 4 && flash_status == ESP_OK) {
            snprintf(text, size, "Flash 容量  %" PRIu32 " MiB", flash_bytes / 1048576);
            return;
        }
        switch (row) {
        case 0: label = "3/8  红外与存储"; break;
        case 1: label = "红外接收故障"; break;
        case 2: label = !ir_tx_tried ? "红外发送待测" : ir_tx_status == ESP_OK ? "红外脉冲已发出" : "红外发送故障"; break;
        case 3: label = "P3 短接 2-3  KEY2 发送"; break;
        case 4: label = "Flash 读取故障"; break;
        case 5: label = psram_ok ? "PSRAM 4 KiB 读写通过" : "PSRAM 测试故障"; break;
        case 6: label = "USB 支持串口和 JTAG"; break;
        }
    } else if (page == CHECK_PAGE_ACCESSORIES) {
        switch (row) {
        case 0: label = "4/8  附件与扩展接口"; break;
        case 1: label = !sd_tried ? "TF 卡  KEY2 只读测试" : sd_status == ESP_OK ? "TF 卡扇区读取成功" : "TF 未插卡或读取失败"; break;
        case 2:
            if (adc && adc_status == ESP_OK) {
                adc_status = adc_oneshot_read(adc, ADC_CHANNEL_7, &adc_raw);
                if (adc_status == ESP_OK) {
                    snprintf(text, size, "RV1  P3 短接 1-2  ADC %d", adc_raw);
                    return;
                }
            }
            label = "RV1 读取故障";
            break;
        case 3: label = "BOOT 读取摄像头 ID"; break;
        case 4:
            label = !camera_tried ? "支持 OV2640 / OV5640" : (camera_id >> 8) == 0x26 ? "OV2640 识别成功" :
                    camera_id == 0x5640 ? "OV5640 识别成功" : "摄像头未识别";
            break;
        case 5: label = "RGB LCD 排线扩展口"; break;
        case 6: label = "ATK 串口扩展模块"; break;
        }
    }
    snprintf(text, size, "%s", label);
}
