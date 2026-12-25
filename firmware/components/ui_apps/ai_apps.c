// TailsWatch+ assistant. BOOT double-click opens this screen. Network work and
// microphone capture run off the LVGL task, and responses are marshalled back by
// the screen timer.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "drv_audio.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "s3w_ui.h"
#include "svc_settings.h"
#include "svc_wifi.h"
#include "ui_nav.h"
#include "ui_overlay.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include "ai_apps.h"

#define AI_MAX_TEXT 1800
#define AI_MAX_RECORD_SECONDS 20
#define AI_RATE 16000
#define AI_CHANNELS 2

static const char *TAG = "ai_apps";

typedef struct {
    lv_obj_t *prompt;
    lv_obj_t *answer;
    lv_obj_t *status;
    lv_obj_t *ask;
    lv_obj_t *dictate;
    lv_obj_t *confirm;
    lv_obj_t *link;
    lv_timer_t *poll_timer;
    bool busy;
    bool linked;
    volatile bool recording;
    char device_id[96];
    char user_code[16];
} ai_screen_state_t;

typedef struct {
    ai_screen_state_t *screen;
    char text[AI_MAX_TEXT + 1];
    bool transcribe;
    bool transcription_ok;
} ai_job_t;

static const screen_def_t s_screen;
static ai_screen_state_t *s_active;
static void set_result(void *ctx);
static void auth_result(void *ctx);
static void auth_poll_timer(lv_timer_t *timer);
static void auth_task(void *arg);

