#include "svc_weather.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "envelope.pb.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "s3w_event.h"
#include "svc_link.h"
#include "svc_settings.h"
#include "svc_wifi.h"
#include "svc_worker.h"

static const char *TAG = "svc_weather";
ESP_EVENT_DEFINE_BASE(SVC_WEATHER_EVENT);

#define NVS_NS "s3w_weather"
#define NVS_KEY "cache"
#define CACHE_VERSION 1u
#define POLL_MS (15u * 60u * 1000u)
#define HTTP_TIMEOUT_MS 15000
#define WEATHER_RESPONSE_MAX 4096

static weather_t s_weather;
static TaskHandle_t s_task;
static volatile bool s_refresh_requested;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void post_updated(void)
{
    if (s3w_event_post(SVC_WEATHER_EVENT, SVC_WEATHER_EVT_UPDATED, NULL, 0) != ESP_OK) {
        ESP_LOGW(TAG, "weather update event dropped");
    }
}

static void on_setting(void *ctx, esp_event_base_t base, int32_t id, const void *data, size_t len)
{
    (void)ctx;
    (void)base;
    if (id == SVC_SETTINGS_EVT_CHANGED && len >= sizeof(svc_settings_evt_changed_t)) {
        const uint16_t setting = ((const svc_settings_evt_changed_t *)data)->id;
        if (setting == S3W_SETTING_WEATHER_ZIP || setting == S3W_SETTING_WEATHER_LOCAL ||
            setting == S3W_SETTING_OTA_SERVER) {
            s_refresh_requested = true;
        }
    }
}

static void save_job(void *ctx)
{
    weather_t *weather = ctx;
    struct {
        uint32_t version;
        weather_t weather;
    } blob = {.version = CACHE_VERSION, .weather = *weather};
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, NVS_KEY, &blob, sizeof blob);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "cache save failed: %s", esp_err_to_name(err));
    free(weather);
}

static void save_cache(void)
{
    weather_t *copy = malloc(sizeof *copy);
    if (!copy) return;
    *copy = s_weather;
    if (svc_worker_submit(save_job, copy) != ESP_OK) free(copy);
}

static void load_cache(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    struct {
        uint32_t version;
        weather_t weather;
    } blob;
    size_t len = sizeof blob;
    if (nvs_get_blob(h, NVS_KEY, &blob, &len) == ESP_OK && len == sizeof blob &&
        blob.version == CACHE_VERSION && blob.weather.valid) {
        s_weather = blob.weather;
        ESP_LOGI(TAG, "restored cached forecast for %s", s_weather.location);
    }
    nvs_close(h);
}

static void url_encode(const char *in, char *out, size_t out_len)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t pos = 0;
    for (; in && *in && pos + 1 < out_len; in++) {
        const unsigned char c = (unsigned char)*in;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out[pos++] = (char)c;
        } else if (pos + 3 < out_len) {
            out[pos++] = '%';
            out[pos++] = hex[c >> 4];
            out[pos++] = hex[c & 0x0F];
        } else {
            break;
        }
    }
    if (out_len) out[pos < out_len ? pos : out_len - 1] = '\0';
}

static bool http_json(const char *url, cJSON **out)
{
    *out = NULL;
    svc_wifi_status_t wifi;
    svc_wifi_get(&wifi);
    const int server = svc_settings_get_int(S3W_SETTING_OTA_SERVER);
    const bool local = svc_settings_get_bool(S3W_SETTING_WEATHER_LOCAL) || server == 1 ||
                       (server == 0 && strcmp(wifi.ssid, "Heironimus") == 0);
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .crt_bundle_attach = local ? NULL : esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open %s: %s", url, esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }
    esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    char *body = calloc(1, WEATHER_RESPONSE_MAX);
    int total = 0;
    if (status == 200 && body) {
        while (total + 1 < WEATHER_RESPONSE_MAX) {
            const int got = esp_http_client_read(client, body + total, WEATHER_RESPONSE_MAX - total - 1);
            if (got <= 0) break;
            total += got;
        }
        body[total] = '\0';
        if (total > 0) *out = cJSON_Parse(body);
    } else if (status != 200) {
        ESP_LOGW(TAG, "weather server returned HTTP %d", status);
    }
    free(body);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return *out != NULL;
}

static double json_number(cJSON *object, const char *name, double fallback)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsNumber(item) ? item->valuedouble : fallback;
}

static uint32_t map_condition(int code)
{
    if (code == 0) return 0;
    if (code <= 3) return 6;
    if (code == 45 || code == 48) return 5;
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return 3;
    if (code >= 95) return 4;
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return 2;
    return 1;
}

