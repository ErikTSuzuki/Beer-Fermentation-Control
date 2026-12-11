#include "FermentationRecipe.h"
#include "IspindelReceiver.h"
#include "SystemTimings.h"
#include "TemperatureControl.h"
#include "sdkconfig.h"

#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "RECIPE";
static QueueHandle_t commands, statuses, profiles, remoteResults;
static SemaphoreHandle_t recipeLock;
static nvs_handle_t storage;
static bool storageOpen, storageOk;
static esp_err_t lastError;
static FermentationRecipe recipe;
static FermentationRecipeProgress progress;
static int64_t lastSaveAttemptUs;
static bool pendingSave;
static uint32_t revision;

typedef enum { RECIPE_COMMAND_START, RECIPE_COMMAND_CANCEL, RECIPE_COMMAND_SKIP } CommandKind;
typedef struct {
    CommandKind kind;
    uint8_t expectedStep;
    uint32_t expectedRevision, ticket;
    int64_t expiresAtUs;
    FermentationRecipe recipe;
} RecipeCommand;
typedef struct {
    char name[RECIPE_NAME_SIZE];
    float targetC;
    int64_t maximumUs;
    float gravityLimit;
    bool hasGravityLimit;
} LegacyFermentationStepV1;

typedef struct {
    char name[RECIPE_NAME_SIZE];
    uint8_t gravityUnit;
    uint8_t confirmationSamples;
    uint8_t stepCount;
    LegacyFermentationStepV1 steps[RECIPE_MAX_STEPS];
} LegacyFermentationRecipeV1;

typedef struct {
    uint32_t magic, version;
    LegacyFermentationRecipeV1 recipe;
    uint8_t state, reason, stepIndex;
    int64_t elapsedUs;
} SavedRecipeV1;

typedef struct {
    uint32_t magic, version;
    FermentationRecipe recipe;
    uint8_t state, reason, stepIndex;
    int64_t elapsedUs;
} SavedRecipe;

static bool targetsFit(const FermentationRecipe *candidate, const TemperatureControlSettings *settings) {
    for (unsigned i = 0; i < candidate->stepCount; ++i)
        if (!temperature_control_settings_valid(settings, candidate->steps[i].targetC)) return false;
    return true;
}

static bool targetsValid(const FermentationRecipe *candidate) {
    TemperatureControlSettings settings;
    temperature_control_get_settings(&settings);
    return targetsFit(candidate, &settings);
}

static bool disableControl(void) {
    TemperatureControlStatus status;
    return temperature_control_latest(&status) && temperature_control_set_target(status.targetC, false);
}

static bool applyTarget(void) {
    if (progress.state != RECIPE_RUNNING && progress.state != RECIPE_COMPLETED) return true;
    if (progress.state == RECIPE_COMPLETED && progress.reason == RECIPE_REASON_SENSOR_FAILSAFE) {
        return disableControl();
    }
    if (temperature_control_set_target(recipe.steps[progress.stepIndex].targetC, true)) return true;
    progress.state = RECIPE_FAULT;
    lastError = ESP_ERR_INVALID_STATE;
    disableControl();
    return false;
}

static void saveProgress(int64_t nowUs) {
    lastSaveAttemptUs = nowUs;
    SavedRecipe saved = {.magic = UINT32_C(0x52435031), .version = 2,
        .recipe = recipe, .state = (uint8_t)progress.state, .reason = (uint8_t)progress.reason,
        .stepIndex = progress.stepIndex, .elapsedUs = progress.elapsedUs};
    esp_err_t result = storageOpen
        ? nvs_set_blob(storage, "run", &saved, sizeof(saved)) : ESP_ERR_INVALID_STATE;
    if (result == ESP_OK) result = nvs_commit(storage);
    storageOk = result == ESP_OK;
    pendingSave = !storageOk;
    if (result != ESP_OK) {
        if (result != lastError) ESP_LOGE(TAG, "Falha ao salvar progresso: %s", esp_err_to_name(result));
        lastError = result;
    } else lastError = ESP_OK;
}

