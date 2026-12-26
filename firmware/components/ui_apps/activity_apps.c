#include <stdio.h>

#include "activity_apps.h"
#include "svc_activity.h"
#include "svc_settings.h"
#include "ui_nav.h"
#include "ui_overlay.h"
#include "ui_theme.h"
#include "ui_widgets.h"

typedef struct {
    lv_obj_t *steps;
    lv_obj_t *goal;
    lv_obj_t *distance;
    lv_obj_t *calories;
    lv_obj_t *active;
    lv_obj_t *cadence;
    lv_obj_t *ring;
    lv_obj_t *goal_slider;
} activity_screen_state_t;

static const screen_def_t s_activity_screen;

static lv_obj_t *stat_value(lv_obj_t *parent, const char *title, lv_obj_t **out)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *name = lv_label_create(row);
    lv_label_set_text(name, title);
    lv_obj_set_style_text_color(name, ui_color(UI_COLOR_TEXT_DIM), 0);
    *out = lv_label_create(row);
    lv_label_set_text(*out, "--");
    lv_obj_set_style_text_color(*out, ui_color(UI_COLOR_TEXT), 0);
    return row;
}

static void refresh(activity_screen_state_t *s)
{
    svc_activity_state_t st;
    svc_activity_get(&st);
    const activity_summary_t *t = &st.today;
    const uint32_t goal = t->step_goal ? t->step_goal : 10000;
    const uint32_t pct = goal ? (t->steps * 100u) / goal : 0;
    char buf[96];

    snprintf(buf, sizeof buf, "%lu", (unsigned long)t->steps);
    lv_label_set_text(s->steps, buf);
    snprintf(buf, sizeof buf, "of %lu steps  •  %lu%%", (unsigned long)goal,
             (unsigned long)(pct > 100 ? 100 : pct));
    lv_label_set_text(s->goal, buf);
    snprintf(buf, sizeof buf, "%lu.%02lu km", (unsigned long)(t->distance_m / 1000),
             (unsigned long)((t->distance_m % 1000) / 10));
    lv_label_set_text(s->distance, buf);
    snprintf(buf, sizeof buf, "%lu kcal", (unsigned long)t->kcal);
    lv_label_set_text(s->calories, buf);
    snprintf(buf, sizeof buf, "%u min", (unsigned)t->active_min);
    lv_label_set_text(s->active, buf);
    snprintf(buf, sizeof buf, "%u spm%s", (unsigned)st.cadence_spm, st.walking ? "  Walking" : "");
    lv_label_set_text(s->cadence, buf);
    s3w_ring_set_value(s->ring, (int32_t)(pct > 100 ? 100 : pct));
}

static void reset_confirm(bool confirmed, void *ctx)
{
    activity_screen_state_t *s = ctx;
    if (confirmed) {
        if (svc_activity_reset_today() != ESP_OK) {
            ui_toast_show("Could not reset activity", 0);
        }
        refresh(s);
    }
}

static void goal_released(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target_obj(e);
    const int32_t thousands = lv_slider_get_value(slider);
    const esp_err_t err = svc_settings_set_int(S3W_SETTING_STEP_GOAL, thousands * 1000);
    if (err != ESP_OK) {
        ui_toast_show("Could not save step goal", 0);
    } else {
        ui_toast_show("Step goal saved", 1200);
    }
}

static void reset_clicked(lv_event_t *e)
{
    activity_screen_state_t *s = lv_event_get_user_data(e);
    s3w_dialog_show(ui_screen_root(ui_nav_top()), "Reset activity?", "Today's steps and active time will be cleared.",
                    "Reset", true, reset_confirm, s);
}

static void timer(lv_timer_t *t)
{
    refresh(lv_timer_get_user_data(t));
}

static void create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    activity_screen_state_t *s = ui_screen_state(screen);
    lv_obj_t *list = s3w_list_create(root);
    s3w_header_create(list, "Activity");

    s->ring = s3w_ring_create(list, 150, 12, UI_COLOR_MOVE);
    s->steps = lv_label_create(list);
    lv_obj_set_style_text_font(s->steps, UI_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(s->steps, ui_color(UI_COLOR_TEXT), 0);
    s->goal = lv_label_create(list);
    lv_obj_set_style_text_color(s->goal, ui_color(UI_COLOR_TEXT_DIM), 0);

    int32_t goal_thousands = (svc_settings_get_int(S3W_SETTING_STEP_GOAL) + 500) / 1000;
    if (goal_thousands < 1) {
        goal_thousands = 1;
    } else if (goal_thousands > 100) {
        goal_thousands = 100;
    }
    s->goal_slider = s3w_slider_row(list, "Daily step goal", 1, 100, goal_thousands, "k steps");
    lv_obj_add_event_cb(s->goal_slider, goal_released, LV_EVENT_RELEASED, s);

    lv_obj_t *stats = s3w_card_create(list);
    lv_obj_set_width(stats, LV_PCT(100));
    lv_obj_set_flex_flow(stats, LV_FLEX_FLOW_COLUMN);
    stat_value(stats, "Distance", &s->distance);
    stat_value(stats, "Calories", &s->calories);
    stat_value(stats, "Active time", &s->active);
    stat_value(stats, "Cadence", &s->cadence);

    lv_obj_t *reset = s3w_button_create(list, S3W_BUTTON_SECONDARY, "Reset today");
    lv_obj_add_event_cb(reset, reset_clicked, LV_EVENT_CLICKED, s);
    refresh(s);
    ui_screen_timer_create(screen, timer, 5000, s);
}

void activity_apps_init(void)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;
    ui_nav_register(&s_activity_screen);
}

static const screen_def_t s_activity_screen = {
    .id = "activity",
    .on_create = create,
    .state_size = sizeof(activity_screen_state_t),
};
