#include "svc_crypto.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "svc_wifi.h"
#include "svc_worker.h"

static const char *TAG = "svc_crypto";
#define NVS_NS "s3w_crypto"
#define NVS_KEY "cache"
#define CACHE_VERSION 1u
#define POLL_MS (5u * 60u * 1000u)
#define BODY_MAX 4096
#define PRICE_URL "https://api.coingecko.com/api/v3/simple/price?ids=bitcoin,ethereum,solana&vs_currencies=usd&include_24hr_change=true"

static const char *const IDS[SVC_CRYPTO_COIN_COUNT] = {"bitcoin", "ethereum", "solana"};
static const char *const SYMBOLS[SVC_CRYPTO_COIN_COUNT] = {"BTC", "ETH", "SOL"};
static svc_crypto_state_t s_state;
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static volatile bool s_refresh_requested;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

typedef struct {
    uint32_t version;
    int64_t fetched_ms;
    int64_t price_usd_micro[SVC_CRYPTO_COIN_COUNT];
    int32_t change_bp[SVC_CRYPTO_COIN_COUNT];
} cache_blob_t;

static void save_job(const void *data, size_t len)
{
    if (len != sizeof(cache_blob_t)) return;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, NVS_KEY, data, len);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "cache save failed: %s", esp_err_to_name(err));
}

static void save_cache(const svc_crypto_state_t *state)
{
    cache_blob_t blob = {.version = CACHE_VERSION, .fetched_ms = state->fetched_ms};
    for (size_t i = 0; i < SVC_CRYPTO_COIN_COUNT; i++) {
        blob.price_usd_micro[i] = state->coin[i].price_usd_micro;
        blob.change_bp[i] = state->coin[i].change_bp;
    }
    if (svc_worker_submit_copy(save_job, &blob, sizeof blob) != ESP_OK) ESP_LOGW(TAG, "cache save not queued");
}

static void load_cache(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    cache_blob_t blob;
    size_t len = sizeof blob;
    if (nvs_get_blob(h, NVS_KEY, &blob, &len) == ESP_OK && len == sizeof blob && blob.version == CACHE_VERSION) {
        s_state.valid = true;
        s_state.fetched_ms = blob.fetched_ms;
        for (size_t i = 0; i < SVC_CRYPTO_COIN_COUNT; i++) {
            snprintf(s_state.coin[i].symbol, sizeof s_state.coin[i].symbol, "%s", SYMBOLS[i]);
            s_state.coin[i].price_usd_micro = blob.price_usd_micro[i];
            s_state.coin[i].change_bp = blob.change_bp[i];
            s_state.coin[i].valid = blob.price_usd_micro[i] > 0;
        }
        ESP_LOGI(TAG, "restored cached crypto prices");
    }
    nvs_close(h);
}

static bool fetch_prices(void)
{
    svc_wifi_status_t wifi;
    svc_wifi_get(&wifi);
    if (wifi.state != SVC_WIFI_CONNECTED) return false;
    esp_http_client_config_t cfg = {
        .url = PRICE_URL,
        .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "CoinGecko open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }
    esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    char *body = calloc(1, BODY_MAX);
    int total = 0;
    if (status == 200 && body) {
        while (total + 1 < BODY_MAX) {
            const int got = esp_http_client_read(client, body + total, BODY_MAX - total - 1);
            if (got <= 0) break;
            total += got;
        }
        body[total] = '\0';
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (status != 200 || !body || total == 0) {
        ESP_LOGW(TAG, "CoinGecko returned HTTP %d", status);
        free(body);
        return false;
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) return false;
    svc_crypto_state_t next = {0};
    next.valid = true;
    next.fetched_ms = now_ms();
    for (size_t i = 0; i < SVC_CRYPTO_COIN_COUNT; i++) {
        snprintf(next.coin[i].symbol, sizeof next.coin[i].symbol, "%s", SYMBOLS[i]);
        cJSON *item = cJSON_GetObjectItemCaseSensitive(root, IDS[i]);
        cJSON *price = item ? cJSON_GetObjectItemCaseSensitive(item, "usd") : NULL;
        cJSON *change = item ? cJSON_GetObjectItemCaseSensitive(item, "usd_24h_change") : NULL;
        if (!cJSON_IsNumber(price)) {
            next.valid = false;
            continue;
        }
        next.coin[i].price_usd_micro = (int64_t)llround(price->valuedouble * 1000000.0);
        next.coin[i].change_bp = cJSON_IsNumber(change) ? (int32_t)lround(change->valuedouble * 100.0) : 0;
        next.coin[i].valid = true;
    }
    cJSON_Delete(root);
    if (!next.valid) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    next.refreshing = false;
    s_state = next;
    xSemaphoreGive(s_lock);
    save_cache(&next);
    ESP_LOGI(TAG, "updated crypto prices");
    return true;
}

static void crypto_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (s_refresh_requested || !s_state.valid || now_ms() - s_state.fetched_ms >= (int64_t)POLL_MS) {
            s_refresh_requested = false;
            (void)fetch_prices();
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_state.refreshing = false;
            xSemaphoreGive(s_lock);
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

esp_err_t svc_crypto_start(void)
{
    if (s_task) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    for (size_t i = 0; i < SVC_CRYPTO_COIN_COUNT; i++) snprintf(s_state.coin[i].symbol, 5, "%s", SYMBOLS[i]);
    load_cache();
    if (xTaskCreate(crypto_task, "crypto", 6144, NULL, 3, &s_task) != pdPASS) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

esp_err_t svc_crypto_refresh(void)
{
    if (!s_task) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.refreshing = true;
    xSemaphoreGive(s_lock);
    s_refresh_requested = true;
    return ESP_OK;
}

void svc_crypto_get(svc_crypto_state_t *out)
{
    if (!out) return;
    if (!s_lock) {
        *out = s_state;
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_state;
    xSemaphoreGive(s_lock);
}