static void publishStatus(bool gravityAvailable, bool allSensorsFailed, int64_t nowUs) {
    FermentationRecipeStatus status = {.state = progress.state, .reason = progress.reason,
        .stepIndex = progress.stepIndex, .stepCount = recipe.stepCount,
        .gravityUnit = recipe.gravityUnit, .confirmationCount = progress.confirmationCount,
        .tempConfirmationCount = progress.tempConfirmationCount,
        .gravityAvailable = gravityAvailable, .allSensorsFailed = allSensorsFailed,
        .storageOk = storageOk, .lastError = lastError, .updatedAtUs = nowUs, .revision = revision};
    memcpy(status.recipeName, recipe.name, sizeof(status.recipeName));
    if (recipe.stepCount && progress.stepIndex < recipe.stepCount) {
        const FermentationStep *step = &recipe.steps[progress.stepIndex];
        memcpy(status.stepName, step->name, sizeof(status.stepName));
        status.targetC = step->targetC;
        status.elapsedDays = (double)progress.elapsedUs / RECIPE_DAY_US;
        status.maximumDays = (double)step->maximumUs / RECIPE_DAY_US;
        status.hasGravityLimit = step->hasGravityLimit;
        status.useTime = step->useTime;
        status.useTemperature = step->useTemperature;
        status.conditionMode = step->conditionMode;
        status.gravityLimit = step->gravityLimit;
    }
    xQueueOverwrite(statuses, &status);
}

static bool beginRecipe(const FermentationRecipe *candidate, int64_t nowUs) {
    recipe = *candidate;
    xQueueOverwrite(profiles, &recipe);
    fermentation_recipe_begin(&progress, nowUs);
    saveProgress(nowUs);
    const bool applied = applyTarget();
    ESP_LOGI(TAG, "Receita '%s' iniciada: etapa 1/%u '%s', alvo=%.2f C",
             recipe.name, recipe.stepCount, recipe.steps[0].name, (double)recipe.steps[0].targetC);
    return applied;
}

static RecipeGravitySample gravitySample(void) {
    IspindelReading reading = {0};
    const bool have = ispindel_receiver_latest(&reading);
    return (RecipeGravitySample){.valid = have && ispindel_reading_is_current(&reading, esp_timer_get_time()),
        .unit = reading.packet.header.gravityUnit, .gravity = reading.packet.gravity,
        .receivedAtUs = reading.receivedAtUs, .sensorId = reading.packet.header.sensorId,
        .bootId = reading.packet.header.bootId, .sequence = reading.packet.header.sequence};
}

static RecipeTemperatureSample temperatureSample(int64_t nowUs, uint32_t controlPeriodMs) {
    TemperatureControlStatus control = {0};
    TemperatureControlSettings settings = {0};
    temperature_control_get_settings(&settings);
    int64_t maxAgeUs = (int64_t)controlPeriodMs * 4000;
    if (maxAgeUs < INT64_C(2000000)) maxAgeUs = INT64_C(2000000);
    const bool ok = temperature_control_latest(&control) && control.sensorValid &&
        nowUs >= control.updatedAtUs && nowUs - control.updatedAtUs <= maxAgeUs;
    return (RecipeTemperatureSample){
        .valid = ok,
        .temperatureC = control.measuredC,
        .heatingDiffC = settings.heatingDifferentialC,
        .coolingDiffC = settings.coolingDifferentialC,
    };
}

static const char *reasonName(FermentationRecipeReason reason) {
    switch (reason) {
        case RECIPE_REASON_SKIPPED: return "MANUAL";
        case RECIPE_REASON_GRAVITY: return "DENSIDADE";
        case RECIPE_REASON_TEMPERATURE: return "TEMPERATURA";
        case RECIPE_REASON_COMBINED: return "COMBINADO";
        case RECIPE_REASON_SENSOR_FAILSAFE: return "FAILSAFE SENSORES";
        default: return "TEMPO";
    }
}

