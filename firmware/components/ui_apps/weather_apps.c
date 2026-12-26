#include <stdio.h>
#include <math.h>
#include <string.h>
#include <time.h>

#include "esp_timer.h"
#include "s3w_event.h"
#include "svc_weather.h"
#include "svc_settings.h"
#include "ui_nav.h"
#include "ui_overlay.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include "wf_engine.h"
#include "weather_apps.h"

typedef struct {
    lv_obj_t *time;
    lv_obj_t *location;
    lv_obj_t *conditions;
    lv_obj_t *detail;
} weather_screen_state_t;

static weather_t s_last;
static const screen_def_t s_weather_screen;
static const screen_def_t s_weather_config_screen;
static void timer(lv_timer_t *t);

static void update_watchface(const weather_t *w)
{
    wf_data_t *d = wf_data_edit();
    d->weather_valid = w && w->valid;
    if (w && w->valid) {
        d->temp_c = (int16_t)(w->temp_dc / 10);
        d->temp_f = (int16_t)lround((double)w->temp_dc * 9.0 / 50.0 + 32.0);
        d->weather = (uint8_t)(w->condition < WF_WEATHER_COUNT ? w->condition : WF_WEATHER_CLOUDY);
        d->weather_night = !w->is_day;
        const int64_t now = esp_timer_get_time() / 1000;
        d->weather_stale = w->fetched_ms > 0 && w->fetched_ms < now &&
                           now - w->fetched_ms > 3LL * 60 * 60 * 1000;
    }
    wf_data_changed(WF_DATA_WEATHER);
}

static void weather_updated(void *ctx, esp_event_base_t base, int32_t id, const void *data, size_t len)
{
    (void)ctx;
    (void)base;
    (void)id;
    (void)data;
    (void)len;
    weather_t w;
    svc_weather_get(&w);
    weather_apps_set(&w);
}

static void refresh_clicked(lv_event_t *e)
{
    (void)e;
    if (svc_weather_refresh() == ESP_OK) ui_toast_show("Updating weather...", 1500);
}

static const char *condition_text(uint32_t c)
{
    switch (c) {
    case 0: return "Clear";
    case 1: return "Cloudy";
    case 2: return "Rain";
    case 3: return "Snow";
    case 4: return "Storm";
    case 5: return "Fog";
    case 6: return "Partly cloudy";
    default: return "Unknown";
    }
}

static void refresh(weather_screen_state_t *s)
{
    char buf[96];
    weather_t w;
    svc_weather_get(&w);
    s_last = w;
    time_t now = ui_clock_now();
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    strftime(buf, sizeof buf, "%a %b %d  %H:%M", &tm_now);
    lv_label_set_text(s->time, buf);
    char zip[16] = "";
    svc_settings_get_str(S3W_SETTING_WEATHER_ZIP, zip, sizeof zip);
    lv_label_set_text(s->location, w.valid && w.location[0] ? w.location : zip[0] ? zip : "Set a ZIP in Settings");
    if (w.valid) {
        const int32_t temp_f = (int32_t)lround((double)w.temp_dc * 9.0 / 50.0 + 32.0);
        const int32_t feels_f = (int32_t)lround((double)w.feels_dc * 9.0 / 50.0 + 32.0);
        snprintf(buf, sizeof buf, "%s  %ld F", condition_text(w.condition), (long)temp_f);
        lv_label_set_text(s->conditions, buf);
        snprintf(buf, sizeof buf, "Feels %ld F  Humidity %lu%%  Wind %lu km/h", (long)feels_f,
                 (unsigned long)w.humidity_pct, (unsigned long)w.wind_kmh);
        lv_label_set_text(s->detail, buf);
    } else {
        lv_label_set_text(s->conditions, "No forecast yet");
        lv_label_set_text(s->detail, zip[0] ? "Waiting for Wi-Fi" : "Set a ZIP in Weather settings");
    }
}

