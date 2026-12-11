#include "BrokerMqtt.h"
#include "sdkconfig.h"

#if CONFIG_BEER_LOCAL_MQTT
#include "FermentationRecipe.h"
#include "IspindelReceiver.h"
#include "LocalTemperature.h"
#include "RtcClock.h"
#include "SystemTimings.h"
#include "TelemetryBuffer.h"
#include "TemperatureControl.h"
#include "WifiStation.h"
#include "cJSON.h"

#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif
#include "mqtt_client.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#define TOPIC_BASE "cervejaria/v1/fermentadores/" CONFIG_BEER_MQTT_DEVICE
#define TELEMETRY_TOPIC TOPIC_BASE "/telemetria"
#define COMMAND_TOPIC TOPIC_BASE "/comandos/receita"
#define STATE_TOPIC TOPIC_BASE "/estado/receita"
#define COMMAND_BODY_MAX (RECIPE_JSON_MAX + 256)
#define COMMAND_MAX_AGE_SECONDS 12
#define STATE_INTERVAL_MS 3000
#define WALL_CLOCK_MIN_SECONDS INT64_C(1704067200)
#define INFLIGHT_TIMEOUT_US INT64_C(10000000)
#define FLUSH_PACE_US INT64_C(100000)
#define FLUSH_RETRY_US INT64_C(1000000)
#define CLOCK_WAIT_US INT64_C(5000000)
#define CLIENT_RETRY_US INT64_C(5000000)

static const char *TAG = "BROKER_MQTT";
// Odd generation numbers identify connected sessions. Only the MQTT callback writes.
static atomic_uint connection;
static atomic_uint readyConnection;
static QueueHandle_t receivedCommands;
static QueueHandle_t publishedEvents;
static int commandSubscription;
static char *commandBody;
static size_t commandLength, commandReceived;

typedef struct {
    int msgId;
    unsigned generation;
} PublishedEvent;

typedef enum {
    INFLIGHT_NONE = 0,
    INFLIGHT_LIVE,
    INFLIGHT_BUFFERED,
} InFlightKind;

typedef struct {
    InFlightKind kind;
    int msgId;
    unsigned generation;
    int64_t sentAtUs;
    TelemetrySample sample;
} InFlightTelemetry;

static bool encryptedBroker(void) {
    return !strncmp(CONFIG_BEER_MQTT_URI, "mqtts://", 8) ||
        !strncmp(CONFIG_BEER_MQTT_URI, "wss://", 6);
}

typedef struct {
    char *body;
    size_t length;
    unsigned connection;
} IncomingCommand;

typedef struct {
    uint32_t ticket;
    char id[37];
    bool cancel;
    int64_t resultDeadlineUs;
} PendingCommand;

static void resetCommandBody(void) {
    free(commandBody);
    commandBody = NULL;
    commandLength = commandReceived = 0;
}

static bool uniqueFields(const cJSON *object) {
    if (!cJSON_IsObject(object)) return false;
    for (const cJSON *a = object->child; a; a = a->next)
        for (const cJSON *b = a->next; b; b = b->next)
            if (!strcmp(a->string, b->string)) return false;
    return true;
}

// Limita a profundidade antes do parser e impede strings truncadas por NUL.
static bool commandStructureSafe(const char *body, size_t length) {
    unsigned depth = 0;
    bool quoted = false, escaped = false;
    for (size_t i = 0; i < length; ++i) {
        const char ch = body[i];
        if (!ch) return false;
        if (quoted) {
            if (escaped) {
                if (ch == 'u' && i + 4 < length && !memcmp(body + i + 1, "0000", 4)) return false;
                escaped = false;
            } else if (ch == '\\') escaped = true;
            else if (ch == '"') quoted = false;
        } else if (ch == '"') quoted = true;
        else if (ch == '{' || ch == '[') { if (++depth > 4) return false; }
        else if (ch == '}' || ch == ']') { if (!depth) return false; --depth; }
    }
    return !depth && !quoted;
}

static bool currentWallTimeMs(int64_t *wallTimeMs) {
    struct timeval clock;
    if (gettimeofday(&clock, NULL) == 0 && clock.tv_sec >= WALL_CLOCK_MIN_SECONDS) {
        *wallTimeMs = (int64_t)clock.tv_sec * 1000 + clock.tv_usec / 1000;
        return true;
    }
    return rtc_clock_utc_ms(wallTimeMs);
}

static bool addTimestampMs(cJSON *root, int64_t wallTimeMs) {
    if (wallTimeMs < WALL_CLOCK_MIN_SECONDS * INT64_C(1000)) return true;
    const time_t sec = (time_t)(wallTimeMs / 1000);
    const unsigned ms = (unsigned)(wallTimeMs % 1000);
    struct tm utc;
    char seconds[24], timestamp[32];
    if (!gmtime_r(&sec, &utc) ||
        !strftime(seconds, sizeof(seconds), "%Y-%m-%dT%H:%M:%S", &utc)) return true;
    snprintf(timestamp, sizeof(timestamp), "%s.%03uZ", seconds, ms);
    return cJSON_AddStringToObject(root, "timestamp", timestamp) != NULL;
}

