#include "fc_saves.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

enum {
    SCAN_US = 1000000, QUIET_US = 2000000,
    MAX_DIRTY_US = 20000000, MIN_AUTO_US = 15000000, RETRY_US = 8000000,
};
static const char *const TAG = "FC_SAVE";
static const char partition[] = "fc_saves";
static esp_err_t storage_status = ESP_ERR_INVALID_STATE;

// Only the emulator task accesses a save session, at frame boundaries.
static struct {
    nvs_handle_t store;
    char key[16];
    char id[FC_ROM_ID_BYTES];
    uint8_t *ram, *extra_ram, *buffer;
    size_t size, extra_size;
    uint32_t saved_crc, observed_crc;
    int64_t next_scan, dirty_since, changed_at, autosave_after, retry_at;
    bool active;
} session;

esp_err_t fc_saves_init(void)
{
    // Preserve existing saves on initialization errors.
    storage_status = nvs_flash_init_partition(partition);
    if (storage_status == ESP_OK) ESP_LOGI(TAG, "Cartridge save partition ready");
    return storage_status;
}

static uint32_t ram_crc(void)
{
    uint32_t crc = esp_rom_crc32_le(0, session.ram, session.size);
    if (session.extra_size) crc = esp_rom_crc32_le(crc, session.extra_ram, session.extra_size);
    return crc;
}

bool fc_save_has_changes(void)
{
    return session.active && ram_crc() != session.saved_crc;
}

esp_err_t fc_save_open(const fc_rom_info_t *rom, uint8_t *ram, size_t size,
                       uint8_t *extra_ram, size_t extra_size)
{
    if (storage_status != ESP_OK) return storage_status;
    if (!ram || !size || (extra_size && !extra_ram) || rom->size > 0xffffff) return ESP_ERR_INVALID_ARG;

    const size_t total_size = size + extra_size;
    esp_err_t err = nvs_open_from_partition(partition, "sram_v1", NVS_READWRITE, &session.store);
    if (err != ESP_OK) return err;
    session.buffer = heap_caps_malloc(total_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!session.buffer) {
        fc_save_close();
        return ESP_ERR_NO_MEM;
    }
    session.ram = ram;
    session.extra_ram = extra_ram;
    session.size = size;
    session.extra_size = extra_size;
    memcpy(session.id, rom->id, sizeof(session.id));
    // Identity survives repacking or renaming a ROM in the game library.
    snprintf(session.key, sizeof(session.key), "%08" PRIx32 "%06" PRIx32, rom->crc32, rom->size);

    size_t read_size = total_size;
    err = nvs_get_blob(session.store, session.key, session.buffer, &read_size);
    if (err == ESP_OK && read_size != total_size) err = ESP_ERR_INVALID_SIZE;
    if (err == ESP_OK) {
        memcpy(ram, session.buffer, size);
        if (extra_size) memcpy(extra_ram, session.buffer + size, extra_size);
        ESP_LOGI(TAG, "Restored game=%s bytes=%u crc=%08" PRIx32, session.id,
                 (unsigned)total_size, ram_crc());
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "No save yet game=%s bytes=%u", session.id, (unsigned)total_size);
    } else {
        fc_save_close();
        return err;
    }
    session.saved_crc = ram_crc();
    session.active = true;
    return ESP_OK;
}

esp_err_t fc_save_sync(bool exiting)
{
    if (!session.active) return ESP_OK;
    const int64_t now = esp_timer_get_time();
    if (!exiting && (now < session.next_scan || now < session.retry_at)) return ESP_OK;
    session.next_scan = now + SCAN_US;

    const uint32_t crc = ram_crc();
    if (crc == session.saved_crc) {
        session.dirty_since = 0;
        return ESP_OK;
    }
    if (!session.dirty_since || session.observed_crc != crc) {
        if (!session.dirty_since) session.dirty_since = now;
        session.changed_at = now;
        session.observed_crc = crc;
    }
    if (!exiting) {
        const bool waiting_for_quiet = now - session.changed_at < QUIET_US &&
                                       now - session.dirty_since < MAX_DIRTY_US;
        if (now < session.autosave_after || waiting_for_quiet) return ESP_OK;
    }

    memcpy(session.buffer, session.ram, session.size);
    if (session.extra_size) memcpy(session.buffer + session.size, session.extra_ram, session.extra_size);
    const size_t total_size = session.size + session.extra_size;
    esp_err_t err = nvs_set_blob(session.store, session.key, session.buffer, total_size);
    if (err == ESP_OK) err = nvs_commit(session.store);
    if (err == ESP_OK) {
        session.saved_crc = crc;
        session.dirty_since = 0;
        session.retry_at = 0;
        session.autosave_after = now + MIN_AUTO_US;
        ESP_LOGI(TAG, "Saved game=%s bytes=%u crc=%08" PRIx32 " trigger=%s",
                 session.id, (unsigned)total_size, crc, exiting ? "exit" : "auto");
    } else {
        session.retry_at = now + RETRY_US;
    }
    return err;
}

void fc_save_close(void)
{
    if (session.store) nvs_close(session.store);
    heap_caps_free(session.buffer);
    memset(&session, 0, sizeof(session));
}
