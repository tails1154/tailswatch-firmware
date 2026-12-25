// Wi-Fi provisioning over the link (docs/06 §4 "Wi-Fi"): WifiConfig requests from the phone
// (link task) and a WifiStatus event on every change while the link is up (bus task).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "s3w_event.h"
#include "svc_link.h"
#include "svc_power.h"
#include "svc_settings.h"
#include "svc_wifi.h"
#include "wifi_priv.h"

static const char *TAG = "wifi_link";

#define PSRAM (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define OTA_URL "https://tails1154.com:9782/cgi-bin/watch/ota.py?action=app"
#define OTA_HEIRONIMUS_URL "http://10.0.0.18:9782/cgi-bin/watch/ota.py?action=app"

static TaskHandle_t s_ota_task;
static volatile wifi_ota_state_t s_ota_state = WIFI_OTA_IDLE;
static volatile int s_ota_percent;
static char s_ota_error[48];

void wifi_link_ota_get(wifi_ota_state_t *state, int *percent, char *error, size_t error_len)
{
    if (state) *state = s_ota_state;
    if (percent) *percent = s_ota_percent;
    if (error && error_len) snprintf(error, error_len, "%s", s_ota_error);
}

static esp_err_t ota_local_http(const char *url)
{
    esp_http_client_config_t http_cfg = {.url = url, .timeout_ms = 30000, .keep_alive_enable = true};
    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (!client) return ESP_ERR_NO_MEM;
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) { esp_http_client_cleanup(client); return err; }
    const int content_length = esp_http_client_fetch_headers(client);
    if (esp_http_client_get_status_code(client) != 200) {
        esp_http_client_close(client); esp_http_client_cleanup(client); return ESP_ERR_INVALID_RESPONSE;
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    esp_ota_handle_t ota = 0;
    // Apache sends the local CGI response chunked, so content_length can be -1.
    // OTA_SIZE_UNKNOWN lets the OTA writer consume a valid chunked response.
    const size_t ota_size = content_length > 0 ? (size_t)content_length : OTA_SIZE_UNKNOWN;
    err = part ? esp_ota_begin(part, ota_size, &ota) : ESP_ERR_NOT_FOUND;
    uint8_t *buffer = malloc(8192);
    int total = 0;
    while (err == ESP_OK && buffer) {
        const int n = esp_http_client_read(client, (char *)buffer, 8192);
        if (n < 0) { err = ESP_FAIL; break; }
        if (n == 0) break;
        err = esp_ota_write(ota, buffer, n);
        total += n;
        s_ota_state = WIFI_OTA_DOWNLOADING;
        s_ota_percent = content_length > 0 ? (total * 100) / content_length : 0;
    }
    free(buffer);
    if (err == ESP_OK) err = esp_ota_end(ota);
    if (err == ESP_OK) err = esp_ota_set_boot_partition(part);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return err;
}

