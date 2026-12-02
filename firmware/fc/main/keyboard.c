#include "keyboard.h"

#include <stdatomic.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/hid_host.h"
#include "usb/usb_host.h"

static const char *const TAG = "FC_KEYS";
static QueueHandle_t arrivals;
static atomic_uint buttons;
static atomic_uint pending_presses;
static atomic_bool connected;

uint32_t keyboard_held(void)
{
    return atomic_load(&buttons);
}

uint32_t keyboard_take_pressed(void)
{
    return atomic_exchange(&pending_presses, 0);
}

bool keyboard_connected(void)
{
    return atomic_load(&connected);
}

static uint32_t usage_to_pad(uint8_t usage)
{
    switch (usage) {
    case 0x1d: return PAD_A;       // Z
    case 0x1b: return PAD_B;       // X
    case 0x2b: return PAD_SELECT;  // Tab
    case 0x28: return PAD_START;   // Enter
    case 0x52: return PAD_UP;
    case 0x51: return PAD_DOWN;
    case 0x50: return PAD_LEFT;
    case 0x4f: return PAD_RIGHT;
    case 0x29: return PAD_ESCAPE;
    case 0x4c: return PAD_DELETE;
    case 0x3a: return PAD_HELP;    // F1
    case 0x3b: return PAD_DIM;     // F2
    case 0x3c: return PAD_BRIGHTEN; // F3
    case 0x3e: return PAD_SPEAKER_DOWN; // F5
    case 0x3f: return PAD_SPEAKER_UP;   // F6
    case 0x40: return PAD_SPEAKER_MUTE; // F7
    case 0x41: return PAD_AUDIO_TEST;   // F8
    case 0x42: return PAD_AUDIO_REFERENCE; // F9
    case 0x2d:
    case 0x56: return PAD_VOLUME_DOWN; // - and keypad -
    case 0x2e:
    case 0x57: return PAD_VOLUME_UP;   // =/+ and keypad +
    default: return 0;
    }
}

static void update_buttons(uint32_t next)
{
    const uint32_t previous = atomic_exchange(&buttons, next);
    if (previous != next) {
        atomic_fetch_or(&pending_presses, next & ~previous);
        ESP_LOGI(TAG, "held=0x%03x pressed=0x%03x released=0x%03x direction_action=%u",
                 (unsigned)next, (unsigned)(next & ~previous), (unsigned)(previous & ~next),
                 !!((next & (PAD_UP | PAD_DOWN | PAD_LEFT | PAD_RIGHT)) && (next & (PAD_A | PAD_B))));
    }
}

static void interface_event(hid_host_device_handle_t handle, hid_host_interface_event_t event, void *arg)
{
    (void)arg;
    if (event == HID_HOST_INTERFACE_EVENT_DISCONNECTED) {
        update_buttons(0);
        atomic_store(&connected, false);
        hid_host_device_close(handle);
        ESP_LOGI(TAG, "Keyboard disconnected");
    } else if (event == HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR) {
        update_buttons(0);
        ESP_LOGW(TAG, "Keyboard transfer error");
    } else if (event == HID_HOST_INTERFACE_EVENT_INPUT_REPORT) {
        uint8_t report[8];
        size_t length = 0;
        if (hid_host_device_get_raw_input_report_data(handle, report, sizeof(report), &length) != ESP_OK ||
                length != sizeof(report)) {
            ESP_LOGW(TAG, "Invalid boot keyboard report (%u bytes)", (unsigned)length);
            return;
        }
        uint32_t next = 0;
        for (size_t i = 2; i < sizeof(report); ++i) {
            if (report[i] >= 1 && report[i] <= 3) {
                update_buttons(0);
                ESP_LOGW(TAG, "Keyboard rollover or report error");
                return;
            }
            next |= usage_to_pad(report[i]);
        }
        update_buttons(next);
    }
}

static void arrival_event(hid_host_device_handle_t handle, hid_host_driver_event_t event, void *arg)
{
    (void)arg;
    if (event == HID_HOST_DRIVER_EVENT_CONNECTED && xQueueSend(arrivals, &handle, 0) != pdPASS) {
        ESP_LOGW(TAG, "HID attach queue full");
    }
}

static void open_keyboards(void *arg)
{
    (void)arg;
    for (;;) {
        hid_host_device_handle_t handle;
        xQueueReceive(arrivals, &handle, portMAX_DELAY);
        hid_host_dev_params_t params;
        if (hid_host_device_get_params(handle, &params) != ESP_OK) {
            continue;
        }
        ESP_LOGI(TAG, "HID interface protocol=%u subclass=%u", params.proto, params.sub_class);
        if (params.proto != HID_PROTOCOL_KEYBOARD || params.sub_class != HID_SUBCLASS_BOOT_INTERFACE ||
                keyboard_connected()) {
            continue;
        }
        const hid_host_device_config_t config = {.callback = interface_event};
        esp_err_t err = hid_host_device_open(handle, &config);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Keyboard open: %s", esp_err_to_name(err));
            continue;
        }
        err = hid_class_request_set_protocol(handle, HID_REPORT_PROTOCOL_BOOT);
        if (err == ESP_OK) {
            err = hid_host_device_start(handle);
        }
        if (err == ESP_OK) {
            atomic_store(&connected, true);
            ESP_LOGI(TAG, "Keyboard ready (USB boot HID)");
        } else {
            hid_host_device_close(handle);
            ESP_LOGW(TAG, "Keyboard start: %s", esp_err_to_name(err));
        }
    }
}

static void usb_events(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
    }
}

void keyboard_start(void)
{
    arrivals = xQueueCreate(12, sizeof(hid_host_device_handle_t));
    ESP_ERROR_CHECK(arrivals ? ESP_OK : ESP_ERR_NO_MEM);
    const usb_host_config_t host = {.intr_flags = ESP_INTR_FLAG_LEVEL1};
    ESP_ERROR_CHECK(usb_host_install(&host));
    const hid_host_driver_config_t hid = {
        .create_background_task = true, .task_priority = 5, .stack_size = 4096,
        .core_id = 0, .callback = arrival_event,
    };
    ESP_ERROR_CHECK(hid_host_install(&hid));
    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(usb_events, "usb_host", 4096, NULL, 3, NULL, 0) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(open_keyboards, "usb_keys", 4096, NULL, 4, NULL, 0) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_LOGI(TAG, "USB host ready; waiting for keyboard");
}
