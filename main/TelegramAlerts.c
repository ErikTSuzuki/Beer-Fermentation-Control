#include "TelegramAlerts.h"
#include "sdkconfig.h"

#if CONFIG_BEER_TELEGRAM_ALERTS

#include "IspindelReceiver.h"
#include "SystemTimings.h"
#include "TemperatureControl.h"
#include "WifiStation.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "TELEGRAM";
static const int64_t RETRY_US = INT64_C(30000000);
static const int64_t SENSOR_BOOT_GRACE_US = INT64_C(15000000);
static const time_t CLOCK_MINIMUM = 1704067200; // 2024-01-01 UTC

enum { MESSAGE_CAPACITY = 256, RESPONSE_CAPACITY = 4096 };
enum { CONTROL_FAULT, TEMPERATURE_DEVIATION, ISPINDEL_TIMEOUT };

typedef struct {
    bool active;
    bool notified;
    char pending[MESSAGE_CAPACITY];
    const char *recovery;
} Alert;

typedef struct {
    int side;
    int64_t sinceUs;
    float targetC;
    float limitC;
} Deviation;

typedef struct {
    char *body;
    size_t length;
} TelegramResponse;

static esp_err_t collectResponse(esp_http_client_event_t *event) {
    TelegramResponse *response = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0) {
        const size_t available = RESPONSE_CAPACITY - 1 - response->length;
        const size_t received = (size_t)event->data_len;
        const size_t copied = received < available ? received : available;
        memcpy(response->body + response->length, event->data, copied);
        response->length += copied;
    }
    return ESP_OK;
}

static bool sendMessage(const char *message) {
    cJSON *body = cJSON_CreateObject();
    char *payload = NULL;
    if (body && cJSON_AddStringToObject(body, "chat_id", CONFIG_BEER_TELEGRAM_CHAT_ID) &&
        cJSON_AddStringToObject(body, "text", message)) {
        payload = cJSON_PrintUnformatted(body);
    }
    cJSON_Delete(body);
    TelegramResponse response = {.body = malloc(RESPONSE_CAPACITY)};
    if (!payload || !response.body) {
        ESP_LOGW(TAG, "Memoria insuficiente para o envio");
        cJSON_free(payload);
        free(response.body);
        return false;
    }

    const esp_http_client_config_t config = {
        .host = "api.telegram.org",
        .path = "/bot" CONFIG_BEER_TELEGRAM_BOT_TOKEN "/sendMessage",
        .method = HTTP_METHOD_POST,
        .transport_type = HTTP_TRANSPORT_OVER_SSL,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 5000,
        .disable_auto_redirect = true,
        .event_handler = collectResponse,
        .user_data = &response,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    esp_err_t result = ESP_FAIL;
    int httpStatus = 0;
    if (client) {
        result = esp_http_client_set_header(client, "Content-Type", "application/json");
        if (result == ESP_OK) result = esp_http_client_set_post_field(client, payload, strlen(payload));
        if (result == ESP_OK) result = esp_http_client_perform(client);
        if (result == ESP_OK) httpStatus = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
    }
    cJSON_free(payload);

    cJSON *reply = NULL;
    if (httpStatus == 200) {
        response.body[response.length] = '\0';
        reply = cJSON_ParseWithLengthOpts(response.body, response.length + 1, NULL, true);
    }
    const bool accepted = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(reply, "ok"));
    cJSON_Delete(reply);
    free(response.body);
    if (accepted) ESP_LOGI(TAG, "Mensagem entregue");
    else ESP_LOGW(TAG, "Falha no envio (%s, HTTP %d). Nova tentativa em 30 s",
                  esp_err_to_name(result), httpStatus);
    return accepted;
}

static void setAlert(Alert *alert, const char *message) {
    // Mantem a primeira ocorrencia pendente mesmo se ela se resolver sem Internet.
    if (message && !alert->active && !alert->notified && !alert->pending[0])
        snprintf(alert->pending, sizeof(alert->pending), "%s", message);
    alert->active = message != NULL;
}

