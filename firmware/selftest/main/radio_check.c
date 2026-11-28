#include "radio_check.h"
#include "wifi_station.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"

enum { TOP_COUNT = 5, BLE_WINDOW_MS = 5000, BLE_ADDRESS_LIMIT = 96, BLE_SYNCED = BIT0, BLE_DONE = BIT1 };
typedef enum { READY, SCANNING, DONE, FAILED } scan_status_t;

typedef struct {
    int8_t rssi;
    uint8_t channel;
    char name[33];
    uint8_t address[6];
    uint8_t address_type;
} scan_entry_t;

typedef struct {
    scan_status_t status;
    unsigned count;
    int strongest;
    bool has_rssi;
    bool count_limited;
    unsigned top_count;
    scan_entry_t top[TOP_COUNT];
} scan_result_t;

static const char *TAG = "radio_check";
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static bool running, ble_initialized;
static scan_result_t wifi, ble;
static scan_result_t ble_received;
static ble_addr_t ble_addresses[BLE_ADDRESS_LIMIT];
static int ble_reason;
static EventGroupHandle_t ble_events;

static void copy_name(char name[33], const uint8_t *bytes, size_t length)
{
    size_t end = length < 32 ? length : 32;
    if (end < length) {
        while (end > 0 && (bytes[end] & 0xc0) == 0x80) {
            --end;
        }
    }
    memcpy(name, bytes, end);
    name[end] = '\0';
}

static esp_err_t scan_wifi(scan_result_t *result)
{
    esp_err_t err = wifi_station_acquire();
    if (err != ESP_OK) {
        return err;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        wifi_station_release();
        return err;
    }
    const wifi_scan_config_t scan = {
        .show_hidden = true, .scan_type = WIFI_SCAN_TYPE_PASSIVE,
        .scan_time.passive = 300,
    };
    err = esp_wifi_scan_start(&scan, true);
    if (err == ESP_OK) {
        uint16_t count = 0;
        err = esp_wifi_scan_get_ap_num(&count);
        result->count = count;
        if (err == ESP_OK && count > 0) {
            // ESP-IDF returns APs in decreasing RSSI order and frees the scan list.
            wifi_ap_record_t strongest[TOP_COUNT];
            uint16_t capacity = TOP_COUNT;
            err = esp_wifi_scan_get_ap_records(&capacity, strongest);
            if (err == ESP_OK && capacity > 0) {
                result->top_count = capacity;
                result->has_rssi = true;
                result->strongest = strongest[0].rssi;
                for (unsigned i = 0; i < capacity; ++i) {
                    scan_entry_t *entry = &result->top[i];
                    entry->rssi = strongest[i].rssi;
                    entry->channel = strongest[i].primary;
                    copy_name(entry->name, strongest[i].ssid, strnlen((const char *)strongest[i].ssid, 32));
                    memcpy(entry->address, strongest[i].bssid, sizeof(entry->address));
                }
            }
        }
    }
    esp_wifi_clear_ap_list();
    const esp_err_t stopped = wifi_station_release();
    return err == ESP_OK ? stopped : err;
}

static void ble_synced(void)
{
    xEventGroupSetBits(ble_events, BLE_SYNCED);
}

static void ble_reset(int reason)
{
    xEventGroupClearBits(ble_events, BLE_SYNCED);
    ESP_LOGW(TAG, "NimBLE host reset: %d", reason);
}

