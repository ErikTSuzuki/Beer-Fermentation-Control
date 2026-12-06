#include "TelemetryBufferLogic.h"

#include <string.h>

#define TELEMETRY_SLOT_MAGIC      UINT32_C(0x424D5431) // "BMT1"
#define TELEMETRY_SLOT_ERASED     UINT32_C(0xFFFFFFFF)
#define TELEMETRY_SLOT_COMMITTED  UINT32_C(0x50454E44) // "PEND"
#define TELEMETRY_SLOT_ACKED      UINT32_C(0x53454E54) // "SENT"

#define TELEMETRY_SLOT_HEADER_SIZE 24U

typedef struct {
    uint32_t commitWord;
    uint32_t ackWord;
    uint32_t magic;
    uint32_t crc32;
    uint64_t sequence;
    TelemetrySample sample;
    uint8_t reserved[TELEMETRY_BUFFER_SLOT_SIZE - TELEMETRY_SLOT_HEADER_SIZE - sizeof(TelemetrySample)];
} TelemetryFlashSlot;

_Static_assert(sizeof(TelemetrySample) <= TELEMETRY_BUFFER_SLOT_SIZE - TELEMETRY_SLOT_HEADER_SIZE,
               "TelemetrySample excede a capacidade do slot de 256 bytes");
_Static_assert(offsetof(TelemetryFlashSlot, commitWord) == 0, "Offset commitWord invalido");
_Static_assert(offsetof(TelemetryFlashSlot, ackWord) == 4, "Offset ackWord invalido");
_Static_assert(offsetof(TelemetryFlashSlot, magic) == 8, "Offset magic invalido");
_Static_assert(offsetof(TelemetryFlashSlot, crc32) == 12, "Offset crc32 invalido");
_Static_assert(offsetof(TelemetryFlashSlot, sequence) == 16, "Offset sequence invalido");
_Static_assert(offsetof(TelemetryFlashSlot, sample) == TELEMETRY_SLOT_HEADER_SIZE, "Offset sample invalido");
_Static_assert(sizeof(TelemetryFlashSlot) == TELEMETRY_BUFFER_SLOT_SIZE,
               "TelemetryFlashSlot deve ter exatamente 256 bytes");

static uint32_t computeCrc32(const uint8_t *data, size_t length) {
    uint32_t crc = UINT32_C(0xFFFFFFFF);
    for (size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            const uint32_t mask = -(crc & 1U);
            crc = (crc >> 1) ^ (UINT32_C(0xEDB88320) & mask);
        }
    }
    return ~crc;
}

static uint32_t slotCrc32(const TelemetryFlashSlot *slot) {
    const uint8_t *raw = (const uint8_t *)slot;
    return computeCrc32(raw + offsetof(TelemetryFlashSlot, sequence),
                        sizeof(*slot) - offsetof(TelemetryFlashSlot, sequence));
}

static bool slotRead(const TelemetryBuffer *buffer, uint32_t slotIndex, TelemetryFlashSlot *slot) {
    const uint32_t offset = slotIndex * TELEMETRY_BUFFER_SLOT_SIZE;
    return buffer->ops.read(buffer->ops.context, offset, slot, sizeof(*slot));
}

static bool bytesAllErased(const uint8_t *data, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        if (data[i] != 0xFFU) return false;
    }
    return true;
}

static bool slotIsErased(const TelemetryFlashSlot *slot) {
    return bytesAllErased((const uint8_t *)slot, sizeof(*slot));
}

static bool slotIsValid(const TelemetryFlashSlot *slot) {
    if (slot->magic != TELEMETRY_SLOT_MAGIC || slot->sequence == 0) return false;
    if (slot->commitWord != TELEMETRY_SLOT_COMMITTED) return false;
    if (slot->ackWord != TELEMETRY_SLOT_ERASED && slot->ackWord != TELEMETRY_SLOT_ACKED) return false;
    return slot->crc32 == slotCrc32(slot);
}

static bool slotIsPending(const TelemetryFlashSlot *slot) {
    return slotIsValid(slot) && slot->ackWord == TELEMETRY_SLOT_ERASED;
}

static bool findNextPendingFrom(const TelemetryBuffer *buffer, uint32_t startIndex, uint32_t *foundIndex) {
    TelemetryFlashSlot slot;
    for (uint32_t step = 0; step < buffer->totalSlots; ++step) {
        const uint32_t index = (startIndex + step) % buffer->totalSlots;
        if (!slotRead(buffer, index, &slot)) return false;
        if (slotIsPending(&slot)) {
            *foundIndex = index;
            return true;
        }
    }
    return false;
}

