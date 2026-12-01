#include "fc_roms.h"

#include <string.h>
#include "esp_partition.h"
#include "esp_rom_crc.h"

enum { ROM_PARTITION_TYPE = 0x40, ROM_PARTITION_SUBTYPE = 0, INES_HEADER_BYTES = 16 };

// All uint32_t fields in the image are little-endian, as on the ESP32-S3.
typedef struct {
    char magic[8];
    uint32_t count;
} rom_header_t;

typedef struct {
    char id[FC_ROM_ID_BYTES];
    uint32_t offset, size, crc32;
} rom_entry_t;

_Static_assert(sizeof(rom_header_t) == 12 && sizeof(rom_entry_t) == 44, "FC ROM index layout");
static const esp_partition_t *partition;
static unsigned entry_count;

esp_err_t fc_rom_catalog_init(void)
{
    entry_count = 0;
    partition = esp_partition_find_first(
        (esp_partition_type_t)ROM_PARTITION_TYPE, (esp_partition_subtype_t)ROM_PARTITION_SUBTYPE, "fc_roms");
    if (!partition) return ESP_ERR_NOT_FOUND;
    rom_header_t header;
    const esp_err_t err = esp_partition_read(partition, 0, &header, sizeof(header));
    if (err != ESP_OK) return err;
    if (memcmp(header.magic, "FCROMS1", sizeof(header.magic)) != 0) return ESP_ERR_INVALID_VERSION;
    if (!header.count || header.count > FC_ROM_MAX_ENTRIES ||
            sizeof(header) + header.count * sizeof(rom_entry_t) > partition->size) {
        return ESP_ERR_INVALID_SIZE;
    }
    entry_count = header.count;
    return ESP_OK;
}

unsigned fc_rom_count(void)
{
    return entry_count;
}

static esp_err_t read_entry(unsigned index, rom_entry_t *entry)
{
    if (index >= entry_count) return ESP_ERR_NOT_FOUND;
    const size_t offset = sizeof(rom_header_t) + index * sizeof(*entry);
    const esp_err_t err = esp_partition_read(partition, offset, entry, sizeof(*entry));
    if (err != ESP_OK) return err;
    const size_t end = sizeof(rom_header_t) + entry_count * sizeof(*entry);
    if (entry->size < INES_HEADER_BYTES || entry->offset < end ||
            entry->offset > partition->size || entry->size > partition->size - entry->offset) {
        return ESP_ERR_INVALID_SIZE;
    }
    const char *terminator = memchr(entry->id, '\0', sizeof(entry->id));
    if (!terminator || terminator == entry->id) return ESP_ERR_INVALID_ARG;
    for (const char *p = entry->id; p < terminator; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t fc_rom_info(unsigned index, fc_rom_info_t *info)
{
    rom_entry_t entry;
    esp_err_t err = read_entry(index, &entry);
    if (err != ESP_OK) return err;
    uint8_t header[INES_HEADER_BYTES];
    err = esp_partition_read(partition, entry.offset, header, sizeof(header));
    if (err != ESP_OK) return err;
    if (memcmp(header, "NES\x1a", 4) != 0) return ESP_ERR_INVALID_VERSION;

    memcpy(info->id, entry.id, sizeof(info->id));
    info->size = entry.size;
    info->crc32 = entry.crc32;
    info->battery = (header[6] & 2) != 0;
    info->mapper = (header[6] >> 4) | (header[7] & 0xf0);
    const size_t expected = INES_HEADER_BYTES + 16384U * header[4] + 8192U * header[5];
    const bool nrom = info->mapper == 0 && (header[4] == 1 || header[4] == 2) && header[5] == 1;
    const bool uxrom = info->mapper == 2 && header[4] >= 2 && header[4] <= 16 &&
        !(header[4] & (header[4] - 1)) && header[5] == 0;
    // Limit the extended mappers to the tested cartridge layouts.
    const bool mmc5 = info->mapper == 5 && header[4] == 64 && header[5] == 32;
    const bool vrc7 = info->mapper == 85 && header[4] == 64 && header[5] == 0;
    info->supported = header[4] != 0 && entry.size == expected &&
        !(header[6] & 0x0c) && !(header[7] & 0x0f) && !(header[9] & 1) &&
        (mmc5 || vrc7 || ((!info->battery || header[8] <= 1) &&
        (nrom || uxrom || info->mapper == 4 || (info->mapper == 3 && header[5] != 0))));
    return ESP_OK;
}

esp_err_t fc_rom_read(unsigned index, uint8_t *destination, size_t size)
{
    rom_entry_t entry;
    esp_err_t err = read_entry(index, &entry);
    if (err != ESP_OK) return err;
    if (entry.size != size) return ESP_ERR_INVALID_SIZE;
    err = esp_partition_read(partition, entry.offset, destination, size);
    if (err != ESP_OK) return err;
    return esp_rom_crc32_le(0, destination, entry.size) == entry.crc32 ? ESP_OK : ESP_ERR_INVALID_CRC;
}
