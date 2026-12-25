#pragma once

#include "esp_err.h"
#include "weather_state.h"

esp_err_t svc_weather_start(void);
void svc_weather_get(weather_t *out);