static bool fetch_weather(void)
{
    char zip[16] = "";
    if (svc_settings_get_str(S3W_SETTING_WEATHER_ZIP, zip, sizeof zip) != ESP_OK || !zip[0]) return false;
    svc_wifi_status_t wifi;
    svc_wifi_get(&wifi);
    if (wifi.state != SVC_WIFI_CONNECTED) return false;

    const int server = svc_settings_get_int(S3W_SETTING_OTA_SERVER);
    const bool local = svc_settings_get_bool(S3W_SETTING_WEATHER_LOCAL) || server == 1 ||
                       (server == 0 && strcmp(wifi.ssid, "Heironimus") == 0);
    const char *base = local ? "http://10.0.0.18:9782" : "https://tails1154.com:9782";
    char encoded[48];
    url_encode(zip, encoded, sizeof encoded);
    char url[256];
    snprintf(url, sizeof url, "%s/cgi-bin/watch/weather.py?kind=geocode&name=%s", base, encoded);
    cJSON *geocode = NULL;
    if (!http_json(url, &geocode)) return false;
    cJSON *results = cJSON_GetObjectItemCaseSensitive(geocode, "results");
    cJSON *first = cJSON_IsArray(results) ? cJSON_GetArrayItem(results, 0) : NULL;
    if (!first) {
        cJSON_Delete(geocode);
        return false;
    }
    const double latitude = json_number(first, "latitude", 999);
    const double longitude = json_number(first, "longitude", 999);
    if (latitude < -90 || latitude > 90 || longitude < -180 || longitude > 180) {
        cJSON_Delete(geocode);
        return false;
    }
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(first, "name"));
    const char *admin = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(first, "admin1"));
    const char *country = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(first, "country"));
    snprintf(url, sizeof url, "%s/cgi-bin/watch/weather.py?kind=forecast&latitude=%.5f&longitude=%.5f",
             base, latitude, longitude);
    cJSON_Delete(geocode);

    cJSON *forecast = NULL;
    if (!http_json(url, &forecast)) return false;
    cJSON *current = cJSON_GetObjectItemCaseSensitive(forecast, "current");
    const double temp_f = cJSON_IsObject(current) ? json_number(current, "temperature_2m", NAN) : NAN;
    const double feels_f = cJSON_IsObject(current) ? json_number(current, "apparent_temperature", NAN) : NAN;
    if (isnan(temp_f) || isnan(feels_f)) {
        cJSON_Delete(forecast);
        return false;
    }
    weather_t next = {0};
    next.valid = true;
    next.temp_dc = (int32_t)lround((temp_f - 32.0) * 50.0 / 9.0);
    next.feels_dc = (int32_t)lround((feels_f - 32.0) * 50.0 / 9.0);
    next.condition = map_condition((int)json_number(current, "weather_code", -1));
    next.humidity_pct = (uint32_t)lround(fmax(0, json_number(current, "relative_humidity_2m", 0)));
    next.wind_kmh = (uint32_t)lround(fmax(0, json_number(current, "wind_speed_10m", 0)) * 1.60934);
    next.is_day = json_number(current, "is_day", 1) != 0;
    next.fetched_ms = now_ms();
    if (name && admin && country) snprintf(next.location, sizeof next.location, "%s, %s, %s", name, admin, country);
    else if (name) snprintf(next.location, sizeof next.location, "%s", name);
    cJSON_Delete(forecast);
    s_weather = next;
    save_cache();
    post_updated();
    ESP_LOGI(TAG, "updated forecast for %s", s_weather.location);
    return true;
}

static void weather_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (s_refresh_requested || !s_weather.valid || now_ms() - s_weather.fetched_ms >= (int64_t)POLL_MS) {
            s_refresh_requested = false;
            (void)fetch_weather();
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

static void on_weather(void *ctx, const s3w_v1_Envelope *req)
{
    (void)ctx;
    if (req->id != 0) svc_link_reply_status(req, s3w_v1_StatusCode_STATUS_OK, NULL);
    const s3w_v1_WeatherUpdate *w = &req->body.weather;
    weather_t next = {0};
    next.valid = true;
    next.temp_dc = w->current.temp_dc;
    next.feels_dc = w->current.feels_dc;
    next.condition = w->current.condition;
    next.humidity_pct = w->current.humidity_pct;
    next.wind_kmh = w->current.wind_kmh;
    next.is_day = w->current.is_day;
    next.fetched_ms = w->fetched_ms ? w->fetched_ms : now_ms();
    snprintf(next.location, sizeof next.location, "%s", w->location);
    s_weather = next;
    save_cache();
    post_updated();
}

esp_err_t svc_weather_start(void)
{
    load_cache();
    esp_err_t settings_err =
        s3w_event_subscribe(SVC_SETTINGS_EVENT, SVC_SETTINGS_EVT_CHANGED, on_setting, NULL, NULL);
    if (settings_err != ESP_OK) return settings_err;
    esp_err_t err = svc_link_register(s3w_v1_Envelope_weather_tag, on_weather, NULL);
    if (err != ESP_OK) return err;
    if (xTaskCreate(weather_task, "weather", 6144, NULL, 4, &s_task) != pdPASS) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

esp_err_t svc_weather_refresh(void)
{
    if (!s_task) return ESP_ERR_INVALID_STATE;
    s_refresh_requested = true;
    return ESP_OK;
}

void svc_weather_get(weather_t *out)
{
    if (out) *out = s_weather;
}