// Usa as mesmas caixas postais da tela, sem retirar dados das filas.
// Nao registra amostras invalidas ou antigas como se fossem atuais.
static bool captureSample(TelemetrySample *sample, uint32_t bootId) {
    SystemTimings timingsCfg;
    system_timings_get(&timingsCfg);
    LocalTemperature local = {0};
    IspindelReading remote = {0};
    TemperatureControlStatus control = {0};
    FermentationRecipeStatus recipe = {0};
    const bool haveLocal = local_temperature_latest(&local);
    const bool haveRemote = ispindel_receiver_latest(&remote);
    const bool haveControl = temperature_control_latest(&control);
    const bool haveRecipe = fermentation_recipe_latest(&recipe);
    const int64_t nowUs = esp_timer_get_time();
    int64_t controlMaxAge = (int64_t)timingsCfg.controlPeriodMs * 4000;
    if (controlMaxAge < INT64_C(2000000)) controlMaxAge = INT64_C(2000000);
    int64_t recipeMaxAge = (int64_t)timingsCfg.recipePeriodMs * 3000;
    if (recipeMaxAge < INT64_C(2500000)) recipeMaxAge = INT64_C(2500000);
    const bool localOk = haveLocal && local.valid && isfinite(local.temperatureC) &&
        local.sampledAtUs >= 0 && nowUs >= local.sampledAtUs &&
        nowUs - local.sampledAtUs <= (int64_t)timingsCfg.dsFailsafeMs * 1000;
    const BrewTelemetry *p = &remote.packet;
    const bool remoteOk = haveRemote && ispindel_reading_is_current(&remote, nowUs) &&
        isfinite(p->temperatureC) && isfinite(p->tiltDegrees) && isfinite(p->gravity) && isfinite(p->batteryV);
    const bool controlOk = haveControl && nowUs >= control.updatedAtUs &&
        nowUs - control.updatedAtUs <= controlMaxAge;
    const bool recipeOk = haveRecipe && nowUs >= recipe.updatedAtUs &&
        nowUs - recipe.updatedAtUs <= recipeMaxAge;
    if (!localOk && !remoteOk && !controlOk && !recipeOk) return false;

    *sample = (TelemetrySample){
        .sampledAtUs = nowUs,
        .bootId = bootId,
    };
    (void)currentWallTimeMs(&sample->wallTimeMs);
    if (localOk) {
        sample->flags |= TELEMETRY_FLAG_LOCAL;
        sample->localTempC = local.temperatureC;
    }
    if (remoteOk) {
        sample->flags |= TELEMETRY_FLAG_REMOTE;
        sample->gravity = p->gravity;
        sample->remoteTempC = p->temperatureC;
        sample->tiltDegrees = p->tiltDegrees;
        sample->batteryV = p->batteryV;
        sample->sensorId = p->header.sensorId;
        sample->gravityUnit = p->header.gravityUnit;
    }
    if (controlOk) {
        sample->flags |= TELEMETRY_FLAG_CONTROL;
        sample->targetC = control.targetC;
        sample->waitSeconds = control.waitSeconds;
        sample->controlState = (uint8_t)control.state;
        if (control.enabled) sample->controlFlags |= TELEMETRY_CTRL_ENABLED;
        if (control.sensorValid) sample->controlFlags |= TELEMETRY_CTRL_SENSOR_VALID;
        if (control.heaterOn) sample->controlFlags |= TELEMETRY_CTRL_HEATER_ON;
        if (control.coolerOn) sample->controlFlags |= TELEMETRY_CTRL_COOLER_ON;
        if (control.sensorSource == TEMP_SOURCE_DS18B20) sample->controlFlags |= TELEMETRY_CTRL_SOURCE_DS18B20;
        else if (control.sensorSource == TEMP_SOURCE_ISPINDEL) sample->controlFlags |= TELEMETRY_CTRL_SOURCE_ISPINDEL;
    }
    if (recipeOk) {
        sample->flags |= TELEMETRY_FLAG_RECIPE;
        sample->recipeState = (uint8_t)recipe.state;
        sample->recipeStepIndex = recipe.stepIndex;
        sample->recipeStepCount = recipe.stepCount;
        sample->recipeReason = (uint8_t)recipe.reason;
        sample->recipeLastError = (int32_t)recipe.lastError;
        sample->elapsedDays = recipe.elapsedDays;
        sample->maximumDays = recipe.maximumDays;
        sample->gravityLimit = recipe.gravityLimit;
        if (recipe.gravityAvailable) sample->recipeFlags |= TELEMETRY_RECIPE_GRAVITY_AVAILABLE;
        if (recipe.storageOk) sample->recipeFlags |= TELEMETRY_RECIPE_STORAGE_OK;
        if (recipe.hasGravityLimit) sample->recipeFlags |= TELEMETRY_RECIPE_HAS_GRAVITY_LIMIT;
        memcpy(sample->recipeName, recipe.recipeName, sizeof(sample->recipeName));
        memcpy(sample->stepName, recipe.stepName, sizeof(sample->stepName));
        sample->recipeName[RECIPE_NAME_SIZE - 1] = '\0';
        sample->stepName[RECIPE_NAME_SIZE - 1] = '\0';
    }
    return true;
}

