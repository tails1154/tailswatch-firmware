#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SVC_NEARBY_MAX_PEERS 8
#define SVC_NEARBY_MAX_NAME 64
#define SVC_NEARBY_MAX_PATH 192

typedef struct {
    char id[65];
    char name[SVC_NEARBY_MAX_NAME];
    char host[64];
    uint16_t port;
} svc_nearby_peer_t;

typedef struct {
    bool bridge_seen;
    bool connected;
    bool receiving;
    bool sending;
    char bridge_name[SVC_NEARBY_MAX_NAME];
    char pending_name[SVC_NEARBY_MAX_NAME];
    uint64_t pending_size;
    uint8_t peer_count;
    svc_nearby_peer_t peers[SVC_NEARBY_MAX_PEERS];
    uint32_t received_files;
    uint32_t sent_files;
    char last_error[96];
} svc_nearby_status_t;

/** Start the Wi-Fi discovery/transfer worker. Safe to call once during boot. */
esp_err_t svc_nearby_start(void);

/** Snapshot state; never blocks on the network. */
void svc_nearby_get(svc_nearby_status_t *out);

/** Accept or decline the currently displayed incoming offer. */
esp_err_t svc_nearby_offer_reply(bool accept);

/** Send a file from /flash/Nearby or /sd/Nearby to a listed Luma peer. */
esp_err_t svc_nearby_send_file(const char *path, const char *peer_id);

#ifdef __cplusplus
}
#endif
