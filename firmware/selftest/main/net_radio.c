#include "net_radio.h"
#include "wifi_station.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_aac_dec.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

enum { SEGMENTS = 3, SEGMENT_BYTES = 512 * 1024, PCM_BYTES = 16384, HAS_IP = BIT0, FETCH_DONE = BIT1 };
typedef enum { IDLE, CONNECTING, BUFFERING, PLAYING, NO_CREDENTIALS, ERROR } radio_state_t;

static const struct {
    const char *title;
    const char *code;
    const char *origin;
} stations[] = {
    {"经济之声", "CNR-2", "http://ngcdn002.cnr.cn/live/jjzs/"},
    {"中国之声", "CNR-1", "http://ngcdn001.cnr.cn/live/zgzs/"},
    {"音乐之声", "CNR-3", "http://ngcdn001.cnr.cn/live/yyzs/"},
};

typedef struct {
    unsigned station;
    unsigned generation;
} tuning_t;

typedef struct {
    uint8_t *data;
    size_t length;
    unsigned long sequence;
    tuning_t tuning;
} segment_t;

typedef struct {
    QueueHandle_t free, ready;
    uint8_t *buffers[SEGMENTS];
} hls_session_t;

static const char *TAG = "net_radio";
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static EventGroupHandle_t events;
static bool wanted, busy, decoder_registered;
static radio_state_t state;
static unsigned volume = 50;
static unsigned long current_segment;
static tuning_t selected; // Station zero is the default on every boot.

static bool playing_requested(void)
{
    portENTER_CRITICAL(&lock);
    const bool enabled = wanted;
    portEXIT_CRITICAL(&lock);
    return enabled;
}

static void set_state(radio_state_t next)
{
    portENTER_CRITICAL(&lock);
    if (wanted) {
        state = next;
    }
    portEXIT_CRITICAL(&lock);
}

static tuning_t current_tuning(void)
{
    portENTER_CRITICAL(&lock);
    const tuning_t tuning = selected;
    portEXIT_CRITICAL(&lock);
    return tuning;
}

static bool tuning_active(tuning_t tuning)
{
    portENTER_CRITICAL(&lock);
    const bool active = wanted && selected.generation == tuning.generation;
    portEXIT_CRITICAL(&lock);
    return active;
}

static void record_segment(const segment_t *segment, radio_state_t next)
{
    portENTER_CRITICAL(&lock);
    if (wanted && selected.generation == segment->tuning.generation) {
        state = next;
        current_segment = next == PLAYING ? segment->sequence : 0;
    }
    portEXIT_CRITICAL(&lock);
}

static void wifi_event(void *context, esp_event_base_t base, int32_t id, void *data)
{
    (void)context;
    (void)id;
    if (base == IP_EVENT) {
        xEventGroupSetBits(events, HAS_IP);
        ESP_LOGI(TAG, "Wi-Fi connected");
    } else {
        const wifi_event_sta_disconnected_t *event = data;
        xEventGroupClearBits(events, HAS_IP);
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason %u)", event->reason);
    }
}

static esp_err_t read_station_credentials(wifi_config_t *config)
{
    esp_err_t err = nvs_flash_init_partition("radio_wifi");
    nvs_handle_t handle;
    if (err == ESP_OK) {
        err = nvs_open_from_partition("radio_wifi", "radio", NVS_READONLY, &handle);
    }
    if (err != ESP_OK) {
        return err;
    }
    char ssid[sizeof(config->sta.ssid) + 1];
    size_t ssid_length = sizeof(ssid);
    err = nvs_get_str(handle, "ssid", ssid, &ssid_length);
    size_t key_length = sizeof(config->sta.password);
    if (err == ESP_OK) {
        err = nvs_get_str(handle, "pass", (char *)config->sta.password, &key_length);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        return err;
    }
    if (ssid_length < 2 || key_length < 9 || key_length > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(config->sta.ssid, ssid, ssid_length - 1);
    return ESP_OK;
}

bool net_radio_provisioned(void)
{
    wifi_config_t config = {0};
    const esp_err_t err = read_station_credentials(&config);
    explicit_bzero(&config, sizeof(config));
    return err == ESP_OK;
}

static esp_err_t set_station_credentials(void)
{
    wifi_config_t config = {0};
    esp_err_t err = read_station_credentials(&config);
    if (err == ESP_OK) {
        config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        config.sta.threshold.authmode = WIFI_AUTH_WPA_PSK;
        err = esp_wifi_set_config(WIFI_IF_STA, &config);
    }
    explicit_bzero(&config, sizeof(config));
    return err;
}

static int fetch(const char *url, uint8_t *buffer, int capacity)
{
    const esp_http_client_config_t config = {.url = url, .timeout_ms = 3000, .buffer_size = 4096};
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        return -1;
    }
    int received = -1;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200) {
            const int length = esp_http_client_read_response(client, (char *)buffer, capacity);
            if (length > 0 && esp_http_client_is_complete_data_received(client)) {
                received = length;
            }
        }
    }
    esp_http_client_cleanup(client);
    return received;
}

