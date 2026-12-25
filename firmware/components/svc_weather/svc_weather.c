#include <string.h>

#include "envelope.pb.h"
#include "svc_link.h"
#include "svc_weather.h"

static weather_t s_weather;

static void on_weather(void *ctx, const s3w_v1_Envelope *req)
{
    (void)ctx;
    if (req->id != 0) {
        svc_link_reply_status(req, s3w_v1_StatusCode_STATUS_OK, NULL);
    }
    const s3w_v1_WeatherUpdate *w = &req->body.weather;
    weather_t next = {0};
    next.valid = true;
    next.temp_dc = w->current.temp_dc;
    next.feels_dc = w->current.feels_dc;
    next.condition = w->current.condition;
    next.humidity_pct = w->current.humidity_pct;
    next.wind_kmh = w->current.wind_kmh;
    next.is_day = w->current.is_day;
    next.fetched_ms = w->fetched_ms;
    snprintf(next.location, sizeof next.location, "%s", w->location);
    s_weather = next;
}

esp_err_t svc_weather_start(void)
{
    return svc_link_register(s3w_v1_Envelope_weather_tag, on_weather, NULL);
}

void svc_weather_get(weather_t *out)
{
    if (out) {
        *out = s_weather;
    }
}