static void recipeTask(void *context) {
    (void)context;
    RecipeCommand command;
    TickType_t lastWake = xTaskGetTickCount();
    for (;;) {
        SystemTimings timings;
        system_timings_get(&timings);
        const int64_t maxAge = (int64_t)timings.ispindelStaleS * 1000000;
        const int64_t saveIntervalUs = (int64_t)timings.recipeSaveS * 1000000;
        xSemaphoreTake(recipeLock, portMAX_DELAY);
        int64_t nowUs = esp_timer_get_time();
        bool advanced = false;
        FermentationRecipeResult result = {0};
        if (xQueueReceive(commands, &command, 0) == pdTRUE) {
            result.ticket = command.ticket;
            if (command.ticket && nowUs >= command.expiresAtUs) {
                result.error = ESP_ERR_TIMEOUT;
            } else if (command.ticket && command.expectedRevision != revision) {
                result.error = ESP_ERR_INVALID_STATE;
            } else if (command.kind == RECIPE_COMMAND_CANCEL) {
                ++revision;
                // Cancela mesmo se o armazenamento estiver falhando.
                progress.state = RECIPE_IDLE;
                progress.reason = RECIPE_REASON_CANCELLED;
                if (!disableControl()) result.error = ESP_FAIL;
                saveProgress(nowUs);
                ESP_LOGI(TAG, "Receita cancelada; controle termico desativado");
            } else if (command.kind == RECIPE_COMMAND_SKIP) {
                advanced = fermentation_recipe_skip(&recipe, &progress, command.expectedStep, nowUs);
                if (!advanced) result.error = ESP_ERR_INVALID_STATE;
            } else if (progress.state != RECIPE_RUNNING && targetsValid(&command.recipe)) {
                ++revision;
                if (!beginRecipe(&command.recipe, nowUs)) result.error = ESP_FAIL;
            } else {
                lastError = ESP_ERR_INVALID_STATE;
                result.error = ESP_ERR_INVALID_STATE;
                ESP_LOGW(TAG, "Receita em andamento: cancele antes de iniciar outra");
            }
        }

        const RecipeGravitySample sample = gravitySample();
        nowUs = esp_timer_get_time();
        const RecipeTemperatureSample tempSample = temperatureSample(nowUs, timings.controlPeriodMs);
        const bool gravityAlive = sample.valid && sample.receivedAtUs >= 0 &&
            sample.receivedAtUs <= nowUs && nowUs - sample.receivedAtUs <= maxAge;
        const bool gravityAvailable = gravityAlive && sample.unit == recipe.gravityUnit &&
            fermentation_recipe_gravity_valid(sample.unit, sample.gravity);
        const bool allSensorsFailed = !tempSample.valid && !gravityAlive;
        if (advanced || fermentation_recipe_tick(&recipe, &progress, sample, tempSample, maxAge, nowUs)) {
            ++revision;
            if (!applyTarget() && advanced) result.error = ESP_FAIL;
            saveProgress(nowUs);
            ESP_LOGI(TAG, "Etapa %u/%u '%s' | alvo=%.2f C | motivo=%s | %s",
                     progress.stepIndex + 1, recipe.stepCount, recipe.steps[progress.stepIndex].name,
                     (double)recipe.steps[progress.stepIndex].targetC,
                     reasonName(progress.reason),
                     progress.state == RECIPE_COMPLETED
                         ? (progress.reason == RECIPE_REASON_SENSOR_FAILSAFE
                             ? "ENCERRADA POR FAILSAFE DE SENSORES" : "CONCLUIDA; MANTENDO ALVO")
                         : "EM EXECUCAO");
        } else if (((progress.state == RECIPE_RUNNING) &&
            nowUs - lastSaveAttemptUs >= saveIntervalUs) ||
            (pendingSave && nowUs - lastSaveAttemptUs >= INT64_C(60000000))) {
            saveProgress(nowUs);
        }
        publishStatus(gravityAvailable, allSensorsFailed, nowUs);
        if (result.ticket) {
            result.storageOk = storageOk;
            xQueueOverwrite(remoteResults, &result);
        }
        xSemaphoreGive(recipeLock);
        const TickType_t periodTicks = pdMS_TO_TICKS(timings.recipePeriodMs);
        if (xTaskGetTickCount() - lastWake >= periodTicks) lastWake = xTaskGetTickCount();
        vTaskDelayUntil(&lastWake, periodTicks);
    }
}

