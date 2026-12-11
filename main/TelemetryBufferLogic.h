#ifndef TELEMETRY_BUFFER_LOGIC_H
#define TELEMETRY_BUFFER_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "FermentationRecipeLogic.h"

#define TELEMETRY_BUFFER_SLOT_SIZE 256U

enum {
    TELEMETRY_FLAG_LOCAL   = 1U << 0,
    TELEMETRY_FLAG_REMOTE  = 1U << 1,
    TELEMETRY_FLAG_CONTROL = 1U << 2,
    TELEMETRY_FLAG_RECIPE  = 1U << 3,
};

enum {
    TELEMETRY_CTRL_ENABLED         = 1U << 0,
    TELEMETRY_CTRL_SENSOR_VALID    = 1U << 1,
    TELEMETRY_CTRL_HEATER_ON       = 1U << 2,
    TELEMETRY_CTRL_COOLER_ON       = 1U << 3,
    TELEMETRY_CTRL_SOURCE_DS18B20  = 1U << 4,
    TELEMETRY_CTRL_SOURCE_ISPINDEL = 1U << 5,
};

enum {
    TELEMETRY_RECIPE_GRAVITY_AVAILABLE = 1U << 0,
    TELEMETRY_RECIPE_STORAGE_OK        = 1U << 1,
    TELEMETRY_RECIPE_HAS_GRAVITY_LIMIT = 1U << 2,
};

typedef struct {
    int64_t wallTimeMs;
    int64_t sampledAtUs;
    double elapsedDays;
    double maximumDays;
    uint32_t bootId;
    float localTempC;
    float gravity;
    float remoteTempC;
    float tiltDegrees;
    float batteryV;
    uint32_t sensorId;
    float targetC;
    uint32_t waitSeconds;
    float gravityLimit;
    int32_t recipeLastError;
    uint8_t flags;
    uint8_t gravityUnit;
    uint8_t controlState;
    uint8_t controlFlags;
    uint8_t recipeState;
    uint8_t recipeStepIndex;
    uint8_t recipeStepCount;
    uint8_t recipeReason;
    uint8_t recipeFlags;
    char recipeName[RECIPE_NAME_SIZE];
    char stepName[RECIPE_NAME_SIZE];
} TelemetrySample;

typedef struct {
    void *context;
    uint32_t sectorSize;
    uint32_t sectorCount;
    bool (*read)(void *context, uint32_t offset, void *data, size_t size);
    bool (*write)(void *context, uint32_t offset, const void *data, size_t size);
    bool (*eraseSector)(void *context, uint32_t sectorIndex);
} TelemetryFlashOps;

typedef struct {
    TelemetryFlashOps ops;
    uint32_t slotsPerSector;
    uint32_t totalSlots;
    uint32_t readIndex;
    uint32_t writeIndex;
    uint32_t pendingCount;
    uint32_t overwrittenCount;
    uint64_t nextSequence;
    bool mounted;
} TelemetryBuffer;

// Varre a particao e recupera fila FIFO, cabeca de escrita e contagem pendente.
bool telemetry_buffer_mount(TelemetryBuffer *buffer, const TelemetryFlashOps *ops);
// Grava amostra na flash (apagando o setor mais antigo se o buffer circular lotar).
bool telemetry_buffer_push(TelemetryBuffer *buffer, const TelemetrySample *sample);
// Le a amostra pendente mais antiga sem remove-la da fila.
bool telemetry_buffer_peek(const TelemetryBuffer *buffer, TelemetrySample *sample);
// Marca a amostra pendente mais antiga como enviada (chamar apos PUBACK QoS 1).
bool telemetry_buffer_ack(TelemetryBuffer *buffer);
uint32_t telemetry_buffer_count(const TelemetryBuffer *buffer);
uint32_t telemetry_buffer_capacity(const TelemetryBuffer *buffer);
uint32_t telemetry_buffer_overwritten(const TelemetryBuffer *buffer);

#endif