static void fetch_live(void *context)
{
    hls_session_t *session = context;
    char playlist[2048];
    char url[112];
    unsigned long next = 0;
    unsigned generation = current_tuning().generation;
    while (playing_requested()) {
        if (!(xEventGroupGetBits(events) & HAS_IP)) {
            set_state(CONNECTING);
            esp_wifi_connect();
            // Retry the station independently of the LCD and key polling task.
            for (unsigned t = 0; t < 24 && playing_requested(); ++t) {
                if (xEventGroupWaitBits(events, HAS_IP, pdFALSE, pdTRUE, pdMS_TO_TICKS(250)) & HAS_IP) {
                    set_state(BUFFERING);
                    break;
                }
            }
            continue;
        }

        const tuning_t tuning = current_tuning();
        if (tuning.generation != generation) {
            generation = tuning.generation;
            next = 0;
        }
        const char *origin = stations[tuning.station].origin;
        snprintf(url, sizeof(url), "%sindex.m3u8", origin);
        const int bytes = fetch(url, (uint8_t *)playlist, sizeof(playlist) - 1);
        if (bytes > 0) {
            playlist[bytes] = '\0';
            unsigned long first = 0, last = 0;
            char *save;
            for (char *line = strtok_r(playlist, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
                char *end;
                const unsigned long sequence = strtoul(line, &end, 10);
                if (end != line && strcmp(end, ".ts") == 0) {
                    first = first ? first : sequence;
                    last = sequence;
                }
            }
            if (first && last >= first) {
                if (next < first || next > last + 1) {
                    next = last > first ? last - 1 : first;
                }
                while (next <= last && tuning_active(tuning)) {
                    segment_t segment;
                    if (xQueueReceive(session->free, &segment, pdMS_TO_TICKS(150)) != pdTRUE) {
                        break;
                    }
                    snprintf(url, sizeof(url), "%s%lu.ts", origin, next);
                    const int length = fetch(url, segment.data, SEGMENT_BYTES);
                    if (length <= 0 || !tuning_active(tuning)) {
                        xQueueSend(session->free, &segment, 0);
                        break;
                    }
                    segment.length = length;
                    segment.sequence = next++;
                    segment.tuning = tuning;
                    xQueueSend(session->ready, &segment, 0);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    xEventGroupSetBits(events, FETCH_DONE);
    vTaskDelete(NULL);
}

static size_t scale_pcm(int16_t *pcm, size_t bytes, bool reduce_rate)
{
    portENTER_CRITICAL(&lock);
    const int gain = volume;
    portEXIT_CRITICAL(&lock);
    const size_t frames = bytes / (2 * sizeof(*pcm));
    const size_t stride = reduce_rate ? 2 : 1;
    size_t out = 0;
    for (size_t frame = 0; frame + stride <= frames; frame += stride) {
        for (unsigned channel = 0; channel < 2; ++channel) {
            int32_t sample = pcm[frame * 2 + channel];
            if (reduce_rate) {
                sample = (sample + pcm[(frame + 1) * 2 + channel]) / 2;
            }
            pcm[out++] = sample * gain / 100;
        }
    }
    return out * sizeof(*pcm);
}

static void play_segment(i2s_chan_handle_t speaker, const segment_t *segment, uint8_t *pcm)
{
    if (!tuning_active(segment->tuning)) {
        return;
    }
    esp_audio_simple_dec_cfg_t config = {.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_TS};
    esp_audio_simple_dec_handle_t decoder;
    if (esp_audio_simple_dec_open(&config, &decoder) != ESP_AUDIO_ERR_OK) {
        record_segment(segment, ERROR);
        return;
    }
    esp_audio_simple_dec_raw_t input = {.buffer = segment->data, .len = segment->length, .eos = true};
    bool started = false, reduce_rate = false;
    unsigned input_rate = 0;
    while (input.len && tuning_active(segment->tuning)) {
        esp_audio_simple_dec_out_t output = {.buffer = pcm, .len = PCM_BYTES};
        const esp_audio_err_t result = esp_audio_simple_dec_process(decoder, &input, &output);
        if (result != ESP_AUDIO_ERR_OK || (!input.consumed && !output.decoded_size)) {
            ESP_LOGW(TAG, "AAC decode segment %lu: %d", segment->sequence, result);
            break;
        }
        if (output.decoded_size) {
            if (!started) {
                esp_audio_simple_dec_info_t info;
                if (esp_audio_simple_dec_get_info(decoder, &info) != ESP_AUDIO_ERR_OK ||
                    (info.sample_rate != 48000 && info.sample_rate != 24000) ||
                    info.channel != 2 || info.bits_per_sample != 16) {
                    ESP_LOGW(TAG, "Unexpected live PCM format");
                    break;
                }
                reduce_rate = info.sample_rate == 48000;
                input_rate = (unsigned)info.sample_rate;
            }
            const size_t length = scale_pcm((int16_t *)pcm, output.decoded_size, reduce_rate);
            size_t written = 0;
            if (!tuning_active(segment->tuning)) {
                break;
            }
            if (length && (i2s_channel_write(speaker, pcm, length, &written, 250) != ESP_OK || written != length)) {
                ESP_LOGW(TAG, "Radio I2S output stalled");
                break;
            }
            if (!started && written) {
                started = true;
                record_segment(segment, PLAYING);
                ESP_LOGI(TAG, "%s playing TS %lu, PCM %u Hz to I2S",
                         stations[segment->tuning.station].code, segment->sequence, input_rate);
            }
        }
        input.buffer += input.consumed;
        input.len -= input.consumed;
    }
    if (!started) {
        record_segment(segment, ERROR);
    }
    esp_audio_simple_dec_close(decoder);
}

static esp_err_t play_live(i2s_chan_handle_t speaker)
{
    hls_session_t session = {
        .free = xQueueCreate(SEGMENTS, sizeof(segment_t)),
        .ready = xQueueCreate(SEGMENTS, sizeof(segment_t)),
    };
    uint8_t *pcm = heap_caps_malloc(PCM_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_err_t err = session.free && session.ready && pcm ? ESP_OK : ESP_ERR_NO_MEM;
    for (unsigned i = 0; i < SEGMENTS && err == ESP_OK; ++i) {
        session.buffers[i] = heap_caps_malloc(SEGMENT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        const segment_t segment = {.data = session.buffers[i]};
        if (!segment.data) {
            err = ESP_ERR_NO_MEM;
            break;
        }
        xQueueSend(session.free, &segment, 0);
    }
    if (err == ESP_OK && !decoder_registered) {
        if (esp_aac_dec_register() != ESP_AUDIO_ERR_OK ||
            esp_audio_simple_dec_register_default() != ESP_AUDIO_ERR_OK) {
            err = ESP_FAIL;
        } else {
            decoder_registered = true;
        }
    }
    if (err == ESP_OK && xTaskCreate(fetch_live, "cnr_hls", 8192, &session, 4, NULL) != pdPASS) {
        err = ESP_ERR_NO_MEM;
    }
    if (err == ESP_OK) {
        while (playing_requested()) {
            segment_t segment;
            if (xQueueReceive(session.ready, &segment, pdMS_TO_TICKS(200)) == pdTRUE) {
                play_segment(speaker, &segment, pcm);
                xQueueSend(session.free, &segment, 0);
            } else if (xEventGroupGetBits(events) & HAS_IP) {
                set_state(BUFFERING);
            }
        }
        xEventGroupWaitBits(events, FETCH_DONE, pdFALSE, pdTRUE, portMAX_DELAY);
    }
    for (unsigned i = 0; i < SEGMENTS; ++i) {
        heap_caps_free(session.buffers[i]);
    }
    heap_caps_free(pcm);
    if (session.free) {
        vQueueDelete(session.free);
    }
    if (session.ready) {
        vQueueDelete(session.ready);
    }
    return err;
}

static void radio_task(void *context)
{
    esp_event_handler_instance_t address = NULL, disconnected = NULL;
    radio_state_t end = IDLE;
    const esp_err_t nvs_error = nvs_flash_init();
    if (nvs_error != ESP_OK) {
        ESP_LOGW(TAG, "Default NVS: %s", esp_err_to_name(nvs_error));
    }
    esp_err_t err = wifi_station_acquire();
    if (err == ESP_OK) {
        err = set_station_credentials();
        if (err != ESP_OK) {
            end = NO_CREDENTIALS;
        } else {
            xEventGroupClearBits(events, HAS_IP | FETCH_DONE);
            err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL, &address);
            if (err == ESP_OK) {
                err = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                                          wifi_event, NULL, &disconnected);
            }
            if (err == ESP_OK) {
                err = esp_wifi_start();
            }
            if (err == ESP_OK) {
                esp_wifi_set_ps(WIFI_PS_NONE);
                err = play_live(context);
            }
        }
        if (address) {
            esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, address);
        }
        if (disconnected) {
            esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, disconnected);
        }
        wifi_station_release();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Radio stopped: %s", esp_err_to_name(err));
        end = end == NO_CREDENTIALS ? end : ERROR;
    }
    portENTER_CRITICAL(&lock);
    state = end;
    wanted = busy = false;
    portEXIT_CRITICAL(&lock);
    vTaskDelete(NULL);
}

bool net_radio_start(i2s_chan_handle_t speaker)
{
    if (!events) {
        events = xEventGroupCreate();
    }
    portENTER_CRITICAL(&lock);
    if (busy) {
        portEXIT_CRITICAL(&lock);
        return false;
    }
    state = CONNECTING;
    current_segment = 0;
    wanted = busy = true;
    portEXIT_CRITICAL(&lock);
    if (events && xTaskCreate(radio_task, "cnr_radio", 8192, speaker, 4, NULL) == pdPASS) {
        return true;
    }
    portENTER_CRITICAL(&lock);
    state = ERROR;
    wanted = busy = false;
    portEXIT_CRITICAL(&lock);
    return false;
}

void net_radio_stop(void)
{
    portENTER_CRITICAL(&lock);
    wanted = false;
    state = IDLE;
    portEXIT_CRITICAL(&lock);
}

bool net_radio_busy(void)
{
    portENTER_CRITICAL(&lock);
    const bool active = busy;
    portEXIT_CRITICAL(&lock);
    return active;
}

void net_radio_adjust(int step)
{
    portENTER_CRITICAL(&lock);
    const int desired = (int)volume + step;
    volume = desired < 0 ? 0 : desired > 100 ? 100 : desired;
    const unsigned updated = volume;
    portEXIT_CRITICAL(&lock);
    ESP_LOGI(TAG, "Radio volume %u%%", updated);
}

void net_radio_next_station(void)
{
    portENTER_CRITICAL(&lock);
    selected.station = (selected.station + 1) % (sizeof(stations) / sizeof(stations[0]));
    ++selected.generation;
    const unsigned station = selected.station;
    current_segment = 0;
    if (wanted && state != CONNECTING) {
        state = BUFFERING;
    }
    portEXIT_CRITICAL(&lock);
    ESP_LOGI(TAG, "Selected %s", stations[station].code);
}

void net_radio_row(unsigned row, char *text, size_t size)
{
    static const char *const statuses[] = {"已停止", "连接无线网络", "正在缓冲", "正在播放", "缺少无线凭据", "播放故障"};
    portENTER_CRITICAL(&lock);
    const radio_state_t status = state;
    const unsigned level = volume;
    const unsigned long segment = current_segment;
    const unsigned station = selected.station;
    portEXIT_CRITICAL(&lock);
    const char *label = "";
    switch (row) {
    case 0: label = "7/8  网络收音机"; break;
    case 2: snprintf(text, size, "%s  %s", stations[station].title, stations[station].code); return;
    case 4: snprintf(text, size, "状态  %s", statuses[status]); return;
    case 5: label = "网络  2.4 GHz Wi-Fi"; break;
    case 6: snprintf(text, size, "音量  %u%%", level); return;
    case 8: label = "KEY0 减音量  KEY1 加音量"; break;
    case 9: label = "KEY2 停止或播放"; break;
    case 10: label = "BOOT 切换电台"; break;
    case 11:
        if (segment && status == PLAYING) {
            snprintf(text, size, "直播分段  %lu", segment);
            return;
        }
        break;
    }
    snprintf(text, size, "%s", label);
}
