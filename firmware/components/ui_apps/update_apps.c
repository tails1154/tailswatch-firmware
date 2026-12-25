// On-watch system updater. The companion and this app use the same verified
// HTTPS OTA path; the app is useful when the watch is already on Wi-Fi.
#include <stdio.h>

#include "svc_wifi.h"
#include "update_apps.h"
#include "ui_nav.h"
#include "ui_overlay.h"
#include "ui_theme.h"
#include "ui_widgets.h"

typedef struct {
    lv_obj_t *state;
    lv_obj_t *detail;
    lv_obj_t *button;
} update_screen_state_t;

static const screen_def_t s_update_screen;

static const char *wifi_state_text(svc_wifi_state_t state)
{
    switch (state) {
    case SVC_WIFI_CONNECTED: return "Connected";
    case SVC_WIFI_CONNECTING: return "Connecting";
    case SVC_WIFI_IDLE: return "Not connected";
    default: return "Wi-Fi off";
    }
}

static void ota_refresh(lv_timer_t *timer)
{
    update_screen_state_t *s = lv_timer_get_user_data(timer);
    wifi_ota_state_t state;
    int percent;
    char error[48];
    wifi_link_ota_get(&state, &percent, error, sizeof error);
    char text[96];
    if (state == WIFI_OTA_STARTING) snprintf(text, sizeof text, "Connecting to update server");
    else if (state == WIFI_OTA_DOWNLOADING) {
        if (percent > 0) snprintf(text, sizeof text, "Downloading update\n%d%% complete", percent);
        else snprintf(text, sizeof text, "Downloading update\nWaiting for transfer progress");
    }
    else if (state == WIFI_OTA_VERIFYING) snprintf(text, sizeof text, "Verifying update\nDo not power off");
    else if (state == WIFI_OTA_FAILED) snprintf(text, sizeof text, "Update failed\n%s", error[0] ? error : "Unknown error");
    else return;
    lv_label_set_text(s->state, state == WIFI_OTA_FAILED ? "Failed" : state == WIFI_OTA_VERIFYING ? "Verifying" : "Updating");
    lv_label_set_text(s->detail, text);
}

static void refresh(update_screen_state_t *s)
{
    svc_wifi_status_t st;
    svc_wifi_get(&st);
    char detail[96];
    lv_label_set_text(s->state, wifi_state_text(st.state));
    if (st.state == SVC_WIFI_CONNECTED) {
        snprintf(detail, sizeof detail, "%s\nDownload from selected update server\nYour data is preserved", st.ssid);
        lv_obj_remove_state(s->button, LV_STATE_DISABLED);
    } else {
        snprintf(detail, sizeof detail, "Connect Wi-Fi in Settings or Companion\nCurrent: %s", wifi_state_text(st.state));
        lv_obj_add_state(s->button, LV_STATE_DISABLED);
    }
    lv_label_set_text(s->detail, detail);
}

static void start_clicked(lv_event_t *e)
{
    update_screen_state_t *s = lv_event_get_user_data(e);
    const esp_err_t err = wifi_link_ota_start();
    if (err == ESP_OK) {
        lv_label_set_text(s->state, "Updating…");
        lv_label_set_text(s->detail, "Downloading and verifying update\nThe watch will restart when ready");
        lv_obj_add_state(s->button, LV_STATE_DISABLED);
    } else if (err == ESP_ERR_INVALID_STATE) {
        ui_toast_show("Connect to Wi-Fi first", 0);
        refresh(s);
    } else {
        ui_toast_show("Update could not start", 0);
    }
}

static void create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    update_screen_state_t *s = ui_screen_state(screen);
    lv_obj_t *list = s3w_list_create(root);
    s3w_header_create(list, "System update");
    s->state = lv_label_create(list);
    s->detail = lv_label_create(list);
    s->button = s3w_button_create(list, S3W_BUTTON_PRIMARY, LV_SYMBOL_REFRESH "  Check and install");
    lv_obj_set_style_text_font(s->state, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s->state, ui_color(UI_COLOR_STAND), 0);
    lv_obj_set_style_text_color(s->detail, ui_color(UI_COLOR_TEXT_DIM), 0);
    lv_obj_set_width(s->state, 370);
    lv_obj_set_width(s->detail, 370);
    lv_label_set_long_mode(s->state, LV_LABEL_LONG_WRAP);
    lv_label_set_long_mode(s->detail, LV_LABEL_LONG_WRAP);
    lv_obj_add_event_cb(s->button, start_clicked, LV_EVENT_CLICKED, s);
    refresh(s);
    ui_screen_timer_create(screen, ota_refresh, 500, s);
}

void update_apps_init(void)
{
    static bool done;
    if (done) return;
    done = true;
    ui_nav_register(&s_update_screen);
}

static const screen_def_t s_update_screen = {
    .id = "system_update",
    .on_create = create,
    .state_size = sizeof(update_screen_state_t),
};