static const char *controlFault(const TemperatureControlStatus *control, bool current, int64_t nowUs) {
    if (!current) return "Alerta Beer Monitor: o controle parou de atualizar o estado.";
    switch (control->state) {
        case CONTROL_SENSOR_FAULT:
            return nowUs >= SENSOR_BOOT_GRACE_US
                ? "Alerta Beer Monitor: leitura de temperatura indisponível (DS18B20 e iSpindel). Controle térmico interrompido."
                : NULL;
        case CONTROL_OUTPUT_FAULT:
            return "Alerta Beer Monitor: o firmware detectou uma falha ao acionar os relés.";
        case CONTROL_CONFIG_FAULT:
            return "Alerta Beer Monitor: configuração do controle térmico inválida. Confira o alvo e a histerese.";
        default:
            return NULL;
    }
}

static void checkDeviation(Alert *alert, Deviation *deviation, const TemperatureControlStatus *control,
                           bool usable, uint32_t deviationSeconds, int64_t nowUs) {
    if (!usable) {
        // Preserva um alerta ja aberto ate que uma medicao valida confirme o retorno.
        deviation->side = 0;
        return;
    }
    if (!control->enabled) {
        deviation->side = 0;
        if (alert->active)
            alert->recovery = "Beer Monitor: alerta de temperatura encerrado. O controle está desativado.";
        setAlert(alert, NULL);
        return;
    }

    TemperatureControlSettings settings;
    temperature_control_get_settings(&settings);
    const float upperC = control->targetC + settings.coolingDifferentialC;
    const float lowerC = control->targetC - settings.heatingDifferentialC;
    if (control->measuredC >= lowerC && control->measuredC <= upperC) {
        deviation->side = 0;
        if (alert->active)
            alert->recovery = "Beer Monitor: a temperatura voltou à faixa de controle.";
        setAlert(alert, NULL);
        return;
    }
    if (alert->active) return;
    if (control->state == CONTROL_WAIT_COMPRESSOR || control->state == CONTROL_WAIT_CHANGEOVER ||
        control->waitSeconds > 0) {
        deviation->side = 0;
        return;
    }

    const int side = control->measuredC > upperC ? 1 : -1;
    const float limitC = side > 0 ? upperC : lowerC;
    if (deviation->side != side || deviation->targetC != control->targetC || deviation->limitC != limitC) {
        *deviation = (Deviation){.side = side, .sinceUs = nowUs, .targetC = control->targetC, .limitC = limitC};
    }
    if (nowUs - deviation->sinceUs >= (int64_t)deviationSeconds * 1000000) {
        char message[MESSAGE_CAPACITY];
        snprintf(message, sizeof(message),
                 "Alerta Beer Monitor: temperatura %s da faixa por pelo menos %lu s. "
                 "Atual: %.2f °C. Alvo: %.2f °C. Faixa: %.2f a %.2f °C.",
                 side > 0 ? "acima" : "abaixo", (unsigned long)deviationSeconds,
                 control->measuredC, control->targetC, lowerC, upperC);
        setAlert(alert, message);
    }
}

static void checkIspindel(Alert *alert, const IspindelReading *reading, uint32_t staleSeconds, int64_t nowUs) {
    // Uma rejeicao preserva o instante da ultima leitura aceita. Sem leituras,
    // o prazo conta desde a inicializacao do ESP32 (receivedAtUs igual a zero).
    if (nowUs - reading->receivedAtUs < (int64_t)staleSeconds * 1000000) {
        setAlert(alert, NULL);
    } else if (!alert->active) {
        char message[MESSAGE_CAPACITY];
        snprintf(message, sizeof(message), "Alerta Beer Monitor: iSpindel sem leitura válida há pelo menos %lu s.",
                 (unsigned long)staleSeconds);
        setAlert(alert, message);
    }
}

