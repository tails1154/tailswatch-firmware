#include "svc_notify.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "bsp_s3w_pins.h"
#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "s3w_ui.h"
#include "svc_power.h"
#include "svc_settings.h"
#include "svc_wifi.h"
#include "ui_overlay.h"

static const char *TAG = "svc_notify";

#define NOTIFY_POLL_MS 1000
#define NOTIFY_MAX_TEXT 1024

typedef struct {
    char text[NOTIFY_MAX_TEXT];
} notify_ui_msg_t;

static TaskHandle_t s_task;
static TaskHandle_t s_vibrate_task;
static volatile bool s_vibrating;

static void vibrate_task(void *arg)
{
    (void)arg;
    while (s_vibrating) {
        gpio_set_level(BSP_PIN_MOTOR, 1);
        vTaskDelay(pdMS_TO_TICKS(500));
        gpio_set_level(BSP_PIN_MOTOR, 0);
        if (s_vibrating) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }
    gpio_set_level(BSP_PIN_MOTOR, 0);
    s_vibrate_task = NULL;
    vTaskDelete(NULL);
}

static void vibration_start(void)
{
    s_vibrating = true;
    if (!s_vibrate_task) {
        if (xTaskCreate(vibrate_task, "notify_vibe", 2048, NULL, 5, &s_vibrate_task) != pdPASS) {
            s_vibrating = false;
            ESP_LOGW(TAG, "could not start notification vibration task");
        }
    }
}

static void vibration_stop(void)
{
    s_vibrating = false;
    gpio_set_level(BSP_PIN_MOTOR, 0);
}

static void notification_result(int button, void *ctx)
{
    (void)button;
    (void)ctx;
    vibration_stop();
}

static void show_notification(void *ctx)
{
    notify_ui_msg_t *msg = ctx;
    if (!msg || !msg->text[0]) {
        return;
    }

    svc_power_wake(SVC_POWER_WAKE_CONSOLE);
    ui_alert_t alert = {
        .icon = "!",
        .title = "tails1154",
        .body = msg->text,
        .accent = 0,
        .primary = "Dismiss",
        .on_result = notification_result,
        .prio = UI_ALERT_PRIO_NORMAL,
        .back_dismisses = true,
    };
    ui_alert_show(&alert);
    vibration_start();
    free(msg);
}

static bool read_response(esp_http_client_handle_t client, char *out, size_t out_len)
{
    int total = 0;
    while ((size_t)total + 1 < out_len) {
        const int got = esp_http_client_read(client, out + total, (int)(out_len - total - 1));
        if (got < 0) {
            return false;
        }
        if (got == 0) {
            break;
        }
        total += got;
    }
    out[total] = '\0';
    return total > 0;
}

static void poll_once(void)
{
    svc_wifi_status_t wifi;
    svc_wifi_get(&wifi);
    if (wifi.state != SVC_WIFI_CONNECTED) {
        return;
    }

    const int server = svc_settings_get_int(S3W_SETTING_OTA_SERVER);
    const bool local = server == 1 || (server == 0 && strcmp(wifi.ssid, "Heironimus") == 0);
    const char *base = local ? "http://10.0.0.18:9782" : "https://tails1154.com:9782";
    char url[160];
    snprintf(url, sizeof url, "%s/cgi-bin/getnotify.py", base);

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 8000,
        .crt_bundle_attach = local ? NULL : esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGW(TAG, "HTTP client allocation failed");
        return;
    }
    esp_err_t err = esp_http_client_open(client, 0);
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        char response[NOTIFY_MAX_TEXT + 256];
        if (status == 200 && read_response(client, response, sizeof response)) {
            cJSON *root = cJSON_Parse(response);
            cJSON *message = root ? cJSON_GetObjectItemCaseSensitive(root, "message") : NULL;
            if (cJSON_IsString(message) && message->valuestring && message->valuestring[0]) {
                notify_ui_msg_t *msg = calloc(1, sizeof *msg);
                if (msg) {
                    strlcpy(msg->text, message->valuestring, sizeof msg->text);
                    ESP_LOGI(TAG, "received notification: %s", msg->text);
                    if (s3w_ui_post(show_notification, msg) != ESP_OK) {
                        ESP_LOGW(TAG, "UI mailbox full; notification dropped");
                        free(msg);
                    }
                }
            }
            cJSON_Delete(root);
        } else if (status != 200) {
            ESP_LOGW(TAG, "notification server returned HTTP %d", status);
        }
        esp_http_client_close(client);
    } else {
        ESP_LOGW(TAG, "notification poll failed: %s", esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
}

static void notify_task(void *arg)
{
    (void)arg;
    for (;;) {
        poll_once();
        vTaskDelay(pdMS_TO_TICKS(NOTIFY_POLL_MS));
    }
}

esp_err_t svc_notify_start(void)
{
    if (s_task) {
        return ESP_OK;
    }
    const gpio_config_t motor = {
        .pin_bit_mask = 1ULL << BSP_PIN_MOTOR,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&motor));
    gpio_set_level(BSP_PIN_MOTOR, 0);
    BaseType_t ok = xTaskCreate(notify_task, "svc_notify", 6144, NULL, 5, &s_task);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
