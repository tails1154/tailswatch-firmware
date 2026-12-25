// DS Download Play framing follows GBATEK. The two-stage distribution
// sequence is cross-checked against FIX94's MIT-licensed Wii DS ROM Sender.
#include "download_play.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"

static const char *DLP_TAG = "dlp";

// Beacon advertises 0x1FE-byte MP packets: six command bytes leave 0x1F8
// (504) bytes of ARM data. The client derives its expected packet count from
// this value. Sending 490 bytes caused it to boot with a truncated program.
#define CHUNK 504
#define GAME_ID 0x00400120u
#define FRAME_CAPACITY 600
#define GAME_CHUNK_MIN_US 12000u
#define GAME_CHUNK_REPLIES 2u
#define GAME_CREDIT_CAPACITY 4608u

static dlp_assets_t assets;
static dlp_transmit_fn transmit_frame;
static dlp_ready_fn transmit_ready;
static uint8_t host[6], client[6];
static uint16_t stream_id, sequence, packet;
static uint8_t name_mask, port_sequence;
static dlp_state_t state;
static uint64_t last_beacon, last_command, state_since, last_reply;
static uint32_t position;
static uint16_t station_blocks;
// Download Station stage, paced like FIX94's sender: got_reply is set by the
// MP reply that answers our latest CMD, and a send only counts once the
// client has answered it. The same variables serve the menu and the game.
static bool got_reply, menu_sent, menu_end, game_pre;
static unsigned menu_phase, menu_idle, sends_ok, reply_logs, length_bursts;
static unsigned program_reply_logs, program_attempts, program_filter_logs;
static uint64_t phase_since;
static uint64_t game_chunk_first_send;
static unsigned game_advance_deferrals, game_send_rejections;
typedef struct {
    uint32_t tx_us, rx_us;
    uint16_t chunk, credited_command, radio_command, reply_sequence;
} game_credit_t;
static game_credit_t game_credits[GAME_CREDIT_CAPACITY];
static unsigned game_credit_count, game_credit_overflow, game_replies_coalesced;
static unsigned game_unmatched_replies;
static uint32_t game_last_tx_us, game_rx_us;
static uint16_t game_last_command, game_radio_command, game_reply_sequence;
static bool game_reply_recorded;
// Set to 1 to log the client's distinct replies during the station stage.
#ifndef DLP_TRACE_REPLIES
#define DLP_TRACE_REPLIES 0
#endif
static bool associated;
static uint8_t tail_replies[32][16], tail_lengths[32];
static unsigned tail_write, tail_count;
static uint8_t snippets[10][136];
static const uint8_t command_mac[6] = {3, 9, 0xBF, 0, 0, 0};
static const uint8_t ack_mac[6] = {3, 9, 0xBF, 0, 0, 3};

static uint16_t get16(const uint8_t *p) { return p[0] | ((uint16_t)p[1] << 8); }
static uint32_t get32(const uint8_t *p)
{
    return get16(p) | ((uint32_t)get16(p + 2) << 16);
}
static void put16(uint8_t *p, uint16_t value) { p[0] = value; p[1] = value >> 8; }
static void put32(uint8_t *p, uint32_t value)
{
    put16(p, value); put16(p + 2, value >> 16);
}
static bool range(size_t length, uint32_t offset, uint32_t count)
{
    return offset <= length && count <= length - offset;
}
static void change_state(dlp_state_t next, uint64_t now)
{
    if (next == DLP_GAME_DATA) {
        game_chunk_first_send = 0;
        game_advance_deferrals = game_send_rejections = 0;
        game_credit_count = game_credit_overflow = game_replies_coalesced = 0;
        game_unmatched_replies = 0;
        game_reply_recorded = false;
    }
    state = next;
    state_since = now;
}
static void record_game_credit(void)
{
    if (game_credit_count == GAME_CREDIT_CAPACITY) {
        ++game_credit_overflow;
        return;
    }
    game_credits[game_credit_count++] = (game_credit_t){
        .tx_us = game_last_tx_us,
        .rx_us = game_reply_recorded ? game_rx_us : 0,
        .chunk = game_pre ? 0xfffe : menu_end ? 0xffff : packet,
        .credited_command = game_last_command,
        .radio_command = game_reply_recorded ? game_radio_command : 0xffff,
        .reply_sequence = game_reply_recorded ? game_reply_sequence : 0xffff,
    };
}

