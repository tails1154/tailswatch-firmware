// Orbit: a high-contrast AMOLED face with a thin seconds orbit and three
// glanceable complication slots around the time.
#include "ui_theme.h"
#include "wf_priv.h"

#define ORBIT_D 344

typedef struct {
    lv_obj_t *orbit;
    lv_obj_t *time;
    lv_obj_t *date;
    lv_obj_t *seconds;
} orbit_t;

static const wf_slot_def_t SLOTS[] = {
    {.id = "steps", .x = 84, .y = 398, .style = WF_SLOT_CIRCLE, .def = WF_COMP_STEPS},
    {.id = "battery", .x = 326, .y = 398, .style = WF_SLOT_CIRCLE, .def = WF_COMP_BATTERY},
    {.id = "weather", .x = WF_CENTER_X, .y = 468, .style = WF_SLOT_LINE, .def = WF_COMP_WEATHER},
};

static lv_obj_t *orbit_ring(lv_obj_t *root, bool aod, lv_color_t accent)
{
    lv_obj_t *ring = lv_arc_create(root);
    lv_obj_remove_style_all(ring);
    lv_obj_remove_flag(ring, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(ring, ORBIT_D, ORBIT_D);
    lv_obj_center(ring);
    lv_arc_set_rotation(ring, 270);
    lv_arc_set_bg_angles(ring, 0, 360);
    lv_arc_set_range(ring, 0, 60);
    lv_obj_set_style_arc_width(ring, aod ? 2 : 5, LV_PART_MAIN);
    lv_obj_set_style_arc_width(ring, aod ? 2 : 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(ring, accent, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(ring, aod ? LV_OPA_20 : LV_OPA_30, LV_PART_MAIN);
    lv_obj_set_style_arc_color(ring, accent, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(ring, true, LV_PART_INDICATOR);
    lv_obj_set_style_opa(ring, aod ? LV_OPA_60 : LV_OPA_COVER, 0);
    return ring;
}

static void create(wf_face_t *f, lv_obj_t *root)
{
    orbit_t *st = wf_face_state(f);
    const bool aod = wf_face_aod(f);
    const lv_color_t accent = wf_face_accent_or(f, ui_color(UI_COLOR_STAND));
    st->orbit = orbit_ring(root, aod, accent);

    st->date = wf_label(root, aod ? UI_FONT_CAPTION : UI_FONT_BODY,
                        aod ? UI_COLOR_TEXT_DIM : UI_COLOR_TEXT_DIM);
    lv_obj_align(st->date, LV_ALIGN_CENTER, 0, aod ? 52 : -92);

    st->time = wf_label(root, ui_font_tabular(aod ? UI_FONT_DISPLAY_LIGHT : UI_FONT_DISPLAY_BOLD),
                        aod ? UI_COLOR_TEXT_DIM : UI_COLOR_TEXT);
    lv_obj_align(st->time, LV_ALIGN_CENTER, 0, aod ? -20 : -24);
    if (!aod) {
        lv_obj_set_style_text_color(st->time, accent, 0);
    }

    st->seconds = wf_label(root, UI_FONT_CAPTION, UI_COLOR_TEXT_DIM);
    lv_obj_align(st->seconds, LV_ALIGN_CENTER, 0, 58);
    if (aod) {
        lv_obj_add_flag(st->seconds, LV_OBJ_FLAG_HIDDEN);
    }
}

static void update(wf_face_t *f, uint32_t changed)
{
    if (!(changed & (WF_DATA_TIME | WF_DATA_SECOND))) {
        return;
    }
    orbit_t *st = wf_face_state(f);
    const wf_ctx_t *ctx = wf_face_ctx(f);
    char buf[32];
    if (!ctx->time_valid) {
        lv_label_set_text_static(st->time, "--:--");
        lv_label_set_text_static(st->date, "TIME NOT SET");
        lv_label_set_text_static(st->seconds, "");
        lv_arc_set_value(st->orbit, 0);
        return;
    }
    ui_clock_format(buf, sizeof buf);
    lv_label_set_text(st->time, buf);
    wf_date_upper(ctx, "EEE  d MMM", buf, sizeof buf);
    lv_label_set_text(st->date, buf);
    snprintf(buf, sizeof buf, "%02d  SEC", ctx->tm.tm_sec);
    lv_label_set_text(st->seconds, buf);
    lv_arc_set_value(st->orbit, ctx->tm.tm_sec);
}

const wf_face_def_t wf_face_orbit = {
    .id = "orbit",
    .name = "Orbit",
    .flags = WF_FACE_SECONDS | WF_FACE_COLOR,
    .slots = SLOTS,
    .slot_count = sizeof SLOTS / sizeof SLOTS[0],
    .state_size = sizeof(orbit_t),
    .create = create,
    .update = update,
};
