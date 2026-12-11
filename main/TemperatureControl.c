#include "TemperatureControl.h"
#include "IspindelReceiver.h"
#include "LocalTemperature.h"
#include "RelayConfig.h"
#include "SystemTimings.h"
#include "sdkconfig.h"

#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "CONTROL";
static const int OFF = RELAY_ACTIVE_LOW ? 1 : 0;
static const int ON = RELAY_ACTIVE_LOW ? 0 : 1;
static QueueHandle_t commands;
static QueueHandle_t statuses;
static bool started;
#if CONFIG_BEER_CONTROL_ENABLED
static const bool ENABLED_AT_BOOT = true;
#else
static const bool ENABLED_AT_BOOT = false;
#endif

static atomic_uint differentials =
    ((unsigned)CONFIG_BEER_CONTROL_HEATING_DIFF_CENTIC << 16) |
    CONFIG_BEER_CONTROL_COOLING_DIFF_CENTIC;

static TemperatureControlSettings settingsFor(unsigned packed) {
    SystemTimings timings;
    system_timings_get(&timings);
    TemperatureControlSettings settings = {
        .minimumC = CONFIG_BEER_CONTROL_MIN_CENTIC / 100.0f,
        .maximumC = CONFIG_BEER_CONTROL_MAX_CENTIC / 100.0f,
        .heatingDifferentialC = (packed >> 16) / 100.0f,
        .coolingDifferentialC = (packed & UINT16_MAX) / 100.0f,
        .compressorOffUs = (int64_t)timings.compressorOffS * 1000000,
        .compressorOnUs = (int64_t)timings.compressorOnS * 1000000,
        .changeoverUs = (int64_t)timings.changeoverS * 1000000,
    };
    return settings;
}

static bool hysteresisValid(unsigned packed) {
    const unsigned heating = packed >> 16, cooling = packed & UINT16_MAX;
    const TemperatureControlSettings candidate = settingsFor(packed);
    return heating >= 10 && heating <= 500 && cooling >= 10 && cooling <= 500 &&
        temperature_control_settings_valid(&candidate, CONFIG_BEER_CONTROL_TARGET_CENTIC / 100.0f);
}

void temperature_control_load_hysteresis(void) {
    nvs_handle_t storage;
    esp_err_t result = nvs_open("temp_control", NVS_READONLY, &storage);
    if (result == ESP_OK) {
        uint32_t packed;
        result = nvs_get_u32(storage, "hysteresis", &packed);
        nvs_close(storage);
        if (result == ESP_OK) {
            if (hysteresisValid(packed)) atomic_store(&differentials, packed);
            else result = ESP_ERR_INVALID_ARG;
        }
    }
    if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND)
        ESP_LOGW(TAG, "Falha ao carregar histerese salva: %s", esp_err_to_name(result));
}

esp_err_t temperature_control_set_hysteresis(uint16_t heating, uint16_t cooling) {
    const unsigned packed = ((unsigned)heating << 16) | cooling;
    if (!hysteresisValid(packed)) return ESP_ERR_INVALID_ARG;
    const TemperatureControlSettings candidate = settingsFor(packed);
    TemperatureControlStatus status;
    if (!temperature_control_latest(&status)) return ESP_ERR_INVALID_STATE;
    if (!temperature_control_settings_valid(&candidate, status.targetC)) return ESP_ERR_INVALID_ARG;
    if (packed == atomic_load(&differentials)) return ESP_OK;

    nvs_handle_t storage;
    esp_err_t result = nvs_open("temp_control", NVS_READWRITE, &storage);
    if (result != ESP_OK) return result;
    result = nvs_set_u32(storage, "hysteresis", packed);
    if (result == ESP_OK) result = nvs_commit(storage);
    nvs_close(storage);
    if (result == ESP_OK) atomic_store(&differentials, packed);
    return result;
}

static esp_err_t allOff(void) {
    // Tenta ambos, mesmo se o primeiro GPIO retornar erro.
    const esp_err_t heater = gpio_set_level(RELAY_HEATER, OFF);
    const esp_err_t cooler = gpio_set_level(RELAY_COOLER, OFF);
    return heater != ESP_OK ? heater : cooler;
}

static esp_err_t applyOutput(TemperatureControlOutput output) {
    // Unico dono dos GPIOs durante a operacao. Desliga o oposto antes de ligar.
    esp_err_t result;
    if (output == CONTROL_OUTPUT_HEATER) {
        result = gpio_set_level(RELAY_COOLER, OFF);
        if (result == ESP_OK) result = gpio_set_level(RELAY_HEATER, ON);
    } else if (output == CONTROL_OUTPUT_COOLER) {
        result = gpio_set_level(RELAY_HEATER, OFF);
        if (result == ESP_OK) result = gpio_set_level(RELAY_COOLER, ON);
    } else {
        result = allOff();
    }
    if (result != ESP_OK) (void)allOff();
    return result;
}