static void le16(uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = v >> 8; }
static void le32(uint8_t *p, uint32_t v) { p[0] = v & 0xff; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

static void fail_job(ai_job_t *job, const char *text)
{
    snprintf(job->text, sizeof job->text, "%s", text);
    s3w_ui_post(set_result, job);
    vTaskDelete(NULL);
}

static void format_http_error(char *out, size_t out_len, int status, const char *body)
{
    cJSON *root = body ? cJSON_Parse(body) : NULL;
    cJSON *error = root ? cJSON_GetObjectItemCaseSensitive(root, "error") : NULL;
    if (cJSON_IsString(error) && error->valuestring && error->valuestring[0]) {
        snprintf(out, out_len, "%s", error->valuestring);
        cJSON_Delete(root);
        return;
    }
    cJSON_Delete(root);
    if (status > 0) snprintf(out, out_len, "Assistant server returned HTTP %d", status);
    else snprintf(out, out_len, "Assistant server returned no response");
}

static void copy_json_string(char *out, size_t out_len, const cJSON *item)
{
    if (!out_len) return;
    const char *text = cJSON_IsString(item) && item->valuestring ? item->valuestring : "";
    snprintf(out, out_len, "%s", text);
}

static const char *server_url(const char *path)
{
    static char url[192];
    svc_wifi_status_t st;
    svc_wifi_get(&st);
    const int choice = svc_settings_get_int(S3W_SETTING_OTA_SERVER);
    const bool local = choice == 1 || (choice == 0 && strcmp(st.ssid, "Heironimus") == 0);
    snprintf(url, sizeof url, "%s/cgi-bin/watch/%s", local ? "http://10.0.0.18:9782" : "https://tails1154.com:9782", path);
    return url;
}

static void set_assistant_mode(ai_screen_state_t *s, bool linked)
{
    s->linked = linked;
    if (s->prompt) lv_obj_add_flag(s->prompt, LV_OBJ_FLAG_HIDDEN);
    if (s->ask) lv_obj_add_flag(s->ask, LV_OBJ_FLAG_HIDDEN);
    if (s->dictate) {
        if (linked) lv_obj_clear_flag(s->dictate, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s->dictate, LV_OBJ_FLAG_HIDDEN);
    }
    if (s->confirm) lv_obj_add_flag(s->confirm, LV_OBJ_FLAG_HIDDEN);
    if (s->link) {
        if (linked) lv_obj_add_flag(s->link, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(s->link, LV_OBJ_FLAG_HIDDEN);
    }
}

static void set_result(void *ctx)
{
    ai_job_t *job = ctx;
    if (!job->screen || job->screen != s_active) {
        free(job);
        return;
    }
    job->screen->busy = false;
    job->screen->recording = false;
    if (job->screen->ask) lv_obj_clear_state(job->screen->ask, LV_STATE_DISABLED);
    if (job->screen->dictate) lv_obj_clear_state(job->screen->dictate, LV_STATE_DISABLED);
    if (job->transcribe && job->transcription_ok) {
        lv_label_set_text(job->screen->status, "Is this right?");
        if (job->screen->confirm) {
            lv_obj_clear_flag(job->screen->confirm, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_state(job->screen->confirm, LV_STATE_DISABLED);
        }
    } else {
        lv_label_set_text(job->screen->status, job->transcribe ? "Dictation failed" : "Ready");
        if (job->screen->confirm) lv_obj_add_flag(job->screen->confirm, LV_OBJ_FLAG_HIDDEN);
    }
    if (job->screen->answer) lv_label_set_text(job->screen->answer, job->text);
    free(job);
}

static void network_task(void *arg)
{
    ai_job_t *job = arg;
    char token[513] = "";
    svc_settings_get_str(S3W_SETTING_CODEX_TOKEN, token, sizeof token);
    if (!token[0]) {
        fail_job(job, "Link this watch to 1154codex first");
        return;
    }
    uint8_t *wav = NULL;
    size_t wav_len = 0;
    if (job->transcribe) {
        wav_len = 44 + AI_RATE * AI_MAX_RECORD_SECONDS * AI_CHANNELS * 2;
        wav = heap_caps_malloc(wav_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!wav) wav = malloc(wav_len);
        if (!wav) { fail_job(job, "Not enough memory for recording"); return; }
        memset(wav, 0, 44);
        memcpy(wav, "RIFF", 4); le32(wav + 4, (uint32_t)wav_len - 8); memcpy(wav + 8, "WAVEfmt ", 8);
        le32(wav + 16, 16); le16(wav + 20, 1); le16(wav + 22, AI_CHANNELS); le32(wav + 24, AI_RATE);
        le32(wav + 28, AI_RATE * AI_CHANNELS * 2); le16(wav + 32, AI_CHANNELS * 2); le16(wav + 34, 16);
        memcpy(wav + 36, "data", 4); le32(wav + 40, (uint32_t)wav_len - 44);
        if (drv_audio_in_open(AI_RATE, AI_CHANNELS, 20.0f) != ESP_OK) {
            free(wav); fail_job(job, "Microphone unavailable"); return;
        }
        size_t captured = 0;
        while (job->screen->recording && captured + 12800 <= wav_len - 44) {
            esp_err_t rec = drv_audio_in_read(wav + 44 + captured, 12800);
            if (rec != ESP_OK) { free(wav); fail_job(job, "Microphone read failed"); return; }
            captured += 12800;
        }
        drv_audio_in_close();
        if (captured < 3200) { free(wav); fail_job(job, "Recording was too short"); return; }
        wav_len = 44 + captured;
        le32(wav + 4, (uint32_t)wav_len - 8);
        le32(wav + 40, (uint32_t)captured);
    }
    const char *url = server_url(job->transcribe ? "voice.py" : "ai.py");
    esp_http_client_config_t cfg = {.url = url, .timeout_ms = 180000,
                                    .crt_bundle_attach = strstr(url, "https:") ? esp_crt_bundle_attach : NULL};
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) { free(wav); fail_job(job, "Network client unavailable"); return; }
    if (job->transcribe) {
        esp_http_client_set_method(client, HTTP_METHOD_POST);
        esp_http_client_set_header(client, "Content-Type", "audio/wav");
        esp_http_client_set_header(client, "X-TailsWatch-Token", token);
        if (esp_http_client_open(client, (int)wav_len) != ESP_OK ||
            esp_http_client_write(client, (const char *)wav, (int)wav_len) < 0) {
            free(wav); esp_http_client_cleanup(client); fail_job(job, "Transcription upload failed"); return;
        }
        free(wav);
        esp_http_client_fetch_headers(client);
        const int voice_status = esp_http_client_get_status_code(client);
        int len = 0, got;
        while (len < AI_MAX_TEXT && (got = esp_http_client_read(client, job->text + len, AI_MAX_TEXT - len)) > 0) len += got;
        job->text[len] = 0;
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        if (voice_status == 200) {
            cJSON *root = cJSON_Parse(job->text);
            cJSON *transcript = root ? cJSON_GetObjectItemCaseSensitive(root, "transcript") : NULL;
            if (cJSON_IsString(transcript) && transcript->valuestring && transcript->valuestring[0]) {
                snprintf(job->text, sizeof job->text, "%s", transcript->valuestring);
                job->transcription_ok = true;
                cJSON_Delete(root);
                s3w_ui_post(set_result, job);
                vTaskDelete(NULL);
                return;
            }
            cJSON_Delete(root);
            snprintf(job->text, sizeof job->text, "Transcription response was invalid");
            s3w_ui_post(set_result, job);
            vTaskDelete(NULL);
            return;
        }
        char voice_error[AI_MAX_TEXT + 1];
        format_http_error(voice_error, sizeof voice_error, voice_status, job->text);
        snprintf(job->text, sizeof job->text, "%s", voice_error);
        s3w_ui_post(set_result, job);
        vTaskDelete(NULL);
        return;
    }
    cJSON *request = cJSON_CreateObject();
    if (!request || !cJSON_AddStringToObject(request, "prompt", job->text) ||
        !cJSON_AddStringToObject(request, "device_token", token)) {
        cJSON_Delete(request);
        esp_http_client_cleanup(client);
        fail_job(job, "Could not create assistant request"); return;
    }
    char *body = cJSON_PrintUnformatted(request);
    if (!body) {
        cJSON_Delete(request);
        esp_http_client_cleanup(client);
        fail_job(job, "Could not encode assistant request"); return;
    }
    const int n = strlen(body);
    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    const bool sent = esp_http_client_open(client, n) == ESP_OK && esp_http_client_write(client, body, n) >= 0;
    free(body);
    cJSON_Delete(request);
    if (!sent) {
        esp_http_client_cleanup(client); fail_job(job, "Assistant upload failed"); return;
    }
    esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    if (status == 200) {
        int len = 0, got;
        while (len < AI_MAX_TEXT && (got = esp_http_client_read(client, job->text + len, AI_MAX_TEXT - len)) > 0) len += got;
        if (len > 0) {
            job->text[len] = 0;
            cJSON *root = cJSON_Parse(job->text);
            cJSON *response = root ? cJSON_GetObjectItemCaseSensitive(root, "response") : NULL;
            if (!cJSON_IsString(response) || !response->valuestring) {
                cJSON_Delete(root);
                esp_http_client_close(client); esp_http_client_cleanup(client);
                fail_job(job, "Assistant response was invalid"); return;
            }
            snprintf(job->text, sizeof job->text, "%s", response->valuestring);
            cJSON_Delete(root);
            esp_http_client_close(client); esp_http_client_cleanup(client);
            s3w_ui_post(set_result, job);
            vTaskDelete(NULL);
            return;
        }
    }
    char response[AI_MAX_TEXT + 1] = "";
    int response_len = 0;
    int got;
    while (response_len < AI_MAX_TEXT &&
           (got = esp_http_client_read(client, response + response_len,
                                       AI_MAX_TEXT - response_len)) > 0) {
        response_len += got;
    }
    response[response_len] = 0;
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    free(wav);
    format_http_error(job->text, sizeof job->text, status, response);
    s3w_ui_post(set_result, job);
    vTaskDelete(NULL);
}

static void ask(lv_event_t *e)
{
    ai_screen_state_t *s = lv_event_get_user_data(e);
    if (s->busy) return;
    ai_job_t *job = calloc(1, sizeof *job);
    if (!job) return;
    job->screen = s;
    snprintf(job->text, sizeof job->text, "%s", lv_textarea_get_text(s->prompt));
    if (!job->text[0]) { free(job); ui_toast_show("Enter a question", 0); return; }
    s->busy = true;
    lv_obj_add_state(s->ask, LV_STATE_DISABLED);
    lv_obj_add_state(s->dictate, LV_STATE_DISABLED);
    lv_label_set_text(s->status, "Asking 1154codex...");
    xTaskCreate(network_task, "watch_ai", 8192, job, 4, NULL);
}

static void dictate(lv_event_t *e)
{
    ai_screen_state_t *s = lv_event_get_user_data(e);
    if (s->recording) {
        s->recording = false;
        lv_label_set_text(s->status, "Transcribing...");
        return;
    }
    if (s->busy) return;
    ai_job_t *job = calloc(1, sizeof *job);
    if (!job) return;
    job->screen = s;
    job->transcribe = true;
    s->busy = true;
    s->recording = true;
    lv_obj_add_state(s->ask, LV_STATE_DISABLED);
    lv_label_set_text(s->status, "Recording. Tap Dictate to stop");
    xTaskCreate(network_task, "watch_dictate", 8192, job, 4, NULL);
}

static void confirm_transcript(lv_event_t *e)
{
    ai_screen_state_t *s = lv_event_get_user_data(e);
    if (!s || s->busy || !s->answer) return;
    const char *text = lv_label_get_text(s->answer);
    if (!text || !text[0]) return;
    ai_job_t *job = calloc(1, sizeof *job);
    if (!job) return;
    job->screen = s;
    snprintf(job->text, sizeof job->text, "%s", text);
    s->busy = true;
    lv_obj_add_state(s->confirm, LV_STATE_DISABLED);
    lv_obj_add_state(s->dictate, LV_STATE_DISABLED);
    lv_label_set_text(s->status, "Contacting AI Server...");
    if (xTaskCreate(network_task, "watch_ai_confirm", 8192, job, 4, NULL) != pdPASS) {
        s->busy = false;
        lv_obj_clear_state(s->confirm, LV_STATE_DISABLED);
        lv_obj_clear_state(s->dictate, LV_STATE_DISABLED);
        lv_label_set_text(s->status, "Could not start AI request");
        free(job);
    }
}

static int http_json(const char *path, const char *body, char *out, size_t out_len)
{
    const char *url = server_url(path);
    esp_http_client_config_t cfg = {.url = url, .timeout_ms = 30000,
                                    .crt_bundle_attach = strstr(url, "https:") ? esp_crt_bundle_attach : NULL};
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return -1;
    const int n = body ? strlen(body) : 0;
    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    if (esp_http_client_open(client, n) != ESP_OK || (n && esp_http_client_write(client, body, n) < 0)) {
        esp_http_client_cleanup(client); return -2;
    }
    esp_http_client_fetch_headers(client);
    int len = 0, got;
    while (len + 1 < (int)out_len && (got = esp_http_client_read(client, out + len, out_len - len - 1)) > 0) len += got;
    out[len] = 0;
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_close(client); esp_http_client_cleanup(client);
    return status;
}

typedef struct {
    ai_screen_state_t *screen;
    bool poll;
    int http_status;
    char response[1800];
} auth_job_t;

static void show_link_code(ai_screen_state_t *s)
{
    lv_label_set_text_fmt(s->status,
                          "Enter code %s at:\nhttp://tails1154.com:9782/cgi-bin/1154codex/device.py?user_code=%s",
                          s->user_code, s->user_code);
}

static void auth_poll_timer(lv_timer_t *timer)
{
    ai_screen_state_t *s = lv_timer_get_user_data(timer);
    if (!s || s != s_active || s->busy || !s->device_id[0] || !s->user_code[0]) return;
    auth_job_t *job = calloc(1, sizeof *job);
    if (!job) return;
    job->screen = s;
    job->poll = true;
    s->busy = true;
    lv_obj_add_state(s->link, LV_STATE_DISABLED);
    lv_label_set_text(s->status, "Checking approval...");
    if (xTaskCreate(auth_task, "codex_poll", 8192, job, 4, NULL) != pdPASS) {
        s->busy = false;
        lv_obj_clear_state(s->link, LV_STATE_DISABLED);
        free(job);
    }
}

static void auth_task(void *arg)
{
    auth_job_t *job = arg;
    if (job->poll) {
        cJSON *request = cJSON_CreateObject();
        cJSON_AddStringToObject(request, "device_auth_id", job->screen->device_id);
        cJSON_AddStringToObject(request, "user_code", job->screen->user_code);
        char *body = request ? cJSON_PrintUnformatted(request) : NULL;
        if (!body) {
            job->http_status = -3;
            snprintf(job->response, sizeof job->response, "{\"error\":\"Could not encode link request\"}");
        } else {
            job->http_status = http_json("device.py?action=exchange", body, job->response, sizeof job->response);
            free(body);
        }
        cJSON_Delete(request);
    } else {
        job->http_status = http_json("device.py?action=create", "{}", job->response, sizeof job->response);
    }
    ESP_LOGI(TAG, "device link %s HTTP %d response: %s",
             job->poll ? "exchange" : "create", job->http_status,
             job->response[0] ? job->response : "<empty>");
    s3w_ui_post(auth_result, job);
    vTaskDelete(NULL);
}

static void link_clicked(lv_event_t *e)
{
    ai_screen_state_t *s = lv_event_get_user_data(e);
    if (s->busy) return;
    auth_job_t *job = calloc(1, sizeof *job);
    if (!job) return;
    job->screen = s;
    job->poll = s->user_code[0] != 0;
    s->busy = true;
    lv_obj_add_state(s->link, LV_STATE_DISABLED);
    lv_label_set_text(s->status, job->poll ? "Checking approval..." : "Requesting device code...");
    xTaskCreate(auth_task, "codex_link", 8192, job, 4, NULL);
}

static void auth_result(void *ctx)
{
    auth_job_t *job = ctx;
    ai_screen_state_t *s = job->screen;
    if (!s || s != s_active) {
        free(job);
        return;
    }
    s->busy = false;
    lv_obj_clear_state(s->link, LV_STATE_DISABLED);
    cJSON *root = cJSON_Parse(job->response);
    cJSON *device_auth_id = root ? cJSON_GetObjectItemCaseSensitive(root, "device_auth_id") : NULL;
    cJSON *user_code = root ? cJSON_GetObjectItemCaseSensitive(root, "user_code") : NULL;
    cJSON *access_token = root ? cJSON_GetObjectItemCaseSensitive(root, "access_token") : NULL;
    cJSON *error = root ? cJSON_GetObjectItemCaseSensitive(root, "error") : NULL;
    if (!job->poll && cJSON_IsString(device_auth_id) && cJSON_IsString(user_code) &&
        device_auth_id->valuestring && user_code->valuestring) {
        copy_json_string(s->device_id, sizeof s->device_id, device_auth_id);
        copy_json_string(s->user_code, sizeof s->user_code, user_code);
        show_link_code(s);
        if (s->poll_timer) lv_timer_del(s->poll_timer);
        s->poll_timer = lv_timer_create(auth_poll_timer, 5000, s);
    } else if (cJSON_IsString(access_token) && access_token->valuestring && access_token->valuestring[0]) {
        svc_settings_set_str(S3W_SETTING_CODEX_TOKEN, access_token->valuestring);
        s->user_code[0] = 0;
        s->device_id[0] = 0;
        if (s->poll_timer) {
            lv_timer_del(s->poll_timer);
            s->poll_timer = NULL;
        }
        set_assistant_mode(s, true);
        lv_label_set_text(s->status, "Linked. Tap Dictate");
    } else if (cJSON_IsString(error) && error->valuestring &&
               strcmp(error->valuestring, "authorization_pending") == 0) {
        show_link_code(s);
    } else {
        if (cJSON_IsString(error) && error->valuestring && error->valuestring[0]) {
            lv_label_set_text_fmt(s->status, "Link failed: %s", error->valuestring);
        } else {
            lv_label_set_text_fmt(s->status, "Link failed (HTTP %d)", job->http_status);
        }
    }
    cJSON_Delete(root);
    free(job);
}

static void create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    ai_screen_state_t *s = ui_screen_state(screen);
    s_active = s;
    lv_obj_t *list = s3w_list_create(root);
    s3w_header_create(list, "Assistant");
    s->status = lv_label_create(list);
    lv_obj_set_width(s->status, 370);
    lv_label_set_long_mode(s->status, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s->status, "1154codex");
    s->prompt = lv_textarea_create(list);
    lv_obj_set_size(s->prompt, 370, 82);
    lv_textarea_set_placeholder_text(s->prompt, "Ask a question");
    lv_obj_set_style_text_font(s->prompt, &lv_font_montserrat_16, 0);
    s->answer = lv_label_create(list);
    lv_obj_set_width(s->answer, 370);
    lv_label_set_long_mode(s->answer, LV_LABEL_LONG_WRAP);
    s->ask = s3w_button_create(list, S3W_BUTTON_PRIMARY, "Ask");
    s->dictate = s3w_button_create(list, S3W_BUTTON_SECONDARY, "Dictate");
    s->confirm = s3w_button_create(list, S3W_BUTTON_PRIMARY, "Yes");
    s->link = s3w_button_create(list, S3W_BUTTON_SECONDARY, "Link 1154codex");
    lv_obj_add_event_cb(s->ask, ask, LV_EVENT_CLICKED, s);
    lv_obj_add_event_cb(s->dictate, dictate, LV_EVENT_CLICKED, s);
    lv_obj_add_event_cb(s->confirm, confirm_transcript, LV_EVENT_CLICKED, s);
    lv_obj_add_event_cb(s->link, link_clicked, LV_EVENT_CLICKED, s);
    lv_obj_add_flag(s->confirm, LV_OBJ_FLAG_HIDDEN);
    char token[513] = "";
    if (svc_settings_get_str(S3W_SETTING_CODEX_TOKEN, token, sizeof token) == ESP_OK && token[0]) {
        set_assistant_mode(s, true);
        lv_label_set_text(s->status, "Linked. Tap Dictate");
    } else {
        set_assistant_mode(s, false);
        lv_label_set_text(s->status, "Link this watch to use Dictate");
    }
}

static void destroy(ui_screen_t *screen)
{
    ai_screen_state_t *s = ui_screen_state(screen);
    if (s->poll_timer) {
        lv_timer_del(s->poll_timer);
        s->poll_timer = NULL;
    }
    if (s_active == s) s_active = NULL;
}

void ai_apps_init(void)
{
    static bool done;
    if (done) return;
    done = true;
    ui_nav_register(&s_screen);
}

static const screen_def_t s_screen = {
    .id = "assistant", .on_create = create, .on_destroy = destroy,
    .flags = UI_SCREEN_KEEP_ON, .state_size = sizeof(ai_screen_state_t),
};
