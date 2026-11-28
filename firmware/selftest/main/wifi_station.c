#include "wifi_station.h"

#include <stdbool.h>
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static SemaphoreHandle_t owner;
static esp_netif_t *station;
static bool configured;

esp_err_t wifi_station_init(void)
{
    owner = xSemaphoreCreateMutex();
    return owner ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t configure_station(void)
{
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    config.nvs_enable = 0;
    err = esp_wifi_init(&config);
    if (err != ESP_OK) {
        return err;
    }
    if (!station) {
        station = esp_netif_create_default_wifi_sta();
    }
    err = station ? esp_wifi_set_storage(WIFI_STORAGE_RAM) : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        err = esp_wifi_set_mode(WIFI_MODE_STA);
    }
    if (err != ESP_OK) {
        esp_wifi_deinit();
    }
    return err;
}

esp_err_t wifi_station_acquire(void)
{
    if (xSemaphoreTake(owner, pdMS_TO_TICKS(6000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (!configured) {
        const esp_err_t err = configure_station();
        if (err != ESP_OK) {
            xSemaphoreGive(owner);
            return err;
        }
        configured = true;
    }
    return ESP_OK;
}

esp_err_t wifi_station_release(void)
{
    const esp_err_t err = esp_wifi_stop();
    xSemaphoreGive(owner);
    return err;
}