const char *temperature_control_state_name(TemperatureControlState state) {
    switch (state) {
        case CONTROL_DISABLED: return "DESATIVADO";
        case CONTROL_IDLE: return "EM ESPERA";
        case CONTROL_HEATING: return "AQUECENDO";
        case CONTROL_COOLING: return "RESFRIANDO";
        case CONTROL_WAIT_COMPRESSOR: return "BLOQ COMPRESSOR";
        case CONTROL_WAIT_CHANGEOVER: return "BLOQ TROCA";
        case CONTROL_SENSOR_FAULT: return "FALHA SENSOR";
        case CONTROL_OUTPUT_FAULT: return "FALHA RELE";
        case CONTROL_CONFIG_FAULT: return "FALHA CONFIG";
        default: return "DESCONHECIDO";
    }
}

const char *temperature_control_source_name(TemperatureSource source) {
    switch (source) {
        case TEMP_SOURCE_DS18B20: return "ds18b20";
        case TEMP_SOURCE_ISPINDEL: return "ispindel";
        default: return "none";
    }
}

static void controlTask(void *context) {
    (void)context;
    TemperatureControlCommand command = {
        .targetC = CONFIG_BEER_CONTROL_TARGET_CENTIC / 100.0f,
        .enabled = ENABLED_AT_BOOT,
    };
    TemperatureControlLogic logic;
    temperature_control_logic_initialize(&logic, esp_timer_get_time());
    TemperatureControlOutput appliedOutput = CONTROL_OUTPUT_OFF;
    TemperatureControlState previousState = CONTROL_CONFIG_FAULT;
    TemperatureSource previousSource = TEMP_SOURCE_NONE;
    bool outputFault = false;
    float previousTarget = NAN;
    TickType_t lastWake = xTaskGetTickCount();

    for (;;) {
        // Nao espera rede, RTC nem conversao do sensor.
        (void)xQueueReceive(commands, &command, 0);
        SystemTimings timings;
        system_timings_get(&timings);
        const TemperatureControlSettings settings = settingsFor(atomic_load(&differentials));
        LocalTemperature sample = {0};
        const bool haveSample = local_temperature_latest(&sample);
        const int64_t nowUs = esp_timer_get_time();
        const int64_t dsMaxAgeUs = (int64_t)timings.dsFailsafeMs * 1000;
        const bool dsValid = haveSample && sample.valid && isfinite(sample.temperatureC) &&
            sample.temperatureC >= settings.minimumC && sample.temperatureC <= settings.maximumC &&
            sample.sampledAtUs >= 0 && nowUs >= sample.sampledAtUs &&
            nowUs - sample.sampledAtUs <= dsMaxAgeUs;

        TemperatureSource source = TEMP_SOURCE_NONE;
        float measuredC = NAN;
        bool valid = false;
        if (dsValid) {
            source = TEMP_SOURCE_DS18B20;
            measuredC = sample.temperatureC;
            valid = true;
        } else {
            IspindelReading ispindel = {0};
            if (ispindel_receiver_latest(&ispindel) &&
                ispindel_reading_is_current(&ispindel, nowUs) &&
                isfinite(ispindel.packet.temperatureC) &&
                ispindel.packet.temperatureC >= settings.minimumC &&
                ispindel.packet.temperatureC <= settings.maximumC) {
                source = TEMP_SOURCE_ISPINDEL;
                measuredC = ispindel.packet.temperatureC;
                valid = true;
            }
        }

        TemperatureControlDecision decision = temperature_control_logic_step(
            &logic, &settings, command, measuredC, valid, nowUs);

        if (outputFault) {
            // Falha de escrita fica travada ate reiniciar; nao tenta novas partidas.
            (void)allOff();
            decision = (TemperatureControlDecision){.state = CONTROL_OUTPUT_FAULT};
        } else if (decision.output != appliedOutput) {
            const esp_err_t result = applyOutput(decision.output);
            if (result != ESP_OK) {
                outputFault = true;
                decision = (TemperatureControlDecision){.state = CONTROL_OUTPUT_FAULT};
                ESP_LOGE(TAG, "Falha ao escrever reles: %s; controle bloqueado ate reiniciar",
                         esp_err_to_name(result));
            } else if (decision.output == CONTROL_OUTPUT_OFF) {
                // Conta a protecao a partir da escrita fisica, nao antes dela.
                const int64_t offAtUs = esp_timer_get_time();
                logic.stoppedAtUs = offAtUs;
                if (appliedOutput == CONTROL_OUTPUT_COOLER) logic.coolerOffAtUs = offAtUs;
            } else if (decision.output == CONTROL_OUTPUT_COOLER) {
                // O minimo ligado tambem comeca depois da escrita fisica.
                logic.coolerOnAtUs = esp_timer_get_time();
            }
        }
        appliedOutput = decision.output;

        const TemperatureControlStatus status = {
            .state = decision.state,
            .sensorSource = source,
            .targetC = command.targetC,
            .measuredC = valid ? measuredC : NAN,
            .sensorValid = valid,
            .enabled = command.enabled,
            .heaterOn = decision.output == CONTROL_OUTPUT_HEATER,
            .coolerOn = decision.output == CONTROL_OUTPUT_COOLER,
            .waitSeconds = (uint32_t)((decision.waitUs + 999999) / 1000000),
            .updatedAtUs = nowUs,
        };
        xQueueOverwrite(statuses, &status);
        if (status.state != previousState || status.targetC != previousTarget ||
            status.sensorSource != previousSource) {
            ESP_LOGI(TAG, "%s | alvo=%.2f C | sensor=%s | aquecedor=%d refrigerador=%d | espera=%" PRIu32 " s",
                     temperature_control_state_name(status.state), (double)status.targetC,
                     status.sensorSource == TEMP_SOURCE_DS18B20 ? "DS18B20" :
                     status.sensorSource == TEMP_SOURCE_ISPINDEL ? "ISPINDEL (FALLBACK)" : "INDISPONIVEL",
                     status.heaterOn, status.coolerOn, status.waitSeconds);
            previousState = status.state;
            previousTarget = status.targetC;
            previousSource = status.sensorSource;
        }
        const TickType_t periodTicks = pdMS_TO_TICKS(timings.controlPeriodMs);
        if (xTaskGetTickCount() - lastWake >= periodTicks) lastWake = xTaskGetTickCount();
        vTaskDelayUntil(&lastWake, periodTicks);
    }
}

