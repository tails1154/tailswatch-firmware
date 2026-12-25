#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool valid;
    char location[64];
    int32_t temp_dc;
    int32_t feels_dc;
    uint32_t condition;
    uint32_t humidity_pct;
    uint32_t wind_kmh;
    bool is_day;
    int64_t fetched_ms;
} weather_t;
