#include "SystemTimings.h"
#include "sdkconfig.h"

#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#ifdef CONFIG_BEER_MQTT_INTERVAL_SECONDS
#define DEFAULT_MQTT_INTERVAL_S CONFIG_BEER_MQTT_INTERVAL_SECONDS
#else
#define DEFAULT_MQTT_INTERVAL_S 15U
#endif

#ifdef CONFIG_BEER_TELEGRAM_DEVIATION_SECONDS
#define DEFAULT_TELEGRAM_DEVIATION_S CONFIG_BEER_TELEGRAM_DEVIATION_SECONDS
#else
#define DEFAULT_TELEGRAM_DEVIATION_S 900U
#endif

static const char *TAG = "TIMINGS";
static const char *const TIMINGS_NAMESPACE = "sys_timings";
static const uint32_t TIMINGS_MAGIC = UINT32_C(0x54494D31); // "TIM1"
static const uint32_t TIMINGS_VERSION = 1U;

typedef struct {
    uint32_t magic;
    uint32_t version;
    SystemTimings timings;
} SavedTimings;

static portMUX_TYPE timingsMux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t saveLock = NULL;
static SystemTimings currentTimings = {
    .dsSampleMs = 2000U,
    .controlPeriodMs = 500U,
    .compressorOffS = CONFIG_BEER_CONTROL_COMPRESSOR_OFF_SECONDS,
    .compressorOnS = CONFIG_BEER_CONTROL_COMPRESSOR_ON_SECONDS,
    .changeoverS = CONFIG_BEER_CONTROL_CHANGEOVER_SECONDS,
    .dsFailsafeMs = CONFIG_BEER_CONTROL_SENSOR_MAX_AGE_MS,
    .ispindelStaleS = CONFIG_BEER_ISPINDEL_STALE_SECONDS,
    .mqttIntervalS = DEFAULT_MQTT_INTERVAL_S,
    .recipePeriodMs = 1000U,
    .recipeSaveS = 900U,
    .telegramDeviationS = DEFAULT_TELEGRAM_DEVIATION_S,
};

bool system_timings_valid(const SystemTimings *t) {
    if (!t) return false;
    return t->dsSampleMs >= TIMING_DS_SAMPLE_MIN_MS &&
           t->dsSampleMs <= TIMING_DS_SAMPLE_MAX_MS &&
           t->controlPeriodMs >= TIMING_CONTROL_PERIOD_MIN_MS &&
           t->controlPeriodMs <= TIMING_CONTROL_PERIOD_MAX_MS &&
           t->compressorOffS >= TIMING_COMPRESSOR_OFF_MIN_S &&
           t->compressorOffS <= TIMING_COMPRESSOR_OFF_MAX_S &&
           t->compressorOnS >= TIMING_COMPRESSOR_ON_MIN_S &&
           t->compressorOnS <= TIMING_COMPRESSOR_ON_MAX_S &&
           t->changeoverS >= TIMING_CHANGEOVER_MIN_S &&
           t->changeoverS <= TIMING_CHANGEOVER_MAX_S &&
           t->dsFailsafeMs >= TIMING_DS_FAILSAFE_MIN_MS &&
           t->dsFailsafeMs <= TIMING_DS_FAILSAFE_MAX_MS &&
           t->dsFailsafeMs > t->dsSampleMs &&
           t->ispindelStaleS >= TIMING_ISPINDEL_STALE_MIN_S &&
           t->ispindelStaleS <= TIMING_ISPINDEL_STALE_MAX_S &&
           t->mqttIntervalS >= TIMING_MQTT_INTERVAL_MIN_S &&
           t->mqttIntervalS <= TIMING_MQTT_INTERVAL_MAX_S &&
           t->recipePeriodMs >= TIMING_RECIPE_PERIOD_MIN_MS &&
           t->recipePeriodMs <= TIMING_RECIPE_PERIOD_MAX_MS &&
           t->recipeSaveS >= TIMING_RECIPE_SAVE_MIN_S &&
           t->recipeSaveS <= TIMING_RECIPE_SAVE_MAX_S &&
           t->telegramDeviationS >= TIMING_TELEGRAM_DEV_MIN_S &&
           t->telegramDeviationS <= TIMING_TELEGRAM_DEV_MAX_S;
}

void system_timings_load(void) {
    if (!saveLock) saveLock = xSemaphoreCreateMutex();
    nvs_handle_t storage;
    esp_err_t result = nvs_open(TIMINGS_NAMESPACE, NVS_READONLY, &storage);
    if (result == ESP_OK) {
        SavedTimings saved = {0};
        size_t size = sizeof(saved);
        result = nvs_get_blob(storage, "timings", &saved, &size);
        nvs_close(storage);
        if (result == ESP_OK) {
            if (size == sizeof(saved) && saved.magic == TIMINGS_MAGIC &&
                saved.version == TIMINGS_VERSION && system_timings_valid(&saved.timings)) {
                portENTER_CRITICAL(&timingsMux);
                currentTimings = saved.timings;
                portEXIT_CRITICAL(&timingsMux);
            } else {
                result = ESP_ERR_INVALID_ARG;
            }
        }
    }
    if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Falha ao carregar tempos salvos: %s", esp_err_to_name(result));
    }
}

void system_timings_get(SystemTimings *out) {
    if (!out) return;
    portENTER_CRITICAL(&timingsMux);
    *out = currentTimings;
    portEXIT_CRITICAL(&timingsMux);
}

esp_err_t system_timings_set(const SystemTimings *candidate) {
    if (!system_timings_valid(candidate)) return ESP_ERR_INVALID_ARG;
    if (!saveLock) return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(saveLock, portMAX_DELAY);
    SystemTimings current;
    system_timings_get(&current);
    if (memcmp(&current, candidate, sizeof(current)) == 0) {
        xSemaphoreGive(saveLock);
        return ESP_OK;
    }

    SavedTimings saved = {
        .magic = TIMINGS_MAGIC,
        .version = TIMINGS_VERSION,
        .timings = *candidate,
    };
    nvs_handle_t storage;
    esp_err_t result = nvs_open(TIMINGS_NAMESPACE, NVS_READWRITE, &storage);
    if (result == ESP_OK) {
        result = nvs_set_blob(storage, "timings", &saved, sizeof(saved));
        if (result == ESP_OK) result = nvs_commit(storage);
        nvs_close(storage);
    }
    if (result == ESP_OK) {
        portENTER_CRITICAL(&timingsMux);
        currentTimings = *candidate;
        portEXIT_CRITICAL(&timingsMux);
    }
    xSemaphoreGive(saveLock);
    return result;
}
