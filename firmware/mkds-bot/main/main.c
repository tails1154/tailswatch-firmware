/*
 * TailsWatch+ Mario Kart DS wireless lab.
 *
 * This is intentionally a passive client at this milestone. It listens on the
 * DS 802.11b channel, identifies a Mario Kart DS host, and records the exact
 * multiplayer frame directions needed to implement an active bot. It does not
 * transmit guessed race packets.
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include "mkds_protocol.h"

static const char *TAG = "mkds_bot";

typedef struct {
    uint16_t length;
    int8_t rssi;
    uint8_t bytes[512];
} radio_frame_t;

static QueueHandle_t s_frames;

static void on_promiscuous(void *buffer, wifi_promiscuous_pkt_type_t type)
{
    if (!buffer || (type != WIFI_PKT_MGMT && type != WIFI_PKT_DATA))
        return;

    const wifi_promiscuous_pkt_t *packet = buffer;
    if (packet->rx_ctrl.rx_state || packet->rx_ctrl.sig_len < 24)
        return;

    size_t length = packet->rx_ctrl.sig_len;
    if (length >= 4)
        length -= 4; /* ESP-IDF includes the FCS in sig_len. */
    if (length > sizeof(((radio_frame_t *)0)->bytes))
        length = sizeof(((radio_frame_t *)0)->bytes);

    radio_frame_t frame = {
        .length = (uint16_t)length,
        .rssi = packet->rx_ctrl.rssi,
    };
    memcpy(frame.bytes, packet->payload, length);
    (void)xQueueSend(s_frames, &frame, 0);
}

static void print_mac(const uint8_t mac[6])
{
    printf("%02x:%02x:%02x:%02x:%02x:%02x",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void app_main(void)
{
    ESP_LOGI(TAG, "Mario Kart DS wireless client lab; passive milestone");
    esp_err_t nvs = nvs_flash_init();
    if (nvs == ESP_ERR_NVS_NO_FREE_PAGES || nvs == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_frames = xQueueCreate(32, sizeof(radio_frame_t));
    if (!s_frames) {
        ESP_LOGE(TAG, "unable to allocate radio queue");
        return;
    }

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE));

    wifi_promiscuous_filter_t filter = {
        .filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA,
    };
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_filter(&filter));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_rx_cb(on_promiscuous));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous(true));
    ESP_LOGI(TAG, "listening on channel 1, 802.11b; waiting for a DS host");

    mkds_beacon_t last_host = {0};
    bool have_host = false;
    for (;;) {
        radio_frame_t frame;
        while (xQueueReceive(s_frames, &frame, 0) == pdTRUE) {
            mkds_beacon_t beacon;
            if (mkds_parse_beacon(frame.bytes, frame.length, &beacon)) {
                if (!have_host || memcmp(&beacon, &last_host, sizeof(beacon)) != 0) {
                    ESP_LOGI(TAG, "DS beacon game=0x%08lx stream=0x%04x type=0x%02x len=%u mario_kart=%s rssi=%d source=",
                             (unsigned long)beacon.game_id, beacon.stream_id,
                             beacon.advertisement_type, beacon.advertisement_length,
                             beacon.mario_kart ? "yes" : "no", frame.rssi);
                    print_mac(beacon.source);
                    putchar('\n');
                    last_host = beacon;
                    have_host = true;
                }
                continue;
            }

            mkds_frame_info_t info;
            if (mkds_classify_frame(frame.bytes, frame.length, &info) != MKDS_FRAME_OTHER) {
                ESP_LOGI(TAG, "%s seq=%u len=%u rssi=%d src=",
                         mkds_frame_kind_name(info.kind), info.sequence,
                         frame.length, frame.rssi);
                print_mac(info.source);
                printf(" dst=");
                print_mac(info.destination);
                putchar('\n');
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
