#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MKDS_NINTENDO_OUI_0 0x00
#define MKDS_NINTENDO_OUI_1 0x09
#define MKDS_NINTENDO_OUI_2 0xbf

/* The game identifier reported by published NDS local-WiFi dissector data. */
#define MKDS_MARIO_KART_GAME_ID 0x25000000u

typedef struct {
    uint8_t source[6];
    uint8_t bssid[6];
    uint32_t game_id;
    uint16_t stream_id;
    uint8_t advertisement_length;
    uint8_t advertisement_type;
    bool mario_kart;
} mkds_beacon_t;

typedef enum {
    MKDS_FRAME_OTHER = 0,
    MKDS_FRAME_MASTER_TO_SLAVE,
    MKDS_FRAME_MASTER_ACK,
    MKDS_FRAME_SLAVE_TO_MASTER,
} mkds_frame_kind_t;

typedef struct {
    mkds_frame_kind_t kind;
    uint16_t sequence;
    uint8_t source[6];
    uint8_t destination[6];
    uint8_t bssid[6];
    size_t payload_offset;
} mkds_frame_info_t;

bool mkds_parse_beacon(const uint8_t *frame, size_t length, mkds_beacon_t *out);
mkds_frame_kind_t mkds_classify_frame(const uint8_t *frame, size_t length,
                                      mkds_frame_info_t *out);
const char *mkds_frame_kind_name(mkds_frame_kind_t kind);
