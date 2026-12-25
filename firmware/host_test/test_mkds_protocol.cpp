#include <cstring>

#include <gtest/gtest.h>

extern "C" {
#include "../mkds-bot/main/mkds_protocol.h"
}

TEST(MkdsProtocol, ParsesNintendoMarioKartBeacon)
{
    uint8_t frame[24 + 12 + 2 + 3 + 20] = {};
    frame[0] = 0x80;
    frame[10] = 0x00;
    frame[11] = 0x09;
    frame[12] = 0xbf;
    frame[16] = 0x00;
    frame[17] = 0x09;
    frame[18] = 0xbf;
    const size_t ie = 36;
    frame[ie] = 0xdd;
    frame[ie + 1] = 23;
    frame[ie + 2] = 0x00;
    frame[ie + 3] = 0x09;
    frame[ie + 4] = 0xbf;
    uint8_t *payload = frame + ie + 5;
    payload[9] = 0x25;
    payload[10] = 0x00;
    payload[11] = 0x00;
    payload[12] = 0x00;
    payload[13] = 0x34;
    payload[14] = 0x12;
    payload[15] = 0x20;
    payload[16] = 0x01;

    mkds_beacon_t parsed;
    ASSERT_TRUE(mkds_parse_beacon(frame, sizeof(frame), &parsed));
    EXPECT_EQ(parsed.game_id, MKDS_MARIO_KART_GAME_ID);
    EXPECT_EQ(parsed.stream_id, 0x1234);
    EXPECT_EQ(parsed.advertisement_length, 0x20);
    EXPECT_EQ(parsed.advertisement_type, 0x01);
    EXPECT_TRUE(parsed.mario_kart);
}

TEST(MkdsProtocol, ClassifiesMasterAndSlaveFrames)
{
    uint8_t frame[32] = {};
    frame[22] = 0x70;
    frame[23] = 0x00;
    frame[0] = 0x22; /* Data + CF-Poll. */
    frame[4] = 0x03;
    frame[5] = 0x09;
    frame[6] = 0xbf;
    frame[7] = 0x00;
    frame[8] = 0x00;
    frame[9] = 0x00;
    mkds_frame_info_t info;
    EXPECT_EQ(mkds_classify_frame(frame, sizeof(frame), &info),
              MKDS_FRAME_MASTER_TO_SLAVE);
    EXPECT_EQ(info.sequence, 7);

    frame[0] = 0x21; /* Data + CF-Ack. */
    frame[16] = 0x03;
    frame[17] = 0x09;
    frame[18] = 0xbf;
    frame[19] = 0x00;
    frame[20] = 0x00;
    frame[21] = 0x10;
    EXPECT_EQ(mkds_classify_frame(frame, sizeof(frame), &info),
              MKDS_FRAME_SLAVE_TO_MASTER);
}