static void ble_host(void *context)
{
    (void)context;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void read_ble_name(const uint8_t *data, size_t length, char name[33])
{
    while (length > 1 && data[0] && (size_t)data[0] + 1 <= length) {
        const size_t field = data[0];
        if (field > 1 && (data[1] == 0x08 || data[1] == 0x09)) {
            copy_name(name, data + 2, field - 1);
            if (data[1] == 0x09) {
                return;
            }
        }
        data += field + 1;
        length -= field + 1;
    }
}

static void rank_ble(const struct ble_gap_disc_desc *report)
{
    scan_entry_t *list = ble_received.top;
    const unsigned count = ble_received.top_count;
    unsigned index = 0;
    for (; index < count; ++index) {
        if (list[index].address_type == report->addr.type &&
            memcmp(list[index].address, report->addr.val, sizeof(report->addr.val)) == 0) {
            break;
        }
    }

    if (index == count) {
        if (report->rssi == 127) {
            return;
        }
        if (count == TOP_COUNT) {
            if (report->rssi <= list[count - 1].rssi) {
                return;
            }
            --index;
        } else {
            ++ble_received.top_count;
        }
        list[index] = (scan_entry_t){.rssi = report->rssi, .address_type = report->addr.type};
        memcpy(list[index].address, report->addr.val, sizeof(list[index].address));
    }

    char name[sizeof(list[index].name)] = {0};
    read_ble_name(report->data, report->length_data, name);
    if (name[0]) {
        memcpy(list[index].name, name, sizeof(name));
    }
    if (report->rssi != 127 && report->rssi > list[index].rssi) {
        list[index].rssi = report->rssi;
    }
    while (index > 0 && list[index].rssi > list[index - 1].rssi) {
        const scan_entry_t entry = list[index - 1];
        list[index - 1] = list[index];
        list[index--] = entry;
    }
    ble_received.strongest = list[0].rssi;
    ble_received.has_rssi = true;
}

static int ble_report(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event->type == BLE_GAP_EVENT_DISC) {
        const ble_addr_t *address = &event->disc.addr;
        unsigned index = 0;
        for (; index < ble_received.count; ++index) {
            if (ble_addresses[index].type == address->type &&
                memcmp(ble_addresses[index].val, address->val, sizeof(address->val)) == 0) {
                break;
            }
        }
        if (index == ble_received.count) {
            if (index < BLE_ADDRESS_LIMIT) {
                ble_addresses[ble_received.count++] = *address;
            } else {
                ble_received.count_limited = true;
            }
        }
        rank_ble(&event->disc);
    } else if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        ble_reason = event->disc_complete.reason;
        xEventGroupSetBits(ble_events, BLE_DONE);
    }
    return 0;
}

static bool scan_ble(scan_result_t *result)
{
    if (!ble_initialized) {
        if (!ble_events) {
            ble_events = xEventGroupCreate();
            if (!ble_events) {
                return false;
            }
        }
        const esp_err_t err = nimble_port_init();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "NimBLE init: %s", esp_err_to_name(err));
            return false;
        }
        ble_hs_cfg.sync_cb = ble_synced;
        ble_hs_cfg.reset_cb = ble_reset;
        ble_initialized = true;
        nimble_port_freertos_init(ble_host);
    }

    const EventBits_t ready = xEventGroupWaitBits(ble_events, BLE_SYNCED, pdFALSE, pdTRUE, pdMS_TO_TICKS(4000));
    if (!(ready & BLE_SYNCED) || ble_gap_disc_active()) {
        return false;
    }
    uint8_t address_type;
    int rc = ble_hs_util_ensure_addr(0);
    if (rc == 0) {
        rc = ble_hs_id_infer_auto(0, &address_type);
    }
    if (rc != 0) {
        ESP_LOGW(TAG, "NimBLE address: %d", rc);
        return false;
    }
    xEventGroupClearBits(ble_events, BLE_DONE);
    ble_received = (scan_result_t){0};
    ble_reason = 0;
    const struct ble_gap_disc_params params = {.passive = 1};
    rc = ble_gap_disc(address_type, BLE_WINDOW_MS, &params, ble_report, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "NimBLE scan start: %d", rc);
        return false;
    }

    const EventBits_t done = xEventGroupWaitBits(ble_events, BLE_DONE, pdTRUE, pdTRUE, pdMS_TO_TICKS(BLE_WINDOW_MS + 2500));
    if (!(done & BLE_DONE)) {
        ble_gap_disc_cancel();
        ESP_LOGW(TAG, "NimBLE scan completion timed out");
        return false;
    }
    if (ble_reason != 0) {
        ESP_LOGW(TAG, "NimBLE scan ended: %d", ble_reason);
        return false;
    }
    *result = ble_received;
    return true;
}