static bool sendPendingAlert(Alert *alerts, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        Alert *alert = &alerts[i];
        const bool opening = alert->pending[0] != '\0';
        const bool closing = alert->notified && !alert->active;
        if (!opening && !closing) continue;
        if (!sendMessage(opening ? alert->pending : alert->recovery)) return false;
        alert->pending[0] = '\0';
        alert->notified = opening;
        break;
    }
    return true;
}

static void telegramTask(void *context) {
    (void)context;
    Alert alerts[] = {
        [CONTROL_FAULT] = {.recovery = "Beer Monitor: o firmware deixou de indicar falha no controle térmico."},
        [TEMPERATURE_DEVIATION] = {0},
        [ISPINDEL_TIMEOUT] = {.recovery = "Beer Monitor: o iSpindel voltou a enviar leituras válidas."},
    };
    Deviation deviation = {0};
    int64_t retryAtUs = 0;
    bool startupPending = true;
    bool waitingForClock = false;

    for (;;) {
        TemperatureControlStatus control = {0};
        const bool haveControl = temperature_control_latest(&control);
        IspindelReading reading = {0};
        (void)ispindel_receiver_latest(&reading);
        SystemTimings timings;
        system_timings_get(&timings);
        int64_t controlMaxAge = (int64_t)timings.controlPeriodMs * 4000;
        if (controlMaxAge < INT64_C(2000000)) controlMaxAge = INT64_C(2000000);
        const int64_t nowUs = esp_timer_get_time();
        const bool current = haveControl && nowUs >= control.updatedAtUs &&
            nowUs - control.updatedAtUs <= controlMaxAge;
        const char *fault = controlFault(&control, current, nowUs);
        setAlert(&alerts[CONTROL_FAULT], fault);
        const bool usable = current && !fault && (!control.enabled ||
            (control.sensorValid && isfinite(control.measuredC) && isfinite(control.targetC)));
        checkDeviation(&alerts[TEMPERATURE_DEVIATION], &deviation, &control, usable, timings.telegramDeviationS, nowUs);
        checkIspindel(&alerts[ISPINDEL_TIMEOUT], &reading, timings.ispindelStaleS, nowUs);

        if (nowUs >= retryAtUs && wifi_station_is_connected()) {
            if (time(NULL) < CLOCK_MINIMUM) {
                if (!waitingForClock) ESP_LOGI(TAG, "Aguardando SNTP para validar o certificado HTTPS");
                waitingForClock = true;
            } else if (startupPending) {
                startupPending = !sendMessage("Beer Monitor: monitoramento por Telegram iniciado.");
                if (startupPending) retryAtUs = esp_timer_get_time() + RETRY_US;
            } else if (!sendPendingAlert(alerts, sizeof(alerts) / sizeof(alerts[0]))) {
                retryAtUs = esp_timer_get_time() + RETRY_US;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

#endif

void telegram_alerts_start(void) {
#if CONFIG_BEER_TELEGRAM_ALERTS
    const char *token = CONFIG_BEER_TELEGRAM_BOT_TOKEN;
    const char *chatId = CONFIG_BEER_TELEGRAM_CHAT_ID;
    const char *digits = *chatId == '-' ? chatId + 1 : chatId;
    const size_t prefix = strspn(token, "0123456789");
    const char *secret = token[prefix] == ':' ? token + prefix + 1 : "";
    const char *allowed = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";
    if (!prefix || !*secret || secret[strspn(secret, allowed)] ||
        !*digits || digits[strspn(digits, "0123456789")]) {
        ESP_LOGW(TAG, "Configure o token e o ID numerico do chat no menuconfig");
        return;
    }
    if (xTaskCreate(telegramTask, "telegram_alerts", 8192, NULL, 1, NULL) != pdPASS)
        ESP_LOGW(TAG, "Falha ao iniciar a tarefa de alertas");
#endif
}