static int formatSamplePayload(const TelemetrySample *sample, uint32_t currentBootId,
                               char *payload, size_t capacity) {
    if (!sample || !sample->flags) return 0;
    cJSON *root = cJSON_CreateObject();
    if (!root) return -1;

    int64_t wallTimeMs = sample->wallTimeMs;
    if (wallTimeMs < WALL_CLOCK_MIN_SECONDS * INT64_C(1000) &&
        sample->bootId == currentBootId) {
        int64_t nowWallMs = 0;
        const int64_t nowUs = esp_timer_get_time();
        if (currentWallTimeMs(&nowWallMs) && nowUs >= sample->sampledAtUs) {
            const int64_t ageMs = (nowUs - sample->sampledAtUs) / 1000;
            if (nowWallMs - ageMs >= WALL_CLOCK_MIN_SECONDS * INT64_C(1000)) {
                wallTimeMs = nowWallMs - ageMs;
            }
        }
    }
    if (!addTimestampMs(root, wallTimeMs)) goto failure;

    int fields = 0;
    if ((sample->flags & TELEMETRY_FLAG_LOCAL) && isfinite(sample->localTempC)) {
        if (!cJSON_AddNumberToObject(root, "temperatura-local", round(sample->localTempC * 1000.0) / 1000.0))
            goto failure;
        ++fields;
    }
    if ((sample->flags & TELEMETRY_FLAG_REMOTE) &&
        isfinite(sample->gravity) && isfinite(sample->remoteTempC) &&
        isfinite(sample->tiltDegrees) && isfinite(sample->batteryV)) {
        const char *unit = sample->gravityUnit == BREW_UNIT_SG ? "sg" :
            sample->gravityUnit == BREW_UNIT_PLATO ? "plato" : "unknown";
        char sensorId[16];
        snprintf(sensorId, sizeof(sensorId), "%06" PRIX32, sample->sensorId);
        cJSON *gravity = cJSON_AddObjectToObject(root, "densidade");
        cJSON *context = gravity ? cJSON_AddObjectToObject(gravity, "context") : NULL;
        if (!context || !cJSON_AddNumberToObject(gravity, "value", round(sample->gravity * 1000000.0) / 1000000.0) ||
            !cJSON_AddStringToObject(context, "unit", unit) || !cJSON_AddStringToObject(context, "sensor_id", sensorId) ||
            !cJSON_AddNumberToObject(root, "temperatura-ispindel", round(sample->remoteTempC * 1000.0) / 1000.0) ||
            !cJSON_AddNumberToObject(root, "inclinacao", round(sample->tiltDegrees * 1000.0) / 1000.0) ||
            !cJSON_AddNumberToObject(root, "bateria", round(sample->batteryV * 1000.0) / 1000.0)) goto failure;
        fields += 4;
    }
    if ((sample->flags & TELEMETRY_FLAG_CONTROL) && isfinite(sample->targetC)) {
        const TemperatureControlState controlState = (TemperatureControlState)sample->controlState;
        cJSON *state = cJSON_AddObjectToObject(root, "estado-controle");
        cJSON *context = state ? cJSON_AddObjectToObject(state, "context") : NULL;
        const char *sensorSource = (sample->controlFlags & TELEMETRY_CTRL_SOURCE_DS18B20) ? "ds18b20" :
            (sample->controlFlags & TELEMETRY_CTRL_SOURCE_ISPINDEL) ? "ispindel" : "none";
        if (!context || !cJSON_AddNumberToObject(root, "temperatura-alvo", sample->targetC) ||
            !cJSON_AddNumberToObject(state, "value", sample->controlState) ||
            !cJSON_AddStringToObject(context, "estado", temperature_control_state_name(controlState)) ||
            !cJSON_AddBoolToObject(context, "habilitado", (sample->controlFlags & TELEMETRY_CTRL_ENABLED) != 0) ||
            !cJSON_AddBoolToObject(context, "sensor_valido", (sample->controlFlags & TELEMETRY_CTRL_SENSOR_VALID) != 0) ||
            !cJSON_AddStringToObject(context, "sensor_fonte", sensorSource) ||
            !cJSON_AddBoolToObject(context, "aquecedor", (sample->controlFlags & TELEMETRY_CTRL_HEATER_ON) != 0) ||
            !cJSON_AddBoolToObject(context, "refrigerador", (sample->controlFlags & TELEMETRY_CTRL_COOLER_ON) != 0) ||
            !cJSON_AddNumberToObject(context, "espera_s", sample->waitSeconds)) goto failure;
        fields += 2;
    }
    if ((sample->flags & TELEMETRY_FLAG_RECIPE) &&
        isfinite(sample->elapsedDays) && isfinite(sample->maximumDays)) {
        cJSON *stage = cJSON_AddObjectToObject(root, "etapa-fermentacao");
        cJSON *context = stage ? cJSON_AddObjectToObject(stage, "context") : NULL;
        const unsigned index = sample->recipeState == RECIPE_IDLE || !sample->recipeStepCount
            ? 0 : sample->recipeStepIndex + 1U;
        if (!context || !cJSON_AddNumberToObject(stage, "value", index) ||
            !cJSON_AddNumberToObject(context, "estado", sample->recipeState) ||
            !cJSON_AddStringToObject(context, "receita", sample->recipeName) ||
            !cJSON_AddStringToObject(context, "etapa", sample->stepName) ||
            !cJSON_AddNumberToObject(context, "total_etapas", sample->recipeStepCount) ||
            !cJSON_AddNumberToObject(context, "motivo", sample->recipeReason) ||
            !cJSON_AddBoolToObject(context, "densidade_disponivel",
                                   (sample->recipeFlags & TELEMETRY_RECIPE_GRAVITY_AVAILABLE) != 0) ||
            !cJSON_AddBoolToObject(context, "armazenamento_ok",
                                   (sample->recipeFlags & TELEMETRY_RECIPE_STORAGE_OK) != 0) ||
            !cJSON_AddNumberToObject(context, "erro", sample->recipeLastError) ||
            !cJSON_AddNumberToObject(root, "dias-etapa", round(sample->elapsedDays * 100000.0) / 100000.0) ||
            !cJSON_AddNumberToObject(root, "dias-max-etapa", sample->maximumDays)) goto failure;
        if ((sample->recipeFlags & TELEMETRY_RECIPE_HAS_GRAVITY_LIMIT) && isfinite(sample->gravityLimit) &&
            !cJSON_AddNumberToObject(context, "densidade_limite", sample->gravityLimit)) goto failure;
        fields += 3;
    }
    if (fields <= 0) {
        cJSON_Delete(root);
        return 0;
    }
    // Escrita limitada: inclui terminador e rejeita payload truncado.
    char *json = cJSON_PrintUnformatted(root);
    if (!json) goto failure;
    const size_t length = strlen(json);
    if (length + 1 > capacity) { cJSON_free(json); goto failure; }
    memcpy(payload, json, length + 1);
    cJSON_free(json);
    cJSON_Delete(root);
    return fields;
failure:
    cJSON_Delete(root);
    return -1;
}

static void receiveCommand(esp_mqtt_event_handle_t event) {
    const unsigned generation = atomic_load(&connection);
    if (!event || !(generation & 1) || atomic_load(&readyConnection) != generation) return;
    if (event->current_data_offset == 0) {
        resetCommandBody();
        if (event->retain || !event->topic || event->topic_len != sizeof(COMMAND_TOPIC) - 1 ||
            memcmp(event->topic, COMMAND_TOPIC, sizeof(COMMAND_TOPIC) - 1) ||
            event->total_data_len <= 0 || event->total_data_len > COMMAND_BODY_MAX) return;
        commandLength = (size_t)event->total_data_len;
        commandBody = malloc(commandLength + 1);
    }
    if (!commandBody) return;
    if (event->retain || event->data_len <= 0 || !event->data ||
        event->current_data_offset < 0 || (size_t)event->current_data_offset != commandReceived ||
        event->total_data_len != (int)commandLength ||
        (size_t)event->data_len > commandLength - commandReceived) {
        resetCommandBody();
        return;
    }
    memcpy(commandBody + commandReceived, event->data, (size_t)event->data_len);
    commandReceived += (size_t)event->data_len;
    if (commandReceived == commandLength) {
        commandBody[commandLength] = '\0';
        const IncomingCommand incoming = {commandBody, commandLength, generation};
        if (xQueueSend(receivedCommands, &incoming, 0) == pdTRUE) commandBody = NULL;
        resetCommandBody();
    }
}

