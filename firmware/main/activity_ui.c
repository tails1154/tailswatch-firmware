// Activity UI glue (P5-01). svc_activity's step events arrive on the UI task (s3w_ui_subscribe).
#include "activity_ui.h"

#include "esp_event.h"
#include "s3w_event.h"
#include "svc_audio.h"
#include "svc_activity.h"
#include "ui_overlay.h"
#include "wf_engine.h"

static void set(uint32_t steps, uint32_t goal)
{
    wf_data_t *d = wf_data_edit();
    if (d->steps == (int32_t)steps && d->steps_goal == (int32_t)goal) {
        return;
    }
    d->steps = (int32_t)steps;
    d->steps_goal = (int32_t)goal;
    wf_data_changed(WF_DATA_STEPS);
}

// UI task.
static void on_steps(void *ctx, esp_event_base_t base, int32_t id, const void *data, size_t len)
{
    (void)ctx;
    (void)base;
    (void)id;
    if (len >= sizeof(svc_activity_evt_steps_t)) {
        const svc_activity_evt_steps_t *e = data;
        set(e->steps, e->step_goal);
    }
}

// svc_activity emits this once when today's stored total crosses the configured
// goal. The activity-day flag makes the chime one-shot for the local day.
static void on_goal(void *ctx, esp_event_base_t base, int32_t id, const void *data, size_t len)
{
    (void)ctx;
    (void)base;
    (void)id;
    if (len < sizeof(svc_activity_evt_goal_t) ||
        ((const svc_activity_evt_goal_t *)data)->goal != SVC_ACTIVITY_GOAL_STEPS) {
        return;
    }
    (void)svc_audio_play(SND_SUCCESS);
    ui_toast_show("Step goal reached!", 3000);
}

void activity_ui_start(void)
{
    s3w_ui_subscribe(SVC_ACTIVITY_EVENT, SVC_ACTIVITY_EVT_STEPS, on_steps, NULL, NULL);
    s3w_ui_subscribe(SVC_ACTIVITY_EVENT, SVC_ACTIVITY_EVT_GOAL, on_goal, NULL, NULL);
    svc_activity_state_t st;
    svc_activity_get(&st); // restored totals, before the first batch
    set(st.today.steps, st.today.step_goal);
}
