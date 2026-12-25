#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*dlp_transmit_fn)(const uint8_t *frame, size_t length);
typedef bool (*dlp_ready_fn)(void);
typedef enum {
    DLP_WAITING, DLP_USERNAME, DLP_SIGNATURE, DLP_SIGNATURE_WAIT,
    DLP_PROGRAM, DLP_BOOT, DLP_MENU_WAIT, DLP_MENU_LENGTH,
    DLP_MENU_DATA, DLP_SELECTION, DLP_GAME_LENGTH, DLP_GAME_DATA, DLP_COMPLETE
} dlp_state_t;

typedef struct {
    const uint8_t *station;
    size_t station_length;
    const uint8_t *menu;
    size_t menu_length;
    const uint8_t *game;
    size_t game_length;
    const uint8_t *icon;
    const uint8_t *palette;
} dlp_assets_t;

bool dlp_init(const dlp_assets_t *assets, const uint8_t mac[6], uint16_t stream,
              dlp_transmit_fn transmit, dlp_ready_fn ready);
void dlp_receive(const uint8_t *frame, size_t length, uint64_t now_us,
                 uint32_t radio_rx_us, uint16_t radio_command);
void dlp_associate(const uint8_t peer[6], uint64_t now_us);
void dlp_disconnect(const uint8_t peer[6], uint64_t now_us);
void dlp_tick(uint64_t now_us);
dlp_state_t dlp_state(void);
uint32_t dlp_position(void);
// The Wi-Fi callback can use this to construct the time-sensitive CMD ACK.
size_t dlp_command_ack(uint8_t *out, size_t capacity, const uint8_t mac[6],
                       const uint8_t peer[6], uint16_t command_sequence);