static void onMqttEvent(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    (void)base;
    const esp_mqtt_event_handle_t event = data;
    switch (id) {
        case MQTT_EVENT_CONNECTED:
            resetCommandBody();
            atomic_store(&readyConnection, 0);
            atomic_store(&connection, (atomic_load(&connection) + 2) | 1);
            commandSubscription = esp_mqtt_client_subscribe(event->client, COMMAND_TOPIC, 1);
            ESP_LOGI(TAG, "MQTT conectado. Telemetria em %s", TELEMETRY_TOPIC);
            if (commandSubscription < 0) ESP_LOGW(TAG, "Falha ao assinar %s", COMMAND_TOPIC);
            break;
        case MQTT_EVENT_SUBSCRIBED:
            if (event->msg_id != commandSubscription) break;
            if (event->data_len > 0 && event->data && (unsigned char)event->data[0] >= 0x80) {
                ESP_LOGW(TAG, "Broker recusou a assinatura de %s", COMMAND_TOPIC);
                break;
            }
            atomic_store(&readyConnection, atomic_load(&connection));
            ESP_LOGI(TAG, "Assinatura confirmada: %s", COMMAND_TOPIC);
            break;
        case MQTT_EVENT_DATA:
            receiveCommand(event);
            break;
        case MQTT_EVENT_PUBLISHED:
            if (publishedEvents) {
                const PublishedEvent published = {event->msg_id, atomic_load(&connection)};
                (void)xQueueSend(publishedEvents, &published, 0);
            }
            break;
        case MQTT_EVENT_DISCONNECTED:
            atomic_store(&connection, atomic_load(&connection) & ~1U);
            atomic_store(&readyConnection, 0);
            resetCommandBody();
            ESP_LOGW(TAG, "MQTT desconectado");
            break;
        case MQTT_EVENT_ERROR:
            ESP_LOGW(TAG, "Falha MQTT. Confira o endereco do broker e a credencial do ESP.");
            break;
        default:
            break;
    }
}

static void publishResult(esp_mqtt_client_handle_t client, const char *id, esp_err_t error, bool stored,
                          const char *invalidCode) {
    char payload[192];
    const char *outcome = error == ESP_OK ? "applied" : "rejected";
    const char *code = error == ESP_OK ? "ok" :
        error == ESP_ERR_INVALID_ARG ? invalidCode :
        error == ESP_ERR_NOT_SUPPORTED ? "wifi_requires_tls" :
        error == ESP_ERR_INVALID_STATE ? "state_changed" :
        error == ESP_ERR_TIMEOUT || error == ESP_ERR_NO_MEM ? "busy" : "control_error";
    snprintf(payload, sizeof(payload),
        "{\"kind\":\"result\",\"id\":\"%s\",\"outcome\":\"%s\",\"code\":\"%s\",\"storage_ok\":%s}",
        id, outcome, code, stored ? "true" : "false");
    if (esp_mqtt_client_enqueue(client, STATE_TOPIC, payload, 0, 1, 0, false) < 0)
        ESP_LOGW(TAG, "Falha ao enviar confirmacao do comando");
}

static bool validRequestId(const char *id) {
    if (strlen(id) != 36) return false;
    for (size_t i = 0; i < 36; ++i) {
        const char c = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

static bool uint32Field(const cJSON *field) {
    return cJSON_IsNumber(field) && field->valuedouble >= 0 &&
        field->valuedouble <= UINT32_MAX && floor(field->valuedouble) == field->valuedouble;
}

static bool boundedInteger(const cJSON *root, const char *key, unsigned minimum, unsigned maximum,
                           unsigned *value) {
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!uint32Field(field) || field->valuedouble < minimum || field->valuedouble > maximum) return false;
    *value = (unsigned)field->valuedouble;
    return true;
}

static esp_err_t saveRemoteTimings(const cJSON *root) {
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "timings");
    if (cJSON_GetArraySize(root) != 6 || !uniqueFields(t) || cJSON_GetArraySize(t) != 11)
        return ESP_ERR_INVALID_ARG;
    unsigned dsSampleMs, controlPeriodMs, compressorOffS, compressorOnS, changeoverS;
    unsigned dsFailsafeMs, ispindelStaleS, mqttIntervalS, recipePeriodMs, recipeSaveS, telegramDevS;
    const bool valid =
        boundedInteger(t, "ds_sample_ms", TIMING_DS_SAMPLE_MIN_MS, TIMING_DS_SAMPLE_MAX_MS, &dsSampleMs) &&
        boundedInteger(t, "control_period_ms", TIMING_CONTROL_PERIOD_MIN_MS, TIMING_CONTROL_PERIOD_MAX_MS, &controlPeriodMs) &&
        boundedInteger(t, "compressor_off_s", TIMING_COMPRESSOR_OFF_MIN_S, TIMING_COMPRESSOR_OFF_MAX_S, &compressorOffS) &&
        boundedInteger(t, "compressor_on_s", TIMING_COMPRESSOR_ON_MIN_S, TIMING_COMPRESSOR_ON_MAX_S, &compressorOnS) &&
        boundedInteger(t, "changeover_s", TIMING_CHANGEOVER_MIN_S, TIMING_CHANGEOVER_MAX_S, &changeoverS) &&
        boundedInteger(t, "ds_failsafe_ms", TIMING_DS_FAILSAFE_MIN_MS, TIMING_DS_FAILSAFE_MAX_MS, &dsFailsafeMs) &&
        boundedInteger(t, "ispindel_stale_s", TIMING_ISPINDEL_STALE_MIN_S, TIMING_ISPINDEL_STALE_MAX_S, &ispindelStaleS) &&
        boundedInteger(t, "mqtt_interval_s", TIMING_MQTT_INTERVAL_MIN_S, TIMING_MQTT_INTERVAL_MAX_S, &mqttIntervalS) &&
        boundedInteger(t, "recipe_period_ms", TIMING_RECIPE_PERIOD_MIN_MS, TIMING_RECIPE_PERIOD_MAX_MS, &recipePeriodMs) &&
        boundedInteger(t, "recipe_save_s", TIMING_RECIPE_SAVE_MIN_S, TIMING_RECIPE_SAVE_MAX_S, &recipeSaveS) &&
        boundedInteger(t, "telegram_deviation_s", TIMING_TELEGRAM_DEV_MIN_S, TIMING_TELEGRAM_DEV_MAX_S, &telegramDevS);
    if (!valid) return ESP_ERR_INVALID_ARG;
    const SystemTimings candidate = {
        .dsSampleMs = dsSampleMs,
        .controlPeriodMs = controlPeriodMs,
        .compressorOffS = compressorOffS,
        .compressorOnS = compressorOnS,
        .changeoverS = changeoverS,
        .dsFailsafeMs = dsFailsafeMs,
        .ispindelStaleS = ispindelStaleS,
        .mqttIntervalS = mqttIntervalS,
        .recipePeriodMs = recipePeriodMs,
        .recipeSaveS = recipeSaveS,
        .telegramDeviationS = telegramDevS,
    };
    return system_timings_set(&candidate);
}

