#include "nearby_apps.h"

#include <dirent.h>
#include <stdio.h>
#include <string.h>

#include "svc_nearby.h"
#include "ui_nav.h"
#include "ui_overlay.h"
#include "ui_theme.h"
#include "ui_widgets.h"

#define NEARBY_FILE_MAX 12

typedef struct {
    ui_screen_t *screen;
    lv_obj_t *list;
    lv_obj_t *status;
    char paths[NEARBY_FILE_MAX][SVC_NEARBY_MAX_PATH];
    char peer_ids[SVC_NEARBY_MAX_PEERS][65];
    char selected_peer[65];
} nearby_screen_state_t;

static const screen_def_t s_nearby_screen;

static void set_status(nearby_screen_state_t *s, const char *text)
{
    if (s && s->status) {
        lv_label_set_text(s->status, text ? text : "");
    }
}

static void send_file_clicked(lv_event_t *event)
{
    nearby_screen_state_t *s = lv_event_get_user_data(event);
    const char *path = lv_obj_get_user_data(lv_event_get_target(event));
    if (!s || !path || !s->selected_peer[0]) {
        ui_toast_show("Choose a Luma device first", 0);
        return;
    }
    const esp_err_t err = svc_nearby_send_file(path, s->selected_peer);
    ui_toast_show(err == ESP_OK ? "Sending…" : "Could not start transfer", 0);
}

static void peer_clicked(lv_event_t *event)
{
    nearby_screen_state_t *s = lv_event_get_user_data(event);
    const char *peer_id = lv_obj_get_user_data(lv_event_get_target(event));
    if (!s || !peer_id) return;
    strlcpy(s->selected_peer, peer_id, sizeof s->selected_peer);
    ui_toast_show("Recipient selected", 0);
}

static void offer_reply(lv_event_t *event)
{
    nearby_screen_state_t *s = lv_event_get_user_data(event);
    const bool accept = (bool)(intptr_t)lv_obj_get_user_data(lv_event_get_target(event));
    const esp_err_t err = svc_nearby_offer_reply(accept);
    if (err != ESP_OK) {
        ui_toast_show("Offer is no longer available", 0);
    } else if (s) {
        set_status(s, accept ? "Receiving file…" : "Offer declined");
    }
}

static void refresh(nearby_screen_state_t *s)
{
    if (!s || !s->list) return;
    const int32_t y = lv_obj_get_scroll_y(s->list);
    lv_obj_clean(s->list);
    s3w_header_create(s->list, "Nearby");

    svc_nearby_status_t st;
    svc_nearby_get(&st);
    char line[128];
    if (!st.bridge_seen) {
        snprintf(line, sizeof line, "Waiting for Luma bridge on Wi‑Fi");
    } else if (!st.connected) {
        snprintf(line, sizeof line, "Found %s; connecting…", st.bridge_name);
    } else if (st.last_error[0]) {
        snprintf(line, sizeof line, "%s", st.last_error);
    } else if (st.sending) {
        snprintf(line, sizeof line, "Sending file…");
    } else if (st.receiving) {
        snprintf(line, sizeof line, "Receiving file…");
    } else {
        snprintf(line, sizeof line, "Luma bridge ready");
    }
    s->status = lv_label_create(s->list);
    lv_label_set_text(s->status, line);
    lv_label_set_long_mode(s->status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s->status, LV_PCT(100));
    lv_obj_set_style_text_color(s->status, ui_color(UI_COLOR_TEXT_DIM), 0);

    if (st.pending_name[0]) {
        char offer[160];
        snprintf(offer, sizeof offer, "Incoming: %s\n%llu bytes", st.pending_name,
                 (unsigned long long)st.pending_size);
        lv_obj_t *card = s3w_card_create(s->list);
        lv_obj_set_width(card, LV_PCT(100));
        lv_obj_t *label = lv_label_create(card);
        lv_label_set_text(label, offer);
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(label, LV_PCT(100));
        lv_obj_t *accept = s3w_button_create(card, S3W_BUTTON_PRIMARY, "Accept");
        lv_obj_set_user_data(accept, (void *)(intptr_t)true);
        lv_obj_add_event_cb(accept, offer_reply, LV_EVENT_CLICKED, s);
        lv_obj_t *decline = s3w_button_create(card, S3W_BUTTON_SECONDARY, "Decline");
        lv_obj_set_user_data(decline, (void *)(intptr_t)false);
        lv_obj_add_event_cb(decline, offer_reply, LV_EVENT_CLICKED, s);
    }

    lv_obj_t *peer_header = lv_label_create(s->list);
    lv_label_set_text(peer_header, "LUMA DEVICES");
    lv_obj_set_style_text_color(peer_header, ui_color(UI_COLOR_TEXT_DIM), 0);
    for (uint8_t i = 0; i < st.peer_count; i++) {
        lv_obj_t *row = s3w_list_add_row(s->list, NULL, st.peers[i].name, "Send files from Nearby", NULL);
        strlcpy(s->peer_ids[i], st.peers[i].id, sizeof s->peer_ids[i]);
        lv_obj_set_user_data(row, s->peer_ids[i]);
        lv_obj_add_event_cb(row, peer_clicked, LV_EVENT_CLICKED, s);
    }
    if (st.peer_count == 0) {
        lv_obj_t *empty = lv_label_create(s->list);
        lv_label_set_text(empty, "No Luma devices discovered yet.");
        lv_obj_set_style_text_color(empty, ui_color(UI_COLOR_TEXT_DIM), 0);
    }

    lv_obj_t *files_header = lv_label_create(s->list);
    lv_label_set_text(files_header, "SEND FROM /Nearby");
    lv_obj_set_style_text_color(files_header, ui_color(UI_COLOR_TEXT_DIM), 0);
    DIR *dir = opendir("/flash/Nearby");
    size_t count = 0;
    struct dirent *entry;
    while (dir && (entry = readdir(dir)) != NULL && count < NEARBY_FILE_MAX) {
        if (entry->d_name[0] == '.') continue;
        if (snprintf(s->paths[count], sizeof s->paths[count], "/flash/Nearby/%s", entry->d_name) >=
            (int)sizeof s->paths[count]) {
            continue;
        }
        lv_obj_t *row = s3w_list_add_row(s->list, NULL, entry->d_name, "Tap to send", LV_SYMBOL_UPLOAD);
        lv_obj_set_user_data(row, s->paths[count]);
        lv_obj_add_event_cb(row, send_file_clicked, LV_EVENT_CLICKED, s);
        count++;
    }
    if (dir) closedir(dir);
    if (count == 0) {
        lv_obj_t *empty = lv_label_create(s->list);
        lv_label_set_text(empty, "Copy files into /flash/Nearby first.");
        lv_obj_set_style_text_color(empty, ui_color(UI_COLOR_TEXT_DIM), 0);
    }
    lv_obj_update_layout(s->list);
    lv_obj_scroll_to_y(s->list, y, LV_ANIM_OFF);
}

static void refresh_timer(lv_timer_t *timer)
{
    refresh(lv_timer_get_user_data(timer));
}

static void create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    nearby_screen_state_t *s = ui_screen_state(screen);
    s->screen = screen;
    s->list = s3w_list_create(root);
    refresh(s);
    ui_screen_timer_create(screen, refresh_timer, 1000, s);
}

void nearby_apps_init(void)
{
    static bool done;
    if (done) return;
    done = true;
    ui_nav_register(&s_nearby_screen);
}

static const screen_def_t s_nearby_screen = {
    .id = "nearby",
    .on_create = create,
    .state_size = sizeof(nearby_screen_state_t),
};