static void scan_task(void *context)
{
    (void)context;
    scan_result_t wifi_result = {0}, ble_result = {0};
    const esp_err_t nvs = nvs_flash_init();
    if (nvs != ESP_OK) {
        ESP_LOGW(TAG, "Radio NVS initialization: %s", esp_err_to_name(nvs));
    }
    const esp_err_t wifi_err = scan_wifi(&wifi_result);
    wifi_result.status = wifi_err == ESP_OK ? DONE : FAILED;
    portENTER_CRITICAL(&lock);
    wifi = wifi_result;
    ble.status = SCANNING;
    portEXIT_CRITICAL(&lock);
    ESP_LOGI(TAG, "Wi-Fi passive scan: %s; APs=%u; strongest RSSI=%d%s", esp_err_to_name(wifi_err),
             wifi_result.count, wifi_result.strongest, wifi_result.has_rssi ? " dBm" : " unavailable");

    ble_result.status = scan_ble(&ble_result) ? DONE : FAILED;
    ESP_LOGI(TAG, "BLE passive scan: %s; addresses=%u%s; strongest RSSI=%d%s",
             ble_result.status == DONE ? "OK" : "ERROR", ble_result.count, ble_result.count_limited ? "+" : "",
             ble_result.strongest, ble_result.has_rssi ? " dBm" : " unavailable");
    portENTER_CRITICAL(&lock);
    ble = ble_result;
    running = false;
    portEXIT_CRITICAL(&lock);
    vTaskDelete(NULL);
}

void radio_check_start(void)
{
    portENTER_CRITICAL(&lock);
    if (running) {
        portEXIT_CRITICAL(&lock);
        return;
    }
    running = true;
    wifi = (scan_result_t){.status = SCANNING};
    ble = (scan_result_t){.status = READY};
    portEXIT_CRITICAL(&lock);
    if (xTaskCreate(scan_task, "radio_scan", 5120, NULL, 4, NULL) != pdPASS) {
        portENTER_CRITICAL(&lock);
        running = false;
        wifi.status = FAILED;
        ble.status = FAILED;
        portEXIT_CRITICAL(&lock);
        ESP_LOGE(TAG, "Could not create radio scan task");
    }
}

static void result_row(const char *label, const scan_result_t *result, char *text, size_t size)
{
    if (result->status == DONE) {
        snprintf(text, size, "%s  发现 %u%s  最强 %d dBm", label, result->count,
                 result->count_limited ? "+" : "", result->strongest);
        if (!result->has_rssi) {
            snprintf(text, size, "%s  发现 %u%s", label, result->count, result->count_limited ? "+" : "");
        }
    } else {
        static const char *const status[] = {"待扫描", "扫描中", "", "扫描故障"};
        snprintf(text, size, "%s  %s", label, status[result->status]);
    }
}

static void ranked_row(const scan_result_t *result, unsigned index, bool is_wifi, char *text, size_t size)
{
    if (result->status != DONE || index >= result->top_count) {
        snprintf(text, size, "%s", result->status == DONE && index == 0 ? "暂无可排名信号" : "");
        return;
    }
    const scan_entry_t *entry = &result->top[index];
    char identity[sizeof(entry->name)];
    const char *name = entry->name;
    if (!name[0]) {
        if (is_wifi) {
            snprintf(identity, sizeof(identity), "隐藏网络 %02X%02X%02X", entry->address[3], entry->address[4], entry->address[5]);
        } else {
            snprintf(identity, sizeof(identity), "匿名 %02X:%02X:%02X:%02X:%02X:%02X",
                     entry->address[5], entry->address[4], entry->address[3],
                     entry->address[2], entry->address[1], entry->address[0]);
        }
        name = identity;
    }
    if (is_wifi) {
        snprintf(text, size, "%u %4d  %2u  %s", index + 1, entry->rssi, entry->channel, name);
    } else {
        snprintf(text, size, "%u %4d  %s", index + 1, entry->rssi, name);
    }
}

void radio_check_row(unsigned row, char *text, size_t size)
{
    portENTER_CRITICAL(&lock);
    const scan_result_t wifi_snapshot = wifi, ble_snapshot = ble;
    const bool busy = running;
    portEXIT_CRITICAL(&lock);
    if (row == 1) {
        result_row("Wi-Fi", &wifi_snapshot, text, size);
    } else if (row >= 2 && row <= 6) {
        ranked_row(&wifi_snapshot, row - 2, true, text, size);
    } else if (row == 7) {
        result_row("BLE", &ble_snapshot, text, size);
    } else if (row >= 8 && row <= 12) {
        ranked_row(&ble_snapshot, row - 8, false, text, size);
    } else if (row == 13) {
        snprintf(text, size, "%s", busy ? "正在被动扫描…" : "KEY2 扫描  强度单位 dBm");
    } else {
        snprintf(text, size, "%s", "6/8  无线扫描  序号/强度/信道");
    }
}
