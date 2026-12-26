#include <stdio.h>
#include <stdlib.h>

#include "esp_timer.h"
#include "crypto_apps.h"
#include "svc_crypto.h"
#include "ui_nav.h"
#include "ui_overlay.h"
#include "ui_theme.h"
#include "ui_widgets.h"

typedef struct {
    lv_obj_t *status;
    lv_obj_t *prices[SVC_CRYPTO_COIN_COUNT];
} crypto_screen_state_t;

static const screen_def_t s_crypto_screen;

static void refresh(crypto_screen_state_t *s)
{
    svc_crypto_state_t state;
    svc_crypto_get(&state);
    char line[128];
    if (!state.valid) {
        lv_label_set_text(s->status, state.refreshing ? "Connecting to price service..." :
                                                        "No cached prices\nConnect Wi-Fi to fetch");
        for (size_t i = 0; i < SVC_CRYPTO_COIN_COUNT; i++) lv_label_set_text(s->prices[i], "--");
        return;
    }
    const int64_t age = esp_timer_get_time() / 1000 - state.fetched_ms;
    if (state.refreshing) snprintf(line, sizeof line, "Refreshing...  Cached %llds ago", (long long)(age / 1000));
    else if (age > 15 * 60 * 1000) snprintf(line, sizeof line, "Cached %lldm ago", (long long)(age / 60000));
    else snprintf(line, sizeof line, "Updated %llds ago", (long long)(age / 1000));
    lv_label_set_text(s->status, line);
    for (size_t i = 0; i < SVC_CRYPTO_COIN_COUNT; i++) {
        const svc_crypto_coin_t *coin = &state.coin[i];
        if (!coin->valid) {
            lv_label_set_text(s->prices[i], "Unavailable");
            continue;
        }
        const int64_t dollars = coin->price_usd_micro / 1000000;
        const int64_t cents = llabs(coin->price_usd_micro / 10000) % 100;
        const int32_t change = coin->change_bp;
        snprintf(line, sizeof line, "%s  $%lld.%02lld  %s%d.%02d%%", coin->symbol,
                 (long long)dollars, (long long)cents, change >= 0 ? "+" : "-", abs(change) / 100,
                 abs(change) % 100);
        lv_label_set_text(s->prices[i], line);
    }
}

static void refresh_clicked(lv_event_t *e)
{
    crypto_screen_state_t *s = lv_event_get_user_data(e);
    if (svc_crypto_refresh() == ESP_OK) {
        ui_toast_show("Updating prices...", 1500);
        refresh(s);
    }
}

static void timer(lv_timer_t *t) { refresh(lv_timer_get_user_data(t)); }

static void create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    crypto_screen_state_t *s = ui_screen_state(screen);
    lv_obj_t *list = s3w_list_create(root);
    s3w_header_create(list, "Crypto");
    s->status = lv_label_create(list);
    lv_obj_set_width(s->status, 370);
    lv_label_set_long_mode(s->status, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_color(s->status, ui_color(UI_COLOR_TEXT_DIM), 0);
    for (size_t i = 0; i < SVC_CRYPTO_COIN_COUNT; i++) {
        s->prices[i] = lv_label_create(list);
        lv_obj_set_width(s->prices[i], 370);
        lv_obj_set_style_text_font(s->prices[i], &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(s->prices[i], ui_color(UI_COLOR_TEXT), 0);
    }
    lv_obj_t *button = s3w_button_create(list, S3W_BUTTON_SECONDARY, "Refresh prices");
    lv_obj_add_event_cb(button, refresh_clicked, LV_EVENT_CLICKED, s);
    refresh(s);
    ui_screen_timer_create(screen, timer, 5000, s);
}

void crypto_apps_init(void)
{
    static bool done;
    if (done) return;
    done = true;
    ui_nav_register(&s_crypto_screen);
}

static const screen_def_t s_crypto_screen = {
    .id = "crypto",
    .on_create = create,
    .state_size = sizeof(crypto_screen_state_t),
};