static esp_err_t restoreProgress(void) {
    size_t blobSize = 0;
    esp_err_t result = nvs_get_blob(storage, "run", NULL, &blobSize);
    if (result != ESP_OK) return result;

    SavedRecipe *saved = calloc(1, sizeof(*saved));
    if (!saved) return ESP_ERR_NO_MEM;

    if (blobSize == sizeof(SavedRecipe)) {
        result = nvs_get_blob(storage, "run", saved, &blobSize);
        if (result == ESP_OK && (saved->magic != UINT32_C(0x52435031) || saved->version != 2)) {
            result = ESP_ERR_INVALID_STATE;
        }
    } else if (blobSize == sizeof(SavedRecipeV1)) {
        SavedRecipeV1 *legacy = calloc(1, sizeof(*legacy));
        if (!legacy) { free(saved); return ESP_ERR_NO_MEM; }
        result = nvs_get_blob(storage, "run", legacy, &blobSize);
        if (result == ESP_OK && legacy->magic == UINT32_C(0x52435031) && legacy->version == 1) {
            saved->magic = legacy->magic;
            saved->version = 2;
            memcpy(saved->recipe.name, legacy->recipe.name, sizeof(saved->recipe.name));
            saved->recipe.gravityUnit = legacy->recipe.gravityUnit;
            saved->recipe.confirmationSamples = legacy->recipe.confirmationSamples;
            saved->recipe.stepCount = legacy->recipe.stepCount;
            const unsigned count = legacy->recipe.stepCount <= RECIPE_MAX_STEPS ? legacy->recipe.stepCount : 0;
            for (unsigned i = 0; i < count; ++i) {
                memcpy(saved->recipe.steps[i].name, legacy->recipe.steps[i].name, sizeof(saved->recipe.steps[i].name));
                saved->recipe.steps[i].targetC = legacy->recipe.steps[i].targetC;
                saved->recipe.steps[i].maximumUs = legacy->recipe.steps[i].maximumUs;
                saved->recipe.steps[i].gravityLimit = legacy->recipe.steps[i].gravityLimit;
                saved->recipe.steps[i].hasGravityLimit = legacy->recipe.steps[i].hasGravityLimit;
                saved->recipe.steps[i].useTime = true;
                saved->recipe.steps[i].useTemperature = false;
                saved->recipe.steps[i].conditionMode = RECIPE_CONDITION_ANY;
            }
            saved->state = legacy->state;
            saved->reason = legacy->reason;
            saved->stepIndex = legacy->stepIndex;
            saved->elapsedUs = legacy->elapsedUs;
        } else {
            result = ESP_ERR_INVALID_STATE;
        }
        free(legacy);
    } else {
        result = ESP_ERR_INVALID_STATE;
    }

    if (result == ESP_OK) {
        bool valid = saved->reason <= RECIPE_REASON_SENSOR_FAILSAFE;
        if (saved->state != RECIPE_IDLE) {
            valid = valid && (saved->state == RECIPE_RUNNING || saved->state == RECIPE_COMPLETED) &&
                fermentation_recipe_valid(&saved->recipe) && targetsValid(&saved->recipe) &&
                saved->stepIndex < saved->recipe.stepCount && saved->elapsedUs >= 0 &&
                saved->elapsedUs <= saved->recipe.steps[saved->stepIndex].maximumUs;
        }
        if (valid) {
            recipe = saved->recipe;
            progress = (FermentationRecipeProgress){.state = (FermentationRecipeState)saved->state,
                .reason = (FermentationRecipeReason)saved->reason, .stepIndex = saved->stepIndex,
                .elapsedUs = saved->elapsedUs, .lastTickUs = esp_timer_get_time(),
                .enteredAtUs = esp_timer_get_time()};
            if (progress.state == RECIPE_IDLE) {
                // Cancelamento persistido nao rearma o controle ao reiniciar.
                if (!fermentation_recipe_valid(&recipe) || !targetsValid(&recipe))
                    memset(&recipe, 0, sizeof(recipe));
                disableControl();
            } else (void)applyTarget();
        } else result = ESP_ERR_INVALID_STATE;
    }
    free(saved);
    return result;
}