static bool prepareSectorForWrite(TelemetryBuffer *buffer, uint32_t sectorIndex) {
    const uint32_t firstSlot = sectorIndex * buffer->slotsPerSector;
    bool needsErase = false;
    uint32_t pendingInSector = 0;
    TelemetryFlashSlot slot;
    for (uint32_t i = 0; i < buffer->slotsPerSector; ++i) {
        if (!slotRead(buffer, firstSlot + i, &slot)) return false;
        if (!slotIsErased(&slot)) needsErase = true;
        if (slotIsPending(&slot)) ++pendingInSector;
    }
    if (!needsErase) return true;
    if (!buffer->ops.eraseSector(buffer->ops.context, sectorIndex)) return false;
    if (pendingInSector > 0) {
        buffer->overwrittenCount += pendingInSector;
        if (buffer->pendingCount > pendingInSector) {
            buffer->pendingCount -= pendingInSector;
            const uint32_t nextSectorStart =
                ((sectorIndex + 1U) % buffer->ops.sectorCount) * buffer->slotsPerSector;
            uint32_t nextRead = 0;
            if (findNextPendingFrom(buffer, nextSectorStart, &nextRead)) {
                buffer->readIndex = nextRead;
            } else {
                buffer->pendingCount = 0;
                buffer->readIndex = firstSlot;
            }
        } else {
            buffer->pendingCount = 0;
            buffer->readIndex = firstSlot;
        }
    }
    return true;
}

bool telemetry_buffer_mount(TelemetryBuffer *buffer, const TelemetryFlashOps *ops) {
    if (!buffer || !ops || !ops->read || !ops->write || !ops->eraseSector) return false;
    if (ops->sectorSize < TELEMETRY_BUFFER_SLOT_SIZE ||
        (ops->sectorSize % TELEMETRY_BUFFER_SLOT_SIZE) != 0 ||
        ops->sectorCount < 2U) {
        return false;
    }

    *buffer = (TelemetryBuffer){
        .ops = *ops,
        .slotsPerSector = ops->sectorSize / TELEMETRY_BUFFER_SLOT_SIZE,
        .totalSlots = ops->sectorCount * (ops->sectorSize / TELEMETRY_BUFFER_SLOT_SIZE),
    };

    uint64_t maxSequence = 0;
    uint32_t maxSequenceSlot = 0;
    uint64_t minPendingSequence = 0;
    uint32_t minPendingSlot = 0;
    uint32_t pendingCount = 0;

    TelemetryFlashSlot slot;
    for (uint32_t index = 0; index < buffer->totalSlots; ++index) {
        if (!slotRead(buffer, index, &slot)) return false;
        if (!slotIsValid(&slot)) continue;
        if (slot.sequence > maxSequence) {
            maxSequence = slot.sequence;
            maxSequenceSlot = index;
        }
        if (slot.ackWord == TELEMETRY_SLOT_ERASED) {
            ++pendingCount;
            if (minPendingSequence == 0 || slot.sequence < minPendingSequence) {
                minPendingSequence = slot.sequence;
                minPendingSlot = index;
            }
        }
    }

    buffer->nextSequence = maxSequence + 1U;
    buffer->pendingCount = pendingCount;
    buffer->readIndex = pendingCount > 0 ? minPendingSlot : 0;
    buffer->writeIndex = maxSequence > 0 ? (maxSequenceSlot + 1U) % buffer->totalSlots : 0;

    // Se uma queda de energia deixou sujeira apos o ultimo registro valido no setor,
    // avanca ate um slot realmente apagado ou ate o inicio do proximo setor.
    while (buffer->writeIndex % buffer->slotsPerSector != 0) {
        if (!slotRead(buffer, buffer->writeIndex, &slot)) return false;
        if (slotIsErased(&slot)) break;
        buffer->writeIndex = (buffer->writeIndex + 1U) % buffer->totalSlots;
    }

    buffer->mounted = true;
    return true;
}