static esp_err_t saveRemoteSettings(const cJSON *root, bool wifi, bool timings) {
    if (timings) return saveRemoteTimings(root);
    if (wifi) {
        if (!encryptedBroker()) return ESP_ERR_NOT_SUPPORTED;
        const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "ssid"));
        const char *password = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "password"));
        const char *username = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "username"));
        const char *identity = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "identity"));
        if (cJSON_GetArraySize(root) != 9 || !ssid || !password || !username || !identity)
            return ESP_ERR_INVALID_ARG;
        return wifi_station_set_uplink_remote(ssid, password, username, identity);
    }
    unsigned heating, cooling;
    if (cJSON_GetArraySize(root) != 7 ||
        !boundedInteger(root, "heating_centic", 10, 500, &heating) ||
        !boundedInteger(root, "cooling_centic", 10, 500, &cooling)) return ESP_ERR_INVALID_ARG;
    return fermentation_recipe_set_hysteresis(heating, cooling);
}

static void dispatchCommand(esp_mqtt_client_handle_t client, const IncomingCommand *command,
                            const char *session, PendingCommand *pending) {
    static char seen[32][37];
    static unsigned nextSeen;
    static uint32_t lastTicket;
    if (memchr(command->body, 0, command->length) ||
        !commandStructureSafe(command->body, command->length)) return;
    cJSON *root = cJSON_ParseWithLengthOpts(command->body, command->length + 1, NULL, true);
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    const cJSON *token = cJSON_GetObjectItemCaseSensitive(root, "session");
    const cJSON *lease = cJSON_GetObjectItemCaseSensitive(root, "lease");
    const cJSON *revision = cJSON_GetObjectItemCaseSensitive(root, "revision");
    const cJSON *action = cJSON_GetObjectItemCaseSensitive(root, "action");
    const cJSON *profile = cJSON_GetObjectItemCaseSensitive(root, "recipe");
    const uint32_t nowSeconds = esp_timer_get_time() / 1000000;
    if (!uniqueFields(root) || !cJSON_IsString(id) || !validRequestId(id->valuestring) ||
        !cJSON_IsString(token) || strcmp(token->valuestring, session) ||
        !uint32Field(lease) || lease->valuedouble > nowSeconds ||
        nowSeconds - (uint32_t)lease->valuedouble > COMMAND_MAX_AGE_SECONDS ||
        !uint32Field(revision) || !cJSON_IsString(action)) goto cleanup;
    for (size_t i = 0; i < sizeof(seen) / sizeof(seen[0]); ++i) {
        if (!strcmp(seen[i], id->valuestring)) goto cleanup;
    }
    strcpy(seen[nextSeen], id->valuestring);
    nextSeen = (nextSeen + 1) % (sizeof(seen) / sizeof(seen[0]));
    const bool cancel = !strcmp(action->valuestring, "cancel");
    const bool start = !strcmp(action->valuestring, "start");
    const bool skip = !strcmp(action->valuestring, "skip");
    const bool wifi = !strcmp(action->valuestring, "wifi");
    const bool hysteresis = !strcmp(action->valuestring, "hysteresis");
    const bool timings = !strcmp(action->valuestring, "timings");
    const char *invalidCode = wifi ? "invalid_uplink" : hysteresis ? "invalid_hysteresis" :
        timings ? "invalid_timings" : skip ? "invalid_step" : "invalid_recipe";
    const uint32_t expectedRevision = (uint32_t)revision->valuedouble;
    unsigned step;
    esp_err_t result = ESP_ERR_INVALID_ARG;
    if (atomic_load(&readyConnection) != command->connection) goto cleanup;
    if (wifi || hysteresis || timings) {
        FermentationRecipeStatus status;
        result = pending->ticket ? ESP_ERR_TIMEOUT :
            (!fermentation_recipe_latest(&status) || status.revision != expectedRevision)
                ? ESP_ERR_INVALID_STATE : saveRemoteSettings(root, wifi, timings);
        publishResult(client, id->valuestring, result, result == ESP_OK, invalidCode);
        goto cleanup;
    }
    if (pending->ticket) {
        result = ESP_ERR_TIMEOUT;
    } else if ((cancel && !profile) || (start && cJSON_IsObject(profile)) ||
               (skip && cJSON_GetArraySize(root) == 6 &&
                boundedInteger(root, "step", 1, RECIPE_MAX_STEPS, &step))) {
        char *recipe = start ? cJSON_PrintUnformatted(profile) : NULL;
        if (++lastTicket == 0) ++lastTicket;
        if (atomic_load(&readyConnection) != command->connection) {
            cJSON_free(recipe);
            goto cleanup;
        }
        const int64_t expiresAtUs = ((int64_t)lease->valuedouble + COMMAND_MAX_AGE_SECONDS + 1) * 1000000;
        if (skip) {
            result = fermentation_recipe_skip_remote(step - 1, expectedRevision, lastTicket, expiresAtUs);
        } else {
            result = start && !recipe ? ESP_ERR_NO_MEM : fermentation_recipe_submit_remote(
                recipe, recipe ? strlen(recipe) : 0, expectedRevision, lastTicket, expiresAtUs);
        }
        cJSON_free(recipe);
        if (result == ESP_OK) {
            *pending = (PendingCommand){.ticket = lastTicket, .cancel = cancel,
                .resultDeadlineUs = esp_timer_get_time() + INT64_C(6000000)};
            strcpy(pending->id, id->valuestring);
        }
    }
    if (result != ESP_OK) publishResult(client, id->valuestring, result, false, invalidCode);
cleanup:
    cJSON_Delete(root);
}

