#pragma once

#include "esp_err.h"
#include "esp_event.h"
#include "weather_state.h"

ESP_EVENT_DECLARE_BASE(SVC_WEATHER_EVENT);

enum {
    SVC_WEATHER_EVT_UPDATED,
};

esp_err_t svc_weather_start(void);
esp_err_t svc_weather_refresh(void);
void svc_weather_get(weather_t *out);