esp_err_t temperature_control_initialize(void) {
    if (commands || statuses) return ESP_ERR_INVALID_STATE;
    esp_err_t result = allOff();
    if (result != ESP_OK) return result;
    const gpio_config_t config = {
        .pin_bit_mask = (1ULL << RELAY_HEATER) | (1ULL << RELAY_COOLER),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = RELAY_ACTIVE_LOW ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = RELAY_ACTIVE_LOW ? GPIO_PULLDOWN_DISABLE : GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    result = gpio_config(&config);
    if (result != ESP_OK) return result;
    result = allOff();
    if (result != ESP_OK) return result;
    const float target = CONFIG_BEER_CONTROL_TARGET_CENTIC / 100.0f;
    if (!temperature_control_target_valid(target)) return ESP_ERR_INVALID_ARG;

    commands = xQueueCreate(1, sizeof(TemperatureControlCommand));
    statuses = xQueueCreate(1, sizeof(TemperatureControlStatus));
    if (!commands || !statuses) {
        if (commands) vQueueDelete(commands);
        if (statuses) vQueueDelete(statuses);
        commands = NULL;
        statuses = NULL;
        return ESP_ERR_NO_MEM;
    }
    const TemperatureControlStatus initial = {
        .state = ENABLED_AT_BOOT ? CONTROL_SENSOR_FAULT : CONTROL_DISABLED,
        .enabled = ENABLED_AT_BOOT,
        .targetC = target,
        .measuredC = NAN,
        .updatedAtUs = esp_timer_get_time(),
    };
    xQueueOverwrite(statuses, &initial);
    ESP_LOGI(TAG, "Aquecedor=GPIO%d refrigerador=GPIO%d ativo em %s; ambos desligados",
             (int)RELAY_HEATER, (int)RELAY_COOLER, RELAY_ACTIVE_LOW ? "LOW" : "HIGH");
    return ESP_OK;
}

esp_err_t temperature_control_start(void) {
    if (!commands || !statuses || started) return ESP_ERR_INVALID_STATE;
    if (xTaskCreate(controlTask, "temperature_control", 4096, NULL, 4, NULL) != pdPASS)
        return ESP_ERR_NO_MEM;
    started = true;
    return ESP_OK;
}

bool temperature_control_set_target(float targetC, bool enabled) {
    if (!commands || !temperature_control_target_valid(targetC)) return false;
    const TemperatureControlCommand command = {.targetC = targetC, .enabled = enabled};
    return xQueueOverwrite(commands, &command) == pdTRUE;
}

bool temperature_control_target_valid(float targetC) {
    const TemperatureControlSettings settings = settingsFor(atomic_load(&differentials));
    return temperature_control_settings_valid(&settings, targetC);
}

void temperature_control_get_settings(TemperatureControlSettings *current) {
    if (current) *current = settingsFor(atomic_load(&differentials));
}

bool temperature_control_latest(TemperatureControlStatus *status) {
    return status && statuses && xQueuePeek(statuses, status, 0) == pdTRUE;
}
