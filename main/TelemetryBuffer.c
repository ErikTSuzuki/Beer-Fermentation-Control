#include "TelemetryBuffer.h"

#include <inttypes.h>
#include "esp_log.h"
#include "esp_partition.h"

#define TELEMETRY_PARTITION_SUBTYPE ((esp_partition_subtype_t)0x40)
#define TELEMETRY_PARTITION_LABEL "telemetry"

static const char *TAG = "TELEMETRY_BUF";
static TelemetryBuffer storage;

static bool flashRead(void *context, uint32_t offset, void *data, size_t size) {
    const esp_partition_t *partition = context;
    return esp_partition_read(partition, offset, data, size) == ESP_OK;
}

static bool flashWrite(void *context, uint32_t offset, const void *data, size_t size) {
    const esp_partition_t *partition = context;
    return esp_partition_write(partition, offset, data, size) == ESP_OK;
}

static bool flashEraseSector(void *context, uint32_t sectorIndex) {
    const esp_partition_t *partition = context;
    const size_t offset = (size_t)sectorIndex * partition->erase_size;
    return esp_partition_erase_range(partition, offset, partition->erase_size) == ESP_OK;
}

bool telemetry_storage_init(void) {
    if (storage.mounted) return true;
    const esp_partition_t *partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, TELEMETRY_PARTITION_SUBTYPE, TELEMETRY_PARTITION_LABEL);
    if (!partition) {
        ESP_LOGE(TAG, "Particao '%s' nao encontrada; grave a tabela de particoes atualizada",
                 TELEMETRY_PARTITION_LABEL);
        return false;
    }
    if (partition->erase_size == 0 || (partition->size % partition->erase_size) != 0) {
        ESP_LOGE(TAG, "Particao '%s' com tamanho invalido (%" PRIu32 " bytes)",
                 TELEMETRY_PARTITION_LABEL, partition->size);
        return false;
    }

    const TelemetryFlashOps ops = {
        .context = (void *)partition,
        .sectorSize = partition->erase_size,
        .sectorCount = partition->size / partition->erase_size,
        .read = flashRead,
        .write = flashWrite,
        .eraseSector = flashEraseSector,
    };
    if (!telemetry_buffer_mount(&storage, &ops)) {
        ESP_LOGE(TAG, "Falha ao montar buffer local de telemetria na flash");
        return false;
    }
    ESP_LOGI(TAG, "Buffer local pronto: %" PRIu32 " pendente(s), capacidade garantida de %" PRIu32 " amostras",
             telemetry_buffer_count(&storage), telemetry_buffer_capacity(&storage));
    return true;
}

bool telemetry_storage_ready(void) {
    return storage.mounted;
}

bool telemetry_storage_push(const TelemetrySample *sample) {
    return telemetry_buffer_push(&storage, sample);
}

bool telemetry_storage_peek(TelemetrySample *sample) {
    return telemetry_buffer_peek(&storage, sample);
}

bool telemetry_storage_ack(void) {
    return telemetry_buffer_ack(&storage);
}

uint32_t telemetry_storage_count(void) {
    return telemetry_buffer_count(&storage);
}

uint32_t telemetry_storage_capacity(void) {
    return telemetry_buffer_capacity(&storage);
}

uint32_t telemetry_storage_overwritten(void) {
    return telemetry_buffer_overwritten(&storage);
}