static bool publishState(esp_mqtt_client_handle_t client, const char *session) {
    FermentationRecipeStatus run, verified;
    TemperatureControlStatus control;
    TemperatureControlSettings settings;
    if (!fermentation_recipe_latest(&run) || !temperature_control_latest(&control)) return false;
    temperature_control_get_settings(&settings);
    FermentationRecipe *profile = malloc(sizeof(*profile));
    if (!profile) return false;
    cJSON *recipe = fermentation_recipe_current(profile) ? fermentation_recipe_json(profile) : cJSON_CreateNull();
    free(profile);
    if (!recipe || !fermentation_recipe_latest(&verified) || verified.revision != run.revision) {
        cJSON_Delete(recipe);
        return false;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root || !cJSON_AddItemToObject(root, "recipe", recipe)) {
        cJSON_Delete(recipe);
        cJSON_Delete(root);
        return false;
    }
    char ssid[33] = {0};
    wifi_ap_record_t ap;
    if (wifi_station_is_connected() && esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
        memcpy(ssid, ap.ssid, sizeof(ssid) - 1);
    SystemTimings timingsCfg;
    system_timings_get(&timingsCfg);
    cJSON *timings = cJSON_AddObjectToObject(root, "timings");
    const bool timingsOk = timings != NULL &&
        cJSON_AddNumberToObject(timings, "ds_sample_ms", timingsCfg.dsSampleMs) &&
        cJSON_AddNumberToObject(timings, "control_period_ms", timingsCfg.controlPeriodMs) &&
        cJSON_AddNumberToObject(timings, "compressor_off_s", timingsCfg.compressorOffS) &&
        cJSON_AddNumberToObject(timings, "compressor_on_s", timingsCfg.compressorOnS) &&
        cJSON_AddNumberToObject(timings, "changeover_s", timingsCfg.changeoverS) &&
        cJSON_AddNumberToObject(timings, "ds_failsafe_ms", timingsCfg.dsFailsafeMs) &&
        cJSON_AddNumberToObject(timings, "ispindel_stale_s", timingsCfg.ispindelStaleS) &&
        cJSON_AddNumberToObject(timings, "mqtt_interval_s", timingsCfg.mqttIntervalS) &&
        cJSON_AddNumberToObject(timings, "recipe_period_ms", timingsCfg.recipePeriodMs) &&
        cJSON_AddNumberToObject(timings, "recipe_save_s", timingsCfg.recipeSaveS) &&
        cJSON_AddNumberToObject(timings, "telegram_deviation_s", timingsCfg.telegramDeviationS);
    const bool complete = timingsOk &&
        cJSON_AddStringToObject(root, "kind", "state") &&
        cJSON_AddStringToObject(root, "session", session) &&
        cJSON_AddNumberToObject(root, "lease", (uint32_t)(esp_timer_get_time() / 1000000)) &&
        cJSON_AddNumberToObject(root, "revision", run.revision) &&
        cJSON_AddNumberToObject(root, "state", run.state) &&
        cJSON_AddNumberToObject(root, "step", run.stepCount ? run.stepIndex + 1 : 0) &&
        cJSON_AddBoolToObject(root, "storage_ok", run.storageOk) &&
        cJSON_AddBoolToObject(root, "control_enabled", control.enabled) &&
        cJSON_AddStringToObject(root, "control_sensor_source", temperature_control_source_name(control.sensorSource)) &&
        cJSON_AddBoolToObject(root, "all_sensors_failed", run.allSensorsFailed) &&
        cJSON_AddNumberToObject(root, "heating_centic", lround(settings.heatingDifferentialC * 100.0)) &&
        cJSON_AddNumberToObject(root, "cooling_centic", lround(settings.coolingDifferentialC * 100.0)) &&
        cJSON_AddBoolToObject(root, "uplink_configurable", encryptedBroker() && wifi_station_can_configure()) &&
        cJSON_AddBoolToObject(root, "uplink_enterprise", wifi_station_supports_enterprise()) &&
        cJSON_AddStringToObject(root, "uplink_ssid", ssid) &&
        cJSON_AddNumberToObject(root, "target_min_c", settings.minimumC + settings.heatingDifferentialC) &&
        cJSON_AddNumberToObject(root, "target_max_c", settings.maximumC - settings.coolingDifferentialC);
    char *payload = complete ? cJSON_PrintUnformatted(root) : NULL;
    const bool sent = payload && esp_mqtt_client_publish(client, STATE_TOPIC, payload, 0, 0, 0) >= 0;
    cJSON_free(payload);
    cJSON_Delete(root);
    return sent;
}

static bool validLabel(const char *label) {
    const size_t length = strlen(label);
    if (!length || length > 40 || label[0] == '-') return false;
    for (size_t i = 0; i < length; ++i) {
        const char c = label[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    }
    return true;
}

static void storeSampleLocally(const TelemetrySample *sample, uint32_t *overwrittenLogged,
                               bool *offlineNoticeLogged) {
    if (!telemetry_storage_ready()) return;
    if (!telemetry_storage_push(sample)) {
        ESP_LOGW(TAG, "Falha ao gravar telemetria no buffer local");
        return;
    }
    const uint32_t count = telemetry_storage_count();
    if (!*offlineNoticeLogged) {
        ESP_LOGI(TAG, "Sem conexao MQTT ativa: gravando telemetria no buffer local (%" PRIu32 " pendente(s))",
                 count);
        *offlineNoticeLogged = true;
    }
    const uint32_t overwritten = telemetry_storage_overwritten();
    if (overwritten != *overwrittenLogged) {
        ESP_LOGW(TAG, "Buffer local cheio: %" PRIu32 " amostra(s) mais antiga(s) sobrescrita(s)",
                 overwritten - *overwrittenLogged);
        *overwrittenLogged = overwritten;
    }
}

static void brokerTask(void *context) {
    (void)context;
    (void)telemetry_storage_init();
    uint32_t bootId = esp_random();
    if (!bootId) bootId = 1;

    uint8_t mac[6];
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao obter MAC para o cliente MQTT");
        vTaskDelete(NULL);
        return;
    }
    char clientId[32];
    snprintf(clientId, sizeof(clientId), "beer-monitor-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    const esp_mqtt_client_config_t config = {
        .broker.address.uri = CONFIG_BEER_MQTT_URI,
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        .broker.verification.crt_bundle_attach = encryptedBroker() ? esp_crt_bundle_attach : NULL,
#endif
        .credentials.client_id = clientId,
        .credentials.username = CONFIG_BEER_MQTT_DEVICE,
        .credentials.authentication.password = CONFIG_BEER_MQTT_PASSWORD,
        .session.protocol_ver = MQTT_PROTOCOL_V_3_1_1,
        .session.keepalive = 15,
        .network.reconnect_timeout_ms = 5000,
        .network.timeout_ms = 3000,
        .buffer.size = 4096,
        .task.priority = 2,
        .task.stack_size = 6144,
        .outbox.limit = 16384,
    };

    static char payload[3072];
    esp_mqtt_client_handle_t client = NULL;
    int64_t lastClientAttemptUs = 0;
    bool attemptedClient = false;
    char session[33] = "";
    PendingCommand pending = {0};
    FermentationRecipeResult result = {0};
    InFlightTelemetry inFlight = {0};
    unsigned generation = 0;
    TickType_t lastState = 0;
    int64_t lastTelemetryUs = 0;
    int64_t connectedAtUs = 0;
    int64_t nextFlushAtUs = 0;
    uint32_t overwrittenLogged = telemetry_storage_overwritten();
    bool offlineNoticeLogged = false;
    bool publishSoon = true, telemetrySoon = true;

    for (;;) {
        SystemTimings loopTimings;
        system_timings_get(&loopTimings);
        const int64_t intervalUs = (int64_t)loopTimings.mqttIntervalS * 1000000;
        const int64_t loopNowUs = esp_timer_get_time();
        if (!client && wifi_station_is_connected() &&
            (!attemptedClient || loopNowUs - lastClientAttemptUs >= CLIENT_RETRY_US)) {
            attemptedClient = true;
            lastClientAttemptUs = loopNowUs;
            client = esp_mqtt_client_init(&config);
            if (!client ||
                esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, onMqttEvent, NULL) != ESP_OK ||
                esp_mqtt_client_start(client) != ESP_OK) {
                if (client) {
                    esp_mqtt_client_destroy(client);
                    client = NULL;
                }
                ESP_LOGW(TAG, "Falha ao iniciar cliente MQTT; nova tentativa em 5 s");
            }
        }

        const bool activeTransfer = client != NULL && (generation & 1) &&
            (inFlight.kind != INFLIGHT_NONE || telemetry_storage_count() > 0);
        IncomingCommand command;
        if (xQueueReceive(receivedCommands, &command, pdMS_TO_TICKS(activeTransfer ? 50 : 200)) == pdTRUE) {
            if (client && command.connection == generation && atomic_load(&readyConnection) == generation)
                dispatchCommand(client, &command, session, &pending);
            free(command.body);
        }

        // Processa confirmacoes QoS 1 recebidas antes de tratar eventual desconexao posterior.
        PublishedEvent pub;
        while (xQueueReceive(publishedEvents, &pub, 0) == pdTRUE) {
            if (inFlight.kind != INFLIGHT_NONE &&
                pub.generation == inFlight.generation &&
                pub.msgId == inFlight.msgId) {
                if (inFlight.kind == INFLIGHT_BUFFERED) {
                    const int64_t ackNowUs = esp_timer_get_time();
                    if (!telemetry_storage_ack()) {
                        ESP_LOGW(TAG, "Falha ao confirmar remocao no buffer local");
                        nextFlushAtUs = ackNowUs + FLUSH_RETRY_US;
                    } else {
                        const uint32_t remaining = telemetry_storage_count();
                        if (remaining == 0) {
                            offlineNoticeLogged = false;
                            ESP_LOGI(TAG, "Buffer local sincronizado com sucesso");
                        }
                        nextFlushAtUs = ackNowUs + FLUSH_PACE_US;
                    }
                }
                inFlight.kind = INFLIGHT_NONE;
            }
        }

        const unsigned current = atomic_load(&connection);
        if (current != generation) {
            generation = current;
            if (inFlight.kind == INFLIGHT_LIVE) {
                storeSampleLocally(&inFlight.sample, &overwrittenLogged, &offlineNoticeLogged);
            }
            inFlight.kind = INFLIGHT_NONE;
            if (generation & 1) {
                uint8_t random[16];
                esp_fill_random(random, sizeof(random));
                for (size_t i = 0; i < sizeof(random); ++i) snprintf(session + 2 * i, 3, "%02x", random[i]);
                connectedAtUs = esp_timer_get_time();
                nextFlushAtUs = connectedAtUs;
                publishSoon = true;
                const uint32_t pendingBuffered = telemetry_storage_count();
                if (pendingBuffered == 0) {
                    telemetrySoon = true;
                } else {
                    ESP_LOGI(TAG, "Conexao MQTT ativa: enviando %" PRIu32 " amostra(s) do buffer local",
                             pendingBuffered);
                }
            }
        }

        if (pending.ticket) {
            FermentationRecipeResult received;
            if (fermentation_recipe_remote_result(&received) && received.ticket == pending.ticket)
                result = received;
            // Cancellation is confirmed only after the thermal task reports both outputs off.
            TemperatureControlStatus control;
            const bool outputsOff = temperature_control_latest(&control) && !control.enabled &&
                !control.heaterOn && !control.coolerOn;
            if (result.ticket && (result.error != ESP_OK || !pending.cancel || outputsOff)) {
                if (client && (atomic_load(&connection) & 1))
                    publishResult(client, pending.id, result.error, result.storageOk, "invalid_recipe");
                pending.ticket = result.ticket = 0;
                publishSoon = telemetrySoon = true;
            } else if (esp_timer_get_time() > pending.resultDeadlineUs) {
                pending.ticket = result.ticket = 0;
                publishSoon = telemetrySoon = true;
            }
        }

        const int64_t nowUs = esp_timer_get_time();
        if (inFlight.kind != INFLIGHT_NONE && nowUs - inFlight.sentAtUs >= INFLIGHT_TIMEOUT_US) {
            ESP_LOGW(TAG, "Tempo esgotado aguardando confirmacao MQTT da telemetria");
            if (inFlight.kind == INFLIGHT_LIVE) {
                storeSampleLocally(&inFlight.sample, &overwrittenLogged, &offlineNoticeLogged);
            }
            inFlight.kind = INFLIGHT_NONE;
            nextFlushAtUs = nowUs + FLUSH_RETRY_US;
        }

        const bool online = client != NULL && (generation & 1) && atomic_load(&connection) == generation;
        if (telemetrySoon || nowUs - lastTelemetryUs >= intervalUs) {
            TelemetrySample sample = {0};
            if (captureSample(&sample, bootId)) {
                const bool canSendDirectly = online &&
                    telemetry_storage_count() == 0 &&
                    inFlight.kind == INFLIGHT_NONE;
                if (canSendDirectly) {
                    const int fields = formatSamplePayload(&sample, bootId, payload, sizeof(payload));
                    const int msgId = fields > 0
                        ? esp_mqtt_client_enqueue(client, TELEMETRY_TOPIC, payload, 0, 1, 0, false) : -1;
                    if (msgId > 0) {
                        inFlight = (InFlightTelemetry){
                            .kind = INFLIGHT_LIVE,
                            .msgId = msgId,
                            .generation = generation,
                            .sentAtUs = nowUs,
                            .sample = sample,
                        };
                    } else if (fields > 0) {
                        ESP_LOGW(TAG, "Falha ao enfileirar telemetria; salvando no buffer local");
                        storeSampleLocally(&sample, &overwrittenLogged, &offlineNoticeLogged);
                    }
                } else {
                    if (inFlight.kind == INFLIGHT_LIVE) {
                        storeSampleLocally(&inFlight.sample, &overwrittenLogged, &offlineNoticeLogged);
                        inFlight.kind = INFLIGHT_NONE;
                    }
                    storeSampleLocally(&sample, &overwrittenLogged, &offlineNoticeLogged);
                }
                lastTelemetryUs = nowUs;
                telemetrySoon = false;
            } else if (!telemetrySoon) {
                lastTelemetryUs = nowUs;
            }
        }

        if (!online) continue;

        const TickType_t now = xTaskGetTickCount();
        if (atomic_load(&readyConnection) == generation &&
            (publishSoon || now - lastState >= pdMS_TO_TICKS(STATE_INTERVAL_MS))) {
            (void)publishState(client, session);
            lastState = now;
            publishSoon = false;
        }

        if (inFlight.kind == INFLIGHT_NONE &&
            telemetry_storage_count() > 0 &&
            nowUs >= nextFlushAtUs) {
            TelemetrySample buffered = {0};
            if (!telemetry_storage_peek(&buffered)) {
                ESP_LOGW(TAG, "Falha ao ler amostra pendente do buffer local");
                nextFlushAtUs = nowUs + FLUSH_RETRY_US;
            } else {
                int64_t wallNowMs = 0;
                const bool waitingForClock =
                    buffered.wallTimeMs < WALL_CLOCK_MIN_SECONDS * INT64_C(1000) &&
                    buffered.bootId == bootId &&
                    !currentWallTimeMs(&wallNowMs) &&
                    nowUs - connectedAtUs < CLOCK_WAIT_US;
                if (!waitingForClock) {
                    const int fields = formatSamplePayload(&buffered, bootId, payload, sizeof(payload));
                    if (fields <= 0) {
                        (void)telemetry_storage_ack();
                        nextFlushAtUs = nowUs + FLUSH_PACE_US;
                    } else {
                        const int msgId = esp_mqtt_client_enqueue(
                            client, TELEMETRY_TOPIC, payload, 0, 1, 0, false);
                        if (msgId > 0) {
                            inFlight = (InFlightTelemetry){
                                .kind = INFLIGHT_BUFFERED,
                                .msgId = msgId,
                                .generation = generation,
                                .sentAtUs = nowUs,
                            };
                        } else {
                            ESP_LOGW(TAG, "Falha ao enfileirar amostra do buffer; nova tentativa em 1 s");
                            nextFlushAtUs = nowUs + FLUSH_RETRY_US;
                        }
                    }
                }
            }
        }
    }
}
#endif

void broker_mqtt_start(void) {
#if CONFIG_BEER_LOCAL_MQTT
    if (!CONFIG_BEER_MQTT_URI[0] || !CONFIG_BEER_MQTT_PASSWORD[0]) {
        ESP_LOGW(TAG, "Configure a URI e a senha MQTT no menuconfig");
        return;
    }
    if (!validLabel(CONFIG_BEER_MQTT_DEVICE)) {
        ESP_LOGE(TAG, "Identificador MQTT invalido");
        return;
    }
    receivedCommands = xQueueCreate(1, sizeof(IncomingCommand));
    publishedEvents = xQueueCreate(8, sizeof(PublishedEvent));
    if (!receivedCommands || !publishedEvents ||
        xTaskCreate(brokerTask, "broker_mqtt", 8192, NULL, 1, NULL) != pdPASS) {
        if (receivedCommands) vQueueDelete(receivedCommands);
        if (publishedEvents) vQueueDelete(publishedEvents);
        ESP_LOGE(TAG, "Falha ao criar tarefa MQTT");
    }
#endif
}
