#include "mkds_protocol.h"

#include <string.h>

static uint16_t read16le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static bool has_address_suffix(const uint8_t *address, uint8_t suffix)
{
    return address[0] == 0x03 && address[1] == 0x09 && address[2] == 0xbf &&
           address[3] == 0x00 && address[4] == 0x00 && address[5] == suffix;
}

bool mkds_parse_beacon(const uint8_t *frame, size_t length, mkds_beacon_t *out)
{
    if (!frame || !out || length < 36 || (frame[0] & 0xfc) != 0x80)
        return false;

    memset(out, 0, sizeof(*out));
    memcpy(out->source, frame + 10, sizeof(out->source));
    memcpy(out->bssid, frame + 16, sizeof(out->bssid));

    size_t offset = 36; /* 24-byte MAC header + 12-byte beacon fixed fields. */
    while (offset + 2 <= length) {
        const uint8_t id = frame[offset];
        const size_t ie_length = frame[offset + 1];
        offset += 2;
        if (ie_length > length - offset)
            return false;

        /* Vendor IE: OUI followed by Nintendo's local-WiFi payload. */
        if (id == 0xdd && ie_length >= 3 &&
            frame[offset] == MKDS_NINTENDO_OUI_0 &&
            frame[offset + 1] == MKDS_NINTENDO_OUI_1 &&
            frame[offset + 2] == MKDS_NINTENDO_OUI_2) {
            const size_t payload_length = ie_length - 3;
            const uint8_t *payload = frame + offset + 3;
            /* Published dissector layout needs bytes through type at +16. */
            if (payload_length >= 17) {
                out->game_id = read32be(payload + 9);
                out->stream_id = read16le(payload + 13);
                out->advertisement_length = payload[15];
                out->advertisement_type = payload[16];
                out->mario_kart = out->game_id == MKDS_MARIO_KART_GAME_ID;
                return true;
            }
        }
        offset += ie_length;
    }
    return false;
}

mkds_frame_kind_t mkds_classify_frame(const uint8_t *frame, size_t length,
                                      mkds_frame_info_t *out)
{
    if (!frame || length < 24)
        return MKDS_FRAME_OTHER;

    mkds_frame_info_t info = {0};
    const uint16_t control = read16le(frame);
    /*
     * Nintendo's local-WiFi frames use the low frame-control flag bits to
     * distinguish Data+CF-Poll (0x22) from Data+CF-Ack (0x21).  Keep the
     * complete low byte instead of applying the usual 802.11 subtype mask.
     */
    const uint8_t subtype = (uint8_t)(control & 0xff);
    info.sequence = (uint16_t)(read16le(frame + 22) >> 4);
    memcpy(info.destination, frame + 4, 6);
    memcpy(info.source, frame + 10, 6);
    memcpy(info.bssid, frame + 16, 6);
    info.payload_offset = 24;

    if (has_address_suffix(info.destination, 0x00) && subtype == 0x22)
        info.kind = MKDS_FRAME_MASTER_TO_SLAVE;
    else if (has_address_suffix(info.destination, 0x03) && subtype == 0x21)
        info.kind = MKDS_FRAME_MASTER_ACK;
    else if (has_address_suffix(info.bssid, 0x10) && subtype == 0x21)
        info.kind = MKDS_FRAME_SLAVE_TO_MASTER;
    else if (has_address_suffix(info.bssid, 0x10) && subtype == 0x25)
        info.kind = MKDS_FRAME_SLAVE_TO_MASTER;
    else
        info.kind = MKDS_FRAME_OTHER;

    if (out)
        *out = info;
    return info.kind;
}

const char *mkds_frame_kind_name(mkds_frame_kind_t kind)
{
    switch (kind) {
    case MKDS_FRAME_MASTER_TO_SLAVE: return "master->slave";
    case MKDS_FRAME_MASTER_ACK: return "master-ack";
    case MKDS_FRAME_SLAVE_TO_MASTER: return "slave->master";
    default: return "other";
    }
}