esp_err_t fermentation_recipe_start(void) {
    if (commands || statuses || profiles) return ESP_ERR_INVALID_STATE;
    commands = xQueueCreate(1, sizeof(RecipeCommand));
    statuses = commands ? xQueueCreate(1, sizeof(FermentationRecipeStatus)) : NULL;
    profiles = statuses ? xQueueCreate(1, sizeof(FermentationRecipe)) : NULL;
    recipeLock = profiles ? xSemaphoreCreateMutex() : NULL;
    if (!recipeLock) goto noMemory;
#if CONFIG_BEER_LOCAL_MQTT
    remoteResults = xQueueCreate(1, sizeof(FermentationRecipeResult));
    if (!remoteResults) ESP_LOGW(TAG, "Sem memoria para confirmar comandos MQTT");
#endif
    esp_err_t result = nvs_open("fermentation", NVS_READWRITE, &storage);
    storageOpen = result == ESP_OK;
    if (storageOpen) result = restoreProgress();
    storageOk = result == ESP_OK || (storageOpen && result == ESP_ERR_NVS_NOT_FOUND);
    if (storageOpen && result == ESP_ERR_NVS_NOT_FOUND) {
#if CONFIG_BEER_RECIPE_START_EMBEDDED
        extern const uint8_t exampleStart[] __asm__("_binary_exemplo_json_start");
        if (fermentation_recipe_parse((const char *)exampleStart, strlen((const char *)exampleStart), &recipe) &&
            targetsValid(&recipe)) beginRecipe(&recipe, esp_timer_get_time());
        else { result = ESP_ERR_INVALID_ARG; storageOk = false; }
#endif
    }
    if (!storageOk) {
        progress.state = RECIPE_FAULT;
        lastError = result;
        disableControl();
        ESP_LOGE(TAG, "Receita indisponivel: %s; controle desativado", esp_err_to_name(result));
    }
    lastSaveAttemptUs = esp_timer_get_time();
    if (fermentation_recipe_valid(&recipe)) xQueueOverwrite(profiles, &recipe);
    publishStatus(false, false, lastSaveAttemptUs);
    if (xTaskCreate(recipeTask, "fermentation_recipe", 8192, NULL, 2, NULL) == pdPASS) return ESP_OK;
    if (storageOpen) { nvs_close(storage); storageOpen = false; }
noMemory:
    if (commands) vQueueDelete(commands);
    if (statuses) vQueueDelete(statuses);
    if (profiles) vQueueDelete(profiles);
    if (recipeLock) vSemaphoreDelete(recipeLock);
    if (remoteResults) vQueueDelete(remoteResults);
    commands = statuses = profiles = NULL;
    remoteResults = NULL;
    recipeLock = NULL;
    disableControl();
    return ESP_ERR_NO_MEM;
}