static void dump_game_credits(void)
{
    ESP_LOGI(DLP_TAG, "game reply credits: count=%u overflow=%u coalesced=%u unmatched=%u",
             game_credit_count, game_credit_overflow, game_replies_coalesced,
             game_unmatched_replies);
    puts("# credit,tx_us,rx_us,chunk,credited_command,radio_command,ds_sequence");
    for (unsigned i = 0; i < game_credit_count; ++i) {
        const game_credit_t *entry = &game_credits[i];
        printf("credit,%" PRIu32 ",%" PRIu32 ",%u,%u,%u,%u\n",
               entry->tx_us, entry->rx_us, (unsigned)entry->chunk,
               (unsigned)entry->credited_command, (unsigned)entry->radio_command,
               (unsigned)entry->reply_sequence);
    }
    puts("# end game reply credits");
}
static uint16_t new_sequence(void)
{
    uint16_t result = sequence;
    sequence = (sequence + 2) & 0xFFF;
    return result;
}
static void ieee_header(uint8_t *out, uint16_t control, const uint8_t to[6],
                        const uint8_t from[6], const uint8_t bssid[6], uint16_t seq)
{
    memset(out, 0, 24);
    put16(out, control);
    memcpy(out + 4, to, 6);
    memcpy(out + 10, from, 6);
    memcpy(out + 16, bssid, 6);
    put16(out + 22, seq << 4);
}
size_t dlp_command_ack(uint8_t *out, size_t capacity, const uint8_t mac[6],
                       const uint8_t peer[6], uint16_t command_sequence)
{
    if (capacity < 28) return 0;
    ieee_header(out, 0x0218, ack_mac, mac, mac, (command_sequence + 1) & 0xFFF);
    put16(out + 24, 0);
    put16(out + 26, 0);
    (void)peer;
    return 28;
}
static void utf16(uint8_t *destination, const char *text, size_t capacity)
{
    for (size_t i = 0; i < capacity && text[i]; ++i)
        put16(destination + i * 2, (uint8_t)text[i]);
}
static void build_snippets(void)
{
    uint8_t advertisement[9 * 98] = {0};
    memcpy(advertisement, assets.palette, 32);
    memcpy(advertisement + 32, assets.icon, 512);
    advertisement[0x221] = 9;
    utf16(advertisement + 0x222, "DSPlayGBA", 10);
    advertisement[0x236] = 2;
    utf16(advertisement + 0x238, "HaxxStation", 48);
    utf16(advertisement + 0x298, "Selected DS homebrew", 96);
    for (unsigned i = 0; i < 10; ++i) {
        uint8_t *p = snippets[i];
        memset(p, 0, 136);
        memcpy(p, "\x00\x09\xBF\x00", 4);
        put16(p + 4, 10);
        put32(p + 8, 0x00400001);
        put32(p + 12, GAME_ID);
        put16(p + 16, stream_id);
        p[18] = 0x70;
        p[19] = 0x0B;
        put16(p + 20, 0x1FE);
        put16(p + 22, 8);
        put32(p + 24, GAME_ID);
        p[28] = i == 9 ? 2 : 0;
        p[30] = 1;
        p[31] = i;
        p[34] = i == 9 ? 0 : i;
        p[35] = i == 9 ? 0 : 9;
        put16(p + 36, i == 9 ? 1 : i == 8 ? 72 : 98);
        if (i < 9) memcpy(p + 38, advertisement + i * 98, 98);
        uint32_t sum = 0;
        for (unsigned offset = 34; offset < 136; offset += 2)
            sum += get16(p + offset);
        put16(p + 32, (uint16_t)~(sum + (sum >> 16)));
    }
}
static void beacon(uint64_t now)
{
    static const uint8_t broadcast[6] = {255, 255, 255, 255, 255, 255};
    uint8_t frame[200] = {0};
    ieee_header(frame, 0x0080, broadcast, host, host, new_sequence());
    memcpy(frame + 24, &now, 8);
    put16(frame + 32, 200);
    put16(frame + 34, 0x21);
    const uint8_t tags[] = {1, 2, 0x82, 0x84, 3, 1, 1, 5, 5, 0, 2, 0, 0, 0, 0xDD, 136};
    memcpy(frame + 36, tags, sizeof(tags));
    unsigned index = (unsigned)(now / 200000) % 10;
    uint8_t *info = frame + 36 + sizeof(tags);
    memcpy(info, snippets[index], 136);
    put16(info + 6, (uint16_t)(0u - (uint32_t)(now / 64)));
    transmit_frame(frame, 36 + sizeof(tags) + 136);
}
static bool command(uint8_t flags, uint8_t halfwords, const uint8_t *data, size_t length)
{
    uint8_t frame[FRAME_CAPACITY];
    if (length > sizeof(frame) - 30) return false;
    ieee_header(frame, 0x0228, command_mac, host, host, new_sequence());
    // Reserve the MP reply exchange in the IEEE Duration field. The previous
    // sender left this at zero, unlike the DS host CMD frame.
    put16(frame + 2, 512);
    put16(frame + 24, 0x0106);
    put16(frame + 26, 2);
    frame[28] = halfwords;
    frame[29] = flags;
    memcpy(frame + 30, data, length);
    return transmit_frame(frame, length + 30);
}
static void simple_command(uint8_t type)
{
    // Working DS sender capture: 38-byte NameRequest, size=3 halfwords,
    // five reserved bytes and a two-byte slave footer.
    uint8_t data[8] = {type, 0, 0, 0, 0, 0, 2, 0};
    command(0x11, 3, data, sizeof(data));
}
static void station_idle(void)
{
    static const uint8_t data[8] = {0, 0, 0x48, 0, 2, 0, 2, 0};
    command(0x11, 3, data, sizeof(data));
}
static void signature(void)
{
    // The working sender transmits 266 bytes here: 24 IEEE + 6 MP header +
    // 236 command bytes. The five reserved bytes after the RSA block matter
    // for the Download Play client's boot metadata layout.
    uint8_t data[236] = {0};
    const uint8_t *s = assets.station;
    data[0] = 3;
    uint8_t *p = data + 1;
    put32(p, get32(s + 0x24));
    put32(p + 4, get32(s + 0x34));
    put32(p + 12, 0x027FFE00);
    put32(p + 16, 0x027FFE00);
    put32(p + 20, 0x160);
    put32(p + 28, get32(s + 0x28));
    put32(p + 32, get32(s + 0x28));
    put32(p + 36, get32(s + 0x2C));
    put32(p + 44, 0x022C0000);
    put32(p + 48, get32(s + 0x38));
    put32(p + 52, get32(s + 0x3C));
    put32(p + 56, 1);
    memcpy(p + 60, s + get32(s + 0x80), 136);
    data[233] = port_sequence++;
    put16(data + 234, 2);
    command(0x11, 0x75, data, sizeof(data));
}
static uint16_t blocks(uint32_t length) { return (length + CHUNK - 1) / CHUNK; }