bool telemetry_buffer_push(TelemetryBuffer *buffer, const TelemetrySample *sample) {
    if (!buffer || !buffer->mounted || !sample) return false;

    TelemetryFlashSlot existing;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (buffer->writeIndex % buffer->slotsPerSector == 0) {
            const uint32_t sectorIndex = buffer->writeIndex / buffer->slotsPerSector;
            if (!prepareSectorForWrite(buffer, sectorIndex)) return false;
            break;
        }
        if (!slotRead(buffer, buffer->writeIndex, &existing)) return false;
        if (slotIsErased(&existing)) break;
        const uint32_t nextSector =
            ((buffer->writeIndex / buffer->slotsPerSector) + 1U) % buffer->ops.sectorCount;
        buffer->writeIndex = nextSector * buffer->slotsPerSector;
    }

    TelemetryFlashSlot slot;
    memset(&slot, 0, sizeof(slot));
    slot.commitWord = TELEMETRY_SLOT_ERASED;
    slot.ackWord = TELEMETRY_SLOT_ERASED;
    slot.magic = TELEMETRY_SLOT_MAGIC;
    slot.sequence = buffer->nextSequence;
    slot.sample = *sample;
    slot.sample.recipeName[RECIPE_NAME_SIZE - 1] = '\0';
    slot.sample.stepName[RECIPE_NAME_SIZE - 1] = '\0';
    slot.crc32 = slotCrc32(&slot);

    const uint32_t baseOffset = buffer->writeIndex * TELEMETRY_BUFFER_SLOT_SIZE;
    const size_t bodyOffset = offsetof(TelemetryFlashSlot, magic);
    if (!buffer->ops.write(buffer->ops.context, baseOffset + (uint32_t)bodyOffset,
                           ((const uint8_t *)&slot) + bodyOffset, sizeof(slot) - bodyOffset)) {
        return false;
    }

    const uint32_t commitWord = TELEMETRY_SLOT_COMMITTED;
    if (!buffer->ops.write(buffer->ops.context, baseOffset + (uint32_t)offsetof(TelemetryFlashSlot, commitWord),
                           &commitWord, sizeof(commitWord))) {
        return false;
    }

    if (buffer->pendingCount == 0) buffer->readIndex = buffer->writeIndex;
    ++buffer->pendingCount;
    ++buffer->nextSequence;
    buffer->writeIndex = (buffer->writeIndex + 1U) % buffer->totalSlots;
    return true;
}

bool telemetry_buffer_peek(const TelemetryBuffer *buffer, TelemetrySample *sample) {
    if (!buffer || !buffer->mounted || !sample || buffer->pendingCount == 0) return false;
    TelemetryFlashSlot slot;
    if (!slotRead(buffer, buffer->readIndex, &slot) || !slotIsPending(&slot)) return false;
    *sample = slot.sample;
    sample->recipeName[RECIPE_NAME_SIZE - 1] = '\0';
    sample->stepName[RECIPE_NAME_SIZE - 1] = '\0';
    return true;
}

bool telemetry_buffer_ack(TelemetryBuffer *buffer) {
    if (!buffer || !buffer->mounted || buffer->pendingCount == 0) return false;
    const uint32_t baseOffset = buffer->readIndex * TELEMETRY_BUFFER_SLOT_SIZE;
    const uint32_t ackWord = TELEMETRY_SLOT_ACKED;
    if (!buffer->ops.write(buffer->ops.context, baseOffset + (uint32_t)offsetof(TelemetryFlashSlot, ackWord),
                           &ackWord, sizeof(ackWord))) {
        return false;
    }

    --buffer->pendingCount;
    if (buffer->pendingCount > 0) {
        uint32_t nextRead = 0;
        const uint32_t nextStart = (buffer->readIndex + 1U) % buffer->totalSlots;
        if (findNextPendingFrom(buffer, nextStart, &nextRead)) {
            buffer->readIndex = nextRead;
        } else {
            buffer->pendingCount = 0;
        }
    }
    return true;
}

uint32_t telemetry_buffer_count(const TelemetryBuffer *buffer) {
    return buffer && buffer->mounted ? buffer->pendingCount : 0;
}

uint32_t telemetry_buffer_capacity(const TelemetryBuffer *buffer) {
    if (!buffer || !buffer->mounted || buffer->ops.sectorCount < 2U) return 0;
    return (buffer->ops.sectorCount - 1U) * buffer->slotsPerSector;
}

uint32_t telemetry_buffer_overwritten(const TelemetryBuffer *buffer) {
    return buffer && buffer->mounted ? buffer->overwrittenCount : 0;
}