static esp_err_t submitRecipe(const char *json, size_t length, uint32_t expectedRevision,
                              uint32_t ticket, int64_t expiresAtUs) {
    if (!commands) return ESP_ERR_INVALID_STATE;
    RecipeCommand *command = calloc(1, sizeof(*command));
    if (!command) return ESP_ERR_NO_MEM;
    if (!fermentation_recipe_parse(json, length, &command->recipe)) {
        free(command);
        return ESP_ERR_INVALID_ARG;
    }
    command->kind = RECIPE_COMMAND_START;
    command->expectedRevision = expectedRevision;
    command->ticket = ticket;
    command->expiresAtUs = expiresAtUs;
    xSemaphoreTake(recipeLock, portMAX_DELAY);
    const bool available = progress.state != RECIPE_RUNNING;
    const bool valid = targetsValid(&command->recipe);
    const bool queued = available && valid && xQueueSend(commands, command, 0) == pdTRUE;
    xSemaphoreGive(recipeLock);
    free(command);
    if (!valid) return ESP_ERR_INVALID_ARG;
    if (!available) return ESP_ERR_INVALID_STATE;
    return queued ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t fermentation_recipe_submit_json(const char *json, size_t length) {
    return submitRecipe(json, length, 0, 0, 0);
}

static esp_err_t sendStepCommand(CommandKind kind, uint8_t expectedStep, uint32_t expectedRevision,
                                 uint32_t ticket, int64_t expiresAtUs) {
    if (!commands) return ESP_ERR_INVALID_STATE;
    RecipeCommand *command = calloc(1, sizeof(*command));
    if (!command) return ESP_ERR_NO_MEM;
    command->kind = kind;
    command->expectedStep = expectedStep;
    command->expectedRevision = expectedRevision;
    command->ticket = ticket;
    command->expiresAtUs = expiresAtUs;
    const bool queued = xQueueSend(commands, command, 0) == pdTRUE;
    free(command);
    return queued ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t fermentation_recipe_cancel(void) {
    return sendStepCommand(RECIPE_COMMAND_CANCEL, 0, 0, 0, 0);
}

esp_err_t fermentation_recipe_skip_step(uint8_t expectedStep) {
    FermentationRecipeStatus status;
    if (!fermentation_recipe_latest(&status) || status.state != RECIPE_RUNNING ||
        status.stepIndex != expectedStep) return ESP_ERR_INVALID_STATE;
    return sendStepCommand(RECIPE_COMMAND_SKIP, expectedStep, 0, 0, 0);
}

esp_err_t fermentation_recipe_submit_remote(const char *json, size_t length,
    uint32_t expectedRevision, uint32_t ticket, int64_t expiresAtUs) {
    if (!remoteResults || !ticket) return ESP_ERR_INVALID_STATE;
    return json ? submitRecipe(json, length, expectedRevision, ticket, expiresAtUs)
        : sendStepCommand(RECIPE_COMMAND_CANCEL, 0, expectedRevision, ticket, expiresAtUs);
}

esp_err_t fermentation_recipe_skip_remote(uint8_t expectedStep, uint32_t expectedRevision,
    uint32_t ticket, int64_t expiresAtUs) {
    if (!remoteResults || !ticket) return ESP_ERR_INVALID_STATE;
    return sendStepCommand(RECIPE_COMMAND_SKIP, expectedStep, expectedRevision, ticket, expiresAtUs);
}

bool fermentation_recipe_remote_result(FermentationRecipeResult *result) {
    return remoteResults && result && xQueueReceive(remoteResults, result, 0) == pdTRUE;
}

esp_err_t fermentation_recipe_set_hysteresis(uint16_t heating, uint16_t cooling) {
    if (!recipeLock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(recipeLock, portMAX_DELAY);
    TemperatureControlSettings candidate;
    temperature_control_get_settings(&candidate);
    candidate.heatingDifferentialC = heating / 100.0f;
    candidate.coolingDifferentialC = cooling / 100.0f;
    esp_err_t result;
    // Uma receita pode estar na fila, aguardando o primeiro ciclo.
    if (uxQueueMessagesWaiting(commands)) result = ESP_ERR_TIMEOUT;
    else if (!targetsFit(&recipe, &candidate)) result = ESP_ERR_INVALID_ARG;
    else result = temperature_control_set_hysteresis(heating, cooling);
    xSemaphoreGive(recipeLock);
    return result;
}

bool fermentation_recipe_latest(FermentationRecipeStatus *status) {
    return status && statuses && xQueuePeek(statuses, status, 0) == pdTRUE;
}

bool fermentation_recipe_current(FermentationRecipe *current) {
    return current && profiles && xQueuePeek(profiles, current, 0) == pdTRUE;
}