// A short final block repeats the previous block and overwrites its prefix.
// This is the fixed-size block arrangement used by the Wii host.
static void program_block(uint16_t number)
{
    uint8_t data[CHUNK + 8] = {4, 0, 0};
    put16(data + 3, number);
    if ((program_attempts++ % 10u) == 0)
        ESP_LOGI(DLP_TAG, "program tx block=%u/%u attempt=%u", number, station_blocks,
                 program_attempts);
    if (!number) {
        memcpy(data + 5, assets.station, 0x160);
        data[5 + 0x160] = port_sequence++;
        put16(data + 6 + 0x160, 2);
        command(0x11, 0xB3, data, 8 + 0x160);
        return;
    }
    uint32_t arm9_length = get32(assets.station + 0x2C);
    uint32_t arm7_length = get32(assets.station + 0x3C);
    uint16_t arm9_blocks = blocks(arm9_length);
    uint32_t start = get32(assets.station + 0x20);
    uint32_t length = arm9_length;
    unsigned block = number - 1;
    if (block >= arm9_blocks) {
        block -= arm9_blocks;
        start = get32(assets.station + 0x30);
        length = arm7_length;
    }
    if (block >= blocks(length)) return;
    uint32_t offset = block * CHUNK;
    if (length - offset < CHUNK && block) {
        memcpy(data + 5, assets.station + start + offset - CHUNK, CHUNK);
        memcpy(data + 5, assets.station + start + offset, length - offset);
    } else {
        size_t count = length - offset < CHUNK ? length - offset : CHUNK;
        memcpy(data + 5, assets.station + start + offset, count);
    }
    data[5 + CHUNK] = port_sequence++;
    put16(data + 6 + CHUNK, 2);
    command(0x11, 0xFF, data, sizeof(data));
}
// Every Download Station port message below follows the working flashcart
// capture: [halfwords][0x10|port][payload][sequence u16 LE][bitmap 02 00],
// with the port-1 idle message (03 11 00 00 48 00 02 00 02 00) in the same
// CMD frame. Sequence numbers count per port from 1; the client ignores a
// message whose sequence it has already seen.
static const uint8_t idle_port[10] = {3, 0x11, 0, 0, 0x48, 0, 2, 0, 2, 0};
static void station_length(size_t length, bool game)
{
    // Port 13 carries the menu length (sequence 1), then the game length
    // (sequence 2).
    uint8_t data[18];
    memcpy(data, idle_port + 2, 8);
    data[8] = 2;
    data[9] = 0x1d;
    put32(data + 10, length);
    put16(data + 14, game ? 2 : 1);
    put16(data + 16, 2);
    command(0x11, 3, data, sizeof(data));
}
static bool station_chunk(bool game)
{
    // Menu: port 14, 30-byte packets. Game: port 15, 126-byte packets, led by
    // FIX94's 0xFFFE packet of 30 zero bytes. Both end with an empty packet
    // numbered 0xFFFF.
    const uint8_t *source = game ? assets.game : assets.menu;
    size_t total = game ? assets.game_length : assets.menu_length;
    size_t step = game ? 126 : 30;
    uint8_t port = game ? 0x1f : 0x1e;
    uint16_t number, sequence_number;
    size_t count;
    bool zeros = false;
    if (game && game_pre) {
        number = 0xFFFE;
        count = 30;
        zeros = true;
        sequence_number = 1;
    } else {
        number = menu_end ? 0xFFFF : packet;
        count = menu_end || position >= total ? 0 : total - position;
        if (count > step) count = step;
        sequence_number = packet + (game ? 2 : 1);
    }
    uint8_t data[8 + 2 + 2 + 126 + 4 + 10] = {0};
    uint8_t *part = data;
    bool lead_idle = !zeros && !menu_end && packet < 16;
    if (lead_idle) {
        memcpy(data, idle_port + 2, 8);
        part += 8;
        part[0] = count / 2 + 1;
        part[1] = port;
        part += 2;
    }
    put16(part, number);
    if (count && !zeros) memcpy(part + 2, source + position, count);
    put16(part + 2 + count, sequence_number);
    put16(part + 4 + count, 2);
    if (lead_idle) {
        return command(0x11, 3, data, 8 + 2 + count + 6);
    }
    memcpy(part + 6 + count, idle_port, sizeof(idle_port));
    return command(port, count / 2 + 1, data, count + 6 + sizeof(idle_port));
}
bool dlp_init(const dlp_assets_t *input, const uint8_t mac[6], uint16_t stream,
              dlp_transmit_fn callback, dlp_ready_fn ready)
{
    if (!input || !callback || !ready || !mac || !input->station || !input->menu ||
        !input->game || !input->icon || !input->palette || input->station_length < 0x160 ||
        !range(input->station_length, get32(input->station + 0x80), 136) ||
        !range(input->station_length, get32(input->station + 0x20), get32(input->station + 0x2C)) ||
        !range(input->station_length, get32(input->station + 0x30), get32(input->station + 0x3C)) ||
        !input->menu_length || !input->game_length ||
        (input->menu_length & 1) || (input->game_length & 1)) return false;
    assets = *input;
    memcpy(host, mac, 6);
    stream_id = stream;
    transmit_frame = callback;
    transmit_ready = ready;
    state = DLP_WAITING;
    associated = false;
    sequence = packet = name_mask = port_sequence = 0;
    position = 0;
    last_beacon = last_command = last_reply = state_since = 0;
    station_blocks = blocks(get32(assets.station + 0x2C)) + blocks(get32(assets.station + 0x3C));
    build_snippets();
    return true;
}
void dlp_associate(const uint8_t peer[6], uint64_t now)
{
    memcpy(client, peer, 6);
    associated = true;
    name_mask = 0;
    packet = 0;
    position = 0;
    tail_write = tail_count = 0;
    program_reply_logs = 0;
    program_attempts = 0;
    program_filter_logs = 0;
    last_reply = now;
    change_state(DLP_USERNAME, now);
}
void dlp_disconnect(const uint8_t peer[6], uint64_t now)
{
    if (memcmp(peer, client, 6)) return;
    const bool dump_credits = state == DLP_GAME_DATA || state == DLP_COMPLETE;
    if (dump_credits) {
        ESP_LOGI(DLP_TAG, "game chunk guard: position=%u deferred_ticks=%u rejected_sends=%u",
                 (unsigned)position, game_advance_deferrals, game_send_rejections);
    }
    if (state == DLP_GAME_DATA && position + 2048 >= assets.game_length) {
        ESP_LOGI(DLP_TAG, "game tail at disconnect: position=%u/%u packet=%u sends_ok=%u end=%u got_reply=%u frames=%u",
                 (unsigned)position, (unsigned)assets.game_length, (unsigned)packet,
                 sends_ok, menu_end, got_reply, tail_count);
        for (unsigned i = 0; i < tail_count; ++i) {
            unsigned slot = (tail_write + 32 - tail_count + i) % 32;
            char hex[sizeof(tail_replies[0]) * 2 + 1];
            static const char digits[] = "0123456789abcdef";
            for (unsigned j = 0; j < tail_lengths[slot]; ++j) {
                hex[j * 2] = digits[tail_replies[slot][j] >> 4];
                hex[j * 2 + 1] = digits[tail_replies[slot][j] & 15];
            }
            hex[tail_lengths[slot] * 2] = 0;
            ESP_LOGI(DLP_TAG, "game tail reply %u: %s", i, hex);
        }
    }
    associated = false;
    if (state == DLP_BOOT) change_state(DLP_MENU_WAIT, now);
    else if (state != DLP_COMPLETE) change_state(DLP_WAITING, now);
    if (dump_credits) dump_game_credits();
}
void dlp_receive(const uint8_t *frame, size_t length, uint64_t now,
                 uint32_t radio_rx_us, uint16_t radio_command)
{
    // Keep this bounded: during PROGRAM the useful failure mode is often a
    // client frame rejected before the normal reply parser.  Log enough of
    // the 802.11 header to distinguish no RX, wrong source, control subtype,
    // and malformed payload without flooding the serial console.
    if (state == DLP_PROGRAM && program_filter_logs < 32 && frame && length >= 16) {
        uint16_t raw_control = get16(frame);
        ESP_LOGI(DLP_TAG,
                 "program prefilter len=%u raw_control=%04x masked=%04x src=%02x:%02x:%02x:%02x:%02x:%02x client=%02x:%02x:%02x:%02x:%02x:%02x assoc=%u radio_cmd=%u",
                 (unsigned)length, raw_control, raw_control & 0x03FC,
                 frame[10], frame[11], frame[12], frame[13], frame[14], frame[15],
                 client[0], client[1], client[2], client[3], client[4], client[5],
                 associated, radio_command);
        ++program_filter_logs;
    }
    if (length < 26 || memcmp(frame + 10, client, 6) || !associated) return;
    uint16_t control = get16(frame) & 0x03FC;
    if (control != 0x0118 && control != 0x0158) return;
    const uint8_t *reply = frame + 24;
    size_t reply_length = length - 24;
    unsigned port = reply[1] & 15;
    if (reply[0] * 2u + 2u > reply_length) return;
    if (state == DLP_PROGRAM && program_reply_logs < 24) {
        ESP_LOGI(DLP_TAG, "program raw reply port=%u type=%u len=%u bytes=%02x%02x%02x%02x%02x%02x%02x%02x",
                 port, reply[2], (unsigned)reply_length,
                 reply[0], reply[1], reply[2], reply[3], reply[4], reply[5],
                 reply[6], reply[7]);
        ++program_reply_logs;
    }
    if (state == DLP_GAME_DATA && position + 2048 >= assets.game_length) {
        unsigned slot = tail_write++ % 32;
        size_t shown = reply_length < sizeof(tail_replies[0])
            ? reply_length : sizeof(tail_replies[0]);
        memcpy(tail_replies[slot], reply, shown);
        tail_lengths[slot] = shown;
        if (tail_count < 32) ++tail_count;
    }
    last_reply = now;
    if (state == DLP_GAME_DATA) {
        if (!menu_sent || radio_command != game_last_command) {
            ++game_unmatched_replies;
        } else if (game_reply_recorded) {
            ++game_replies_coalesced;
        } else {
            game_rx_us = radio_rx_us;
            game_radio_command = radio_command;
            game_reply_sequence = get16(frame + 22) >> 4;
            game_reply_recorded = true;
        }
    }
    got_reply = true;
    bool menu_phase_state = state >= DLP_MENU_WAIT && state <= DLP_GAME_DATA;
    bool length_state = state == DLP_MENU_LENGTH || state == DLP_GAME_LENGTH;
    bool game_stage = state == DLP_GAME_LENGTH || state == DLP_GAME_DATA;
    if (DLP_TRACE_REPLIES && menu_phase_state && reply_logs < 48) {
        // Diagnostic: record what the Download Station client answers.
        static uint8_t previous[12];
        static size_t previous_length;
        size_t shown = reply_length < sizeof(previous) ? reply_length : sizeof(previous);
        if (shown != previous_length || memcmp(previous, reply, shown)) {
            memcpy(previous, reply, shown);
            previous_length = shown;
            ++reply_logs;
            char hex[sizeof(previous) * 2 + 1];
            for (size_t i = 0; i < shown; ++i) {
                static const char digits[] = "0123456789abcdef";
                hex[i * 2] = digits[reply[i] >> 4];
                hex[i * 2 + 1] = digits[reply[i] & 15];
            }
            hex[shown * 2] = 0;
            ESP_LOGI(DLP_TAG, "reply state=%d phase=%u packet=%u port=%u fc=%04x len=%u data=%s",
                     (int)state, menu_phase, (unsigned)packet, port, get16(frame),
                     (unsigned)reply_length, hex);
        }
    }
    if (length_state && (menu_phase == 0 || menu_phase == 2)) {
        // FIX94: 10 idle reply cycles before a length; after its ack, 60
        // before the menu data and 5 before the game data.
        if (++menu_idle >= (menu_phase ? (game_stage ? 5u : 60u) : 10u)) {
            if (menu_phase == 0) {
                menu_phase = 1;
                sends_ok = 0;
                menu_sent = false;
                phase_since = now;
            } else {
                position = packet = 0;
                sends_ok = 0;
                menu_sent = menu_end = false;
                game_pre = game_stage;
                change_state(game_stage ? DLP_GAME_DATA : DLP_MENU_DATA, now);
                ESP_LOGI(DLP_TAG, "%s data start after length ack", game_stage ? "game" : "menu");
            }
        }
    }
    if (port == 13 && reply_length >= 10) {
        if (!memcmp(reply + 2, "demomenu", 8)) {
            // The client repeats this request until its port-13 message is
            // acknowledged. FIX94 only starts the menu from the waiting
            // state; a restart resends identical sequence numbers, which the
            // client treats as duplicates. Restart only after a long stall.
            bool start = state != DLP_MENU_LENGTH && state != DLP_MENU_DATA &&
                         state != DLP_SELECTION;
            if (state == DLP_SELECTION && now - state_since > 5000000) start = true;
            if (start) {
                menu_phase = menu_idle = sends_ok = 0;
                menu_sent = menu_end = false;
                length_bursts = 0;
                change_state(DLP_MENU_LENGTH, now);
                phase_since = now;
                ESP_LOGI(DLP_TAG, "menu requested");
            }
        } else if (state == DLP_SELECTION && !memcmp(reply + 2, "rom0000d", 8)) {
            position = packet = 0;
            menu_phase = menu_idle = sends_ok = 0;
            menu_sent = menu_end = game_pre = false;
            length_bursts = 0;
            reply_logs = 0;
            change_state(DLP_GAME_LENGTH, now);
            phase_since = now;
            ESP_LOGI(DLP_TAG, "game selected (rom0000d): sending length %u",
                     (unsigned)assets.game_length);
        }
        return;
    }
    if ((state == DLP_MENU_LENGTH && port == 14) || (state == DLP_GAME_LENGTH && port == 15)) {
        if (menu_phase == 1) {
            ESP_LOGI(DLP_TAG, "%s length acknowledged on port %u after %u counted sends",
                     game_stage ? "game" : "menu", port, sends_ok);
            menu_phase = 2;
            menu_idle = 0;
        }
        return;
    }
    if (state == DLP_MENU_DATA || state == DLP_GAME_DATA) return;
    if (port != 1 || reply_length < 3) return;
    unsigned type = reply[2];
    if (state == DLP_USERNAME && type == 7 && reply_length >= 4 && reply[3] < 5) {
        name_mask |= 1 << reply[3];
        if (name_mask == 31) change_state(DLP_SIGNATURE, now);
    } else if (state == DLP_SIGNATURE && type == 8) {
        change_state(DLP_SIGNATURE_WAIT, now);
    } else if (state == DLP_PROGRAM && type == 9 && reply_length >= 7) {
        // Nintendo's port-1 reply carries received count followed by next wanted.
        ESP_LOGI(DLP_TAG, "program reply type=9 len=%u received=%u wanted=%u raw=%02x%02x%02x%02x%02x%02x%02x",
                 (unsigned)reply_length, get16(reply + 3), get16(reply + 5),
                 reply[0], reply[1], reply[2], reply[3], reply[4], reply[5], reply[6]);
        uint16_t wanted = get16(reply + 5);
        if (wanted <= station_blocks) {
            packet = wanted;
            position = wanted;
        } else {
            ESP_LOGW(DLP_TAG, "program wanted terminal block %u after %u blocks",
                     wanted, station_blocks);
        }
    } else if (state == DLP_PROGRAM && type == 10) {
        ESP_LOGI(DLP_TAG, "program complete type=10; entering boot handshake");
        change_state(DLP_BOOT, now);
    } else if (state == DLP_BOOT && type == 11) {
        change_state(DLP_MENU_WAIT, now);
    }
}
void dlp_tick(uint64_t now)
{
    if (now - last_beacon >= 200000) {
        beacon(now);
        last_beacon = now;
        // Leave a listen window around each beacon.
        return;
    }
    if (!associated || now - last_command <
        (state == DLP_MENU_DATA ? 8000u :
         state == DLP_GAME_DATA ? 4000u :
         state == DLP_PROGRAM ? 50000u : 6000u)) return;
    if (now - last_reply > 15000000) {
        associated = false;
        change_state(DLP_WAITING, now);
        return;
    }
    // Do not fill the Wi-Fi TX queue while a Download Station command is
    // still awaiting the driver's completion callback.
    if (state >= DLP_MENU_LENGTH && state <= DLP_GAME_DATA &&
        !transmit_ready()) return;
    last_command = now;
    switch (state) {
    case DLP_USERNAME: simple_command(1); break;
    case DLP_SIGNATURE: signature(); break;
    case DLP_SIGNATURE_WAIT:
        simple_command(0);
        if (now - state_since >= 400000) change_state(DLP_PROGRAM, now);
        break;
    case DLP_PROGRAM: program_block(packet); break;
    case DLP_BOOT: simple_command(5); break;
    case DLP_MENU_LENGTH: case DLP_GAME_LENGTH: {
        bool game = state == DLP_GAME_LENGTH;
        bool answered = got_reply;
        got_reply = false;
        if (menu_phase != 1) { station_idle(); break; }
        // FIX94 sends a length 32 times, counting only sends that were
        // answered, then waits for the port-14/15 acknowledgement.
        if (menu_sent && answered) ++sends_ok;
        if (sends_ok < 32) {
            station_length(game ? assets.game_length : assets.menu_length, game);
            menu_sent = true;
        } else {
            station_idle();
            menu_sent = false;
            if (now - phase_since >= 500000) {
                ++length_bursts;
                ESP_LOGW(DLP_TAG, "no port-%u length ack yet; burst %u",
                         game ? 15u : 14u, length_bursts);
                sends_ok = 0;
                phase_since = now;
                if (length_bursts >= 6) {
                    ESP_LOGW(DLP_TAG, "starting %s data without length ack",
                             game ? "game" : "menu");
                    position = packet = 0;
                    menu_sent = menu_end = false;
                    game_pre = game;
                    change_state(game ? DLP_GAME_DATA : DLP_MENU_DATA, now);
                }
            }
        }
        break;
    }
    case DLP_MENU_DATA: case DLP_GAME_DATA: {
        bool game = state == DLP_GAME_DATA;
        size_t total = game ? assets.game_length : assets.menu_length;
        size_t step = game ? 126 : 30;
        // The generic reply latch can belong to an earlier command. A game
        // send earns credit only from a matching reply recorded for it.
        const bool answered = game ?
            game_reply_recorded && game_radio_command == game_last_command :
            got_reply;
        got_reply = false;
        if (menu_sent && answered) {
            ++sends_ok;
            if (game) record_game_credit();
        }
        if (game) game_reply_recorded = false;
        // The lead-in packet, first packet and end marker keep their 32
        // answered sends. Ordinary game chunks use an extra answered send.
        unsigned needed = game_pre || packet == 0 || menu_end ? 32 :
                          game ? GAME_CHUNK_REPLIES : 2u;
        bool advance = sends_ok >= needed;
        if (advance && game && needed == GAME_CHUNK_REPLIES &&
            now - game_chunk_first_send < GAME_CHUNK_MIN_US) {
            ++game_advance_deferrals;
            advance = false;
        }
        if (advance) {
            sends_ok = 0;
            if (game) game_chunk_first_send = 0;
            if (game_pre) {
                game_pre = false;
            } else if (menu_end) {
                ESP_LOGI(DLP_TAG, "%s sent: %u packets", game ? "game" : "menu",
                         (unsigned)packet);
                menu_sent = false;
                change_state(game ? DLP_COMPLETE : DLP_SELECTION, now);
                station_idle();
                break;
            } else {
                position += total - position < step ? total - position : step;
                ++packet;
                if (position >= total) menu_end = true;
                if (game && !(packet % 200))
                    ESP_LOGI(DLP_TAG, "game data %u/%u bytes", (unsigned)position,
                             (unsigned)total);
            }
        }
        const uint16_t attempt_command = sequence;
        const bool submitted = station_chunk(game);
        // Keep the menu behavior intact. In the game phase, a driver-rejected
        // send cannot earn credit from a reply processed on the next tick.
        menu_sent = !game || submitted;
        if (game && !submitted) ++game_send_rejections;
        if (game && submitted) {
            game_last_command = attempt_command;
            game_last_tx_us = (uint32_t)now;
            if (!game_chunk_first_send) game_chunk_first_send = now;
        }
        break;
    }
    case DLP_MENU_WAIT: case DLP_SELECTION: station_idle(); break;
    default: simple_command(0); break;
    }
}
dlp_state_t dlp_state(void) { return state; }
uint32_t dlp_position(void) { return position; }