static void create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    weather_screen_state_t *s = ui_screen_state(screen);
    lv_obj_t *list = s3w_list_create(root);
    s3w_header_create(list, "Weather");
    s->time = lv_label_create(list);
    s->location = lv_label_create(list);
    s->conditions = lv_label_create(list);
    s->detail = lv_label_create(list);
    lv_obj_set_style_text_color(s->time, ui_color(UI_COLOR_STAND), 0);
    lv_obj_set_style_text_color(s->location, ui_color(UI_COLOR_TEXT_DIM), 0);
    lv_obj_set_style_text_font(s->conditions, &lv_font_montserrat_24, 0);
    lv_obj_set_width(s->location, 370);
    lv_obj_set_width(s->conditions, 370);
    lv_obj_set_width(s->detail, 370);
    lv_label_set_long_mode(s->location, LV_LABEL_LONG_MODE_WRAP);
    lv_label_set_long_mode(s->conditions, LV_LABEL_LONG_MODE_WRAP);
    lv_label_set_long_mode(s->detail, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_t *refresh_button = s3w_button_create(list, S3W_BUTTON_SECONDARY, "Refresh forecast");
    lv_obj_add_event_cb(refresh_button, refresh_clicked, LV_EVENT_CLICKED, NULL);
    refresh(s);
    ui_screen_timer_create(screen, timer, 60000, s);
}

static void timer(lv_timer_t *t)
{
    refresh(lv_timer_get_user_data(t));
}

void weather_apps_init(void)
{
    static bool done;
    if (done) return;
    done = true;
    ui_nav_register(&s_weather_screen);
    ui_nav_register(&s_weather_config_screen);
    s3w_ui_subscribe(SVC_WEATHER_EVENT, SVC_WEATHER_EVT_UPDATED, weather_updated, NULL, NULL);
    weather_t w;
    svc_weather_get(&w);
    weather_apps_set(&w);
}

void weather_apps_set(const weather_t *w)
{
    if (w) {
        s_last = *w;
        update_watchface(w);
    }
}

const weather_t *weather_apps_get(void) { return &s_last; }
const char *weather_apps_symbol(uint8_t cond, bool day) { (void)day; return condition_text(cond); }
uint32_t weather_apps_color(uint8_t cond, bool day) { (void)cond; (void)day; return 0x40C8E0; }

static const screen_def_t s_weather_screen = {
    .id = "weather",
    .on_create = create,
    .state_size = sizeof(weather_screen_state_t),
};

typedef struct {
    lv_obj_t *zip;
} weather_config_state_t;

static void weather_config_save(lv_event_t *e)
{
    weather_config_state_t *s = lv_event_get_user_data(e);
    const char *zip = lv_textarea_get_text(s->zip);
    if (svc_settings_set_str(S3W_SETTING_WEATHER_ZIP, zip) != ESP_OK) {
        ui_toast_show("ZIP code is too long", 0);
        return;
    }
    (void)svc_weather_refresh();
    ui_nav_back();
}

static void weather_config_create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    weather_config_state_t *s = ui_screen_state(screen);
    s3w_header_create(root, "Weather location");
    s->zip = lv_textarea_create(root);
    lv_obj_set_size(s->zip, 370, 52);
    lv_obj_align(s->zip, LV_ALIGN_TOP_MID, 0, 62);
    lv_textarea_set_one_line(s->zip, true);
    lv_textarea_set_placeholder_text(s->zip, "ZIP or postal code");
    char zip[16] = "";
    svc_settings_get_str(S3W_SETTING_WEATHER_ZIP, zip, sizeof zip);
    lv_textarea_set_text(s->zip, zip);
    lv_obj_t *save = s3w_button_create(root, S3W_BUTTON_PRIMARY, "Save location");
    lv_obj_set_width(save, 370);
    lv_obj_align(save, LV_ALIGN_TOP_MID, 0, 126);
    lv_obj_add_event_cb(save, weather_config_save, LV_EVENT_CLICKED, s);
    lv_obj_t *keyboard = lv_keyboard_create(root);
    lv_obj_set_size(keyboard, 410, 230);
    lv_obj_align(keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_mode(keyboard, LV_KEYBOARD_MODE_NUMBER);
    lv_keyboard_set_textarea(keyboard, s->zip);
}

static const screen_def_t s_weather_config_screen = {
    .id = "weather.config",
    .on_create = weather_config_create,
    .flags = UI_SCREEN_NO_SWIPE_BACK,
    .state_size = sizeof(weather_config_state_t),
};