static void ota_task(void *arg)
{
    (void)arg;
    s_ota_state = WIFI_OTA_STARTING;
    s_ota_percent = 0;
    s_ota_error[0] = '\0';
    // OTA can take long enough to outlive the normal screen timeout. Keep the
    // update screen visible until the image is verified or the update fails.
    svc_power_hold_screen(true);
    svc_wifi_status_t st;
    svc_wifi_get(&st);
    const int server = svc_settings_get_int(S3W_SETTING_OTA_SERVER);
    const bool use_local = server == 1 || (server == 0 && strcmp(st.ssid, "Heironimus") == 0);
    const char *url = use_local ? OTA_HEIRONIMUS_URL : OTA_URL;
    esp_http_client_config_t http = {
        .url = url,
        .timeout_ms = 30000,
        .keep_alive_enable = true,
        .crt_bundle_attach = use_local ? NULL : esp_crt_bundle_attach,
    };
    esp_https_ota_config_t cfg = {.http_config = &http};
    ESP_LOGI(TAG, "Starting OTA from %s (network %s)", url, st.ssid);
    esp_err_t err;
    if (use_local) {
        err = ota_local_http(url);
    } else {
        esp_https_ota_handle_t handle = NULL;
        err = esp_https_ota_begin(&cfg, &handle);
        while (err == ESP_OK && !esp_https_ota_is_complete_data_received(handle)) {
            err = esp_https_ota_perform(handle);
            const int total = esp_https_ota_get_image_size(handle);
            const int read = esp_https_ota_get_image_len_read(handle);
            s_ota_state = WIFI_OTA_DOWNLOADING;
            s_ota_percent = total > 0 ? (read * 100) / total : 0;
        }
        if (err == ESP_OK) {
            s_ota_state = WIFI_OTA_VERIFYING;
            err = esp_https_ota_finish(handle);
            handle = NULL;
        } else if (handle) {
            esp_https_ota_abort(handle);
        }
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "OTA verified; rebooting into the new slot");
        vTaskDelay(pdMS_TO_TICKS(250));
        esp_restart();
    }
    s_ota_state = WIFI_OTA_FAILED;
    svc_power_hold_screen(false);
    snprintf(s_ota_error, sizeof s_ota_error, "%s", esp_err_to_name(err));
    ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
    s_ota_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t wifi_link_ota_start(void)
{
    svc_wifi_status_t st;
    svc_wifi_get(&st);
    if (st.state != SVC_WIFI_CONNECTED) return ESP_ERR_INVALID_STATE;
    if (s_ota_task) return ESP_ERR_INVALID_STATE;
    s_ota_state = WIFI_OTA_STARTING;
    return xTaskCreate(ota_task, "watch_ota", 8192, NULL, 5, &s_ota_task) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

static void fill(s3w_v1_Envelope *env)
{
    svc_wifi_status_t st;
    svc_wifi_get(&st);
    env->which_body = s3w_v1_Envelope_wifi_status_tag;
    s3w_v1_WifiStatus *m = &env->body.wifi_status;
    m->on = st.on;
    m->state = st.state;
    m->error = st.error;
    snprintf(m->error_ssid, sizeof m->error_ssid, "%s", st.error_ssid);
    if (st.state == SVC_WIFI_CONNECTING || st.state == SVC_WIFI_CONNECTED) {
        snprintf(m->ssid, sizeof m->ssid, "%s", st.ssid);
    }
    if (st.state == SVC_WIFI_CONNECTED) {
        const uint8_t *b = (const uint8_t *)&st.ip; // network byte order
        snprintf(m->ip, sizeof m->ip, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        m->rssi = st.rssi;
    }
    m->saved_count = st.saved_count;
    for (int i = 0; i < st.saved_count; i++) {
        snprintf(m->saved[i], sizeof m->saved[i], "%s", st.saved[i]);
    }
}

// Link task.
static void on_config(void *ctx, const s3w_v1_Envelope *req)
{
    (void)ctx;
    if (req->id == 0) {
        return; // a change must be a request: the phone needs its answer
    }
    const s3w_v1_WifiConfig *c = &req->body.wifi_config;
    esp_err_t err = ESP_OK;
    switch (c->op) {
    case s3w_v1_WifiOp_WIFI_OP_GET:
        break;
    case s3w_v1_WifiOp_WIFI_OP_ADD:
        err = svc_wifi_add(c->ssid, c->password);
        break;
    case s3w_v1_WifiOp_WIFI_OP_FORGET:
        err = svc_wifi_forget(c->ssid);
        break;
    case s3w_v1_WifiOp_WIFI_OP_SET_ON:
        err = svc_wifi_set_on(c->on);
        break;
    case 4: // TailsWatch+ OTA update.
        err = wifi_link_ota_start();
        break;
    default:
        svc_link_reply_status(req, s3w_v1_StatusCode_STATUS_UNSUPPORTED, "unknown op");
        return;
    }
    const int32_t code = err == ESP_OK                ? s3w_v1_StatusCode_STATUS_OK
                         : err == ESP_ERR_NO_MEM      ? s3w_v1_StatusCode_STATUS_NO_SPACE
                         : err == ESP_ERR_INVALID_ARG ? s3w_v1_StatusCode_STATUS_INVALID
                         : err == ESP_ERR_NOT_FOUND   ? s3w_v1_StatusCode_STATUS_INVALID
                                                      : s3w_v1_StatusCode_STATUS_INTERNAL;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "WifiConfig op %lu: %s", (unsigned long)c->op, esp_err_to_name(err));
    }
    s3w_v1_Envelope *r = heap_caps_calloc(1, sizeof *r, PSRAM);
    if (!r) {
        svc_link_reply_status(req, s3w_v1_StatusCode_STATUS_INTERNAL, "no memory");
        return;
    }
    fill(r);
    r->has_status = true;
    r->status.code = code;
    svc_link_reply(req, r);
    heap_caps_free(r);
}

// Bus task.
static void on_state(void *ctx, esp_event_base_t base, int32_t id, const void *data, size_t len)
{
    (void)ctx;
    (void)base;
    (void)id;
    (void)data;
    (void)len;
    if (!svc_link_is_up()) {
        return; // the phone asks (WIFI_OP_GET) at the next connect
    }
    s3w_v1_Envelope *env = heap_caps_calloc(1, sizeof *env, PSRAM);
    if (!env) {
        return;
    }
    fill(env);
    if (svc_link_send(env) != ESP_OK) {
        ESP_LOGD(TAG, "WifiStatus not sent");
    }
    heap_caps_free(env);
}

esp_err_t wifi_link_start(void)
{
    ESP_RETURN_ON_ERROR(svc_link_register(s3w_v1_Envelope_wifi_config_tag, on_config, NULL), TAG, "link");
    return s3w_event_subscribe(SVC_WIFI_EVENT, SVC_WIFI_EVT_STATE, on_state, NULL, NULL);
}
