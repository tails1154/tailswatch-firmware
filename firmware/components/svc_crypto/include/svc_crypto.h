#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define SVC_CRYPTO_COIN_COUNT 3

typedef struct {
    char symbol[5];
    int64_t price_usd_micro;
    int32_t change_bp;
    bool valid;
} svc_crypto_coin_t;

typedef struct {
    bool valid;
    bool refreshing;
    int64_t fetched_ms;
    svc_crypto_coin_t coin[SVC_CRYPTO_COIN_COUNT];
} svc_crypto_state_t;

esp_err_t svc_crypto_start(void);
esp_err_t svc_crypto_refresh(void);
void svc_crypto_get(svc_crypto_state_t *out);
