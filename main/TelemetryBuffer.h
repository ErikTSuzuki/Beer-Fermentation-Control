#ifndef TELEMETRY_BUFFER_H
#define TELEMETRY_BUFFER_H

#include <stdbool.h>
#include <stdint.h>

#include "TelemetryBufferLogic.h"

// Inicializa o buffer circular persistente na particao de dados "telemetry".
bool telemetry_storage_init(void);
bool telemetry_storage_ready(void);
bool telemetry_storage_push(const TelemetrySample *sample);
bool telemetry_storage_peek(TelemetrySample *sample);
bool telemetry_storage_ack(void);
uint32_t telemetry_storage_count(void);
uint32_t telemetry_storage_capacity(void);
uint32_t telemetry_storage_overwritten(void);

#endif
