#ifndef SYSTEM_TIMINGS_H
#define SYSTEM_TIMINGS_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define TIMING_DS_SAMPLE_MIN_MS          1000U
#define TIMING_DS_SAMPLE_MAX_MS         60000U
#define TIMING_CONTROL_PERIOD_MIN_MS      250U
#define TIMING_CONTROL_PERIOD_MAX_MS    10000U
#define TIMING_COMPRESSOR_OFF_MIN_S        30U
#define TIMING_COMPRESSOR_OFF_MAX_S      3600U
#define TIMING_COMPRESSOR_ON_MIN_S         30U
#define TIMING_COMPRESSOR_ON_MAX_S       3600U
#define TIMING_CHANGEOVER_MIN_S             1U
#define TIMING_CHANGEOVER_MAX_S           600U
#define TIMING_DS_FAILSAFE_MIN_MS        3000U
#define TIMING_DS_FAILSAFE_MAX_MS      300000U
#define TIMING_ISPINDEL_STALE_MIN_S        35U
#define TIMING_ISPINDEL_STALE_MAX_S     86400U
#define TIMING_MQTT_INTERVAL_MIN_S          5U
#define TIMING_MQTT_INTERVAL_MAX_S       3600U
#define TIMING_RECIPE_PERIOD_MIN_MS       500U
#define TIMING_RECIPE_PERIOD_MAX_MS     10000U
#define TIMING_RECIPE_SAVE_MIN_S           60U
#define TIMING_RECIPE_SAVE_MAX_S         3600U
#define TIMING_TELEGRAM_DEV_MIN_S          15U
#define TIMING_TELEGRAM_DEV_MAX_S       86400U

typedef struct {
    uint32_t dsSampleMs;
    uint32_t controlPeriodMs;
    uint32_t compressorOffS;
    uint32_t compressorOnS;
    uint32_t changeoverS;
    uint32_t dsFailsafeMs;
    uint32_t ispindelStaleS;
    uint32_t mqttIntervalS;
    uint32_t recipePeriodMs;
    uint32_t recipeSaveS;
    uint32_t telegramDeviationS;
} SystemTimings;

// Chamar apos nvs_flash_init() e antes de iniciar as tarefas.
void system_timings_load(void);
bool system_timings_valid(const SystemTimings *timings);
void system_timings_get(SystemTimings *out);
esp_err_t system_timings_set(const SystemTimings *candidate);

#endif
