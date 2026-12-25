// DSPlayGBA ESP32-S3 sender: hosts DS Download Play over raw 802.11 frames
// and distributes a HaxxStation Download Station build carrying GBARunner3.
// Radio setup and frame I/O live here; the protocol is in download_play.c.
#include <stdatomic.h>
#include <errno.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_idf_version.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_types.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "nvs_flash.h"
#include "download_play.h"
#include "bsp_s3w_pins.h"

static const char *TAG = "dsplaygba";
static uint8_t host_mac[6];
static uint8_t client_mac[6];
static QueueHandle_t messages;
static QueueHandle_t connection_events;
static atomic_uint command_sequence;
static atomic_uint completed_command_sequence, station_inflight_sequence;
static atomic_bool command_pending;
static atomic_bool station_tx_inflight, game_credit_mode;
static atomic_uint tx_failures, rx_drops, replies;
static atomic_uint command_tx_done, command_tx_failed, game_rx_before_tx_done;
static atomic_uint station_backpressure_ticks;
static atomic_uint beacon_failures;
static unsigned program_radio_logs;
static sdmmc_card_t *s_sd_card;
static uint8_t *s_assets_blob;
static size_t s_assets_blob_len;
static uint8_t *s_homebrew;
static size_t s_homebrew_len;
static void return_to_watch(void);
static const char *state_name(int state)
{
    static const char *names[] = {"waiting", "username", "signature", "signature-wait",
        "client-download", "client-boot", "menu-request", "menu-length", "menu-data",
        "selection", "game-length", "game-data", "complete"};
    return state >= 0 && state < sizeof(names) / sizeof(names[0]) ? names[state] : "unknown";
}

typedef struct {
    uint32_t rx_us;
    uint16_t length;
    uint16_t radio_command;
    uint8_t type;
    uint8_t bytes[600];
} radio_message_t;
typedef struct {
    uint8_t type, aid;
    uint16_t reason;
    uint8_t mac[6];
} connection_event_t;

static uint16_t read16(const uint8_t *p) { return p[0] | ((uint16_t)p[1] << 8); }
static uint32_t read32(const uint8_t *p)
{
    return read16(p) | ((uint32_t)read16(p + 2) << 16);
}

// ESP_OK from raw TX means the driver accepted the frame. Track the command
// reported by its TX completion callback for replies in the game phase.
static void transmit_done(const esp_80211_tx_info_t *info)
{
    if (!info || !info->data || info->ifidx != WIFI_IF_AP ||
        read16(info->data) != 0x0228 ||
        memcmp(info->data + 4, "\x03\x09\xBF\x00\x00\x00", 6) ||
        memcmp(info->data + 10, host_mac, 6)) return;
    const unsigned number = read16(info->data + 22) >> 4;
    atomic_fetch_add(&command_tx_done, 1);
    if (info->tx_status == WIFI_SEND_SUCCESS)
        atomic_store(&completed_command_sequence, number);
    else
        atomic_fetch_add(&command_tx_failed, 1);
    if (atomic_load(&station_tx_inflight) &&
        number == atomic_load(&station_inflight_sequence))
        atomic_store(&station_tx_inflight, false);
}

static bool station_transmit_ready(void)
{
    if (!atomic_load(&station_tx_inflight)) return true;
    atomic_fetch_add(&station_backpressure_ticks, 1);
    return false;
}

// The stock driver rejects the DS CF-Poll/CF-Ack subtypes. A build-local weak
// copy of its validator allows this narrowly scoped replacement to resolve.
// Retain interface, length, address and frame-type checks for our own host.
int ieee80211_raw_frame_sanity_check(int interface, const void *buffer, int length,
                                     bool system_sequence)
{
    if (interface != WIFI_IF_AP || !buffer || length < 24 || length > 600)
        return ESP_ERR_INVALID_ARG;
    const uint8_t *p = buffer;
    uint16_t control = read16(p);
    if (control == 0x0080) {
        static const uint8_t broadcast[6] = {255,255,255,255,255,255};
        if (memcmp(p + 4, broadcast, 6) || memcmp(p + 10, host_mac, 6) ||
            memcmp(p + 16, host_mac, 6) || system_sequence)
            return ESP_ERR_INVALID_ARG;
        return ESP_OK;
    }
    if ((control != 0x0228 && control != 0x0218) ||
        memcmp(p + 10, host_mac, 6) || memcmp(p + 16, host_mac, 6) ||
        (control == 0x0228 ? memcmp(p + 4, "\x03\x09\xBF\x00\x00\x00", 6) :
         memcmp(p + 4, "\x03\x09\xBF\x00\x00\x03", 6)))
        return ESP_ERR_NOT_SUPPORTED;
    if (system_sequence)
        return ESP_ERR_INVALID_ARG;
    return ESP_OK;
}

// Replaces ESP-IDF 5.5.6's internal mac_tx_set_duration (see
// prepare-driver.py). It requests the 512 us Duration a DS host uses for MP
// CMD frames and otherwise behaves like the original. The radio still sends
// Duration 0 on air for these multicast frames; the DS accepts that.
int dlp_tx_set_duration(void *tx)
{
    uintptr_t packet = *(uintptr_t *)tx;
    uintptr_t buffer = *(uintptr_t *)(packet + 4);
    uintptr_t flags = *(uintptr_t *)(packet + 44);
    uint8_t *frame = (uint8_t *)(*(uintptr_t *)(buffer + 4) +
                                ((*(uint32_t *)flags & (1u << 18)) ? 8 : 0));
    uint16_t duration = read16(frame + 2);
    if (read16(frame) == 0x0228 &&
        !memcmp(frame + 4, "\x03\x09\xBF\x00\x00\x00", 6) &&
        !memcmp(frame + 10, host_mac, 6)) {
        duration = 512;
        frame[2] = 0;
        frame[3] = 2;
    }
    uintptr_t reg = 0x60034318u - 76u * ((uint8_t *)tx)[4];
    *(volatile uint32_t *)reg = (uint32_t)duration | ((uint32_t)duration << 16);
    return 0;
}

static bool transmit(const uint8_t *frame, size_t length)
{
    if (length < 24) return false;
    if (read16(frame) == 0x0080) {
        // DS hosts omit the public SSID tag and use capability 0x0021. Send
        // that layout directly; SoftAP still handles authentication/association.
        for (size_t offset = 36; offset + 2 <= length;) {
            size_t size = (size_t)frame[offset + 1] + 2;
            if (size > length - offset) return false;
            if (frame[offset] == 0xDD) {
                esp_err_t result = esp_wifi_80211_tx(WIFI_IF_AP, frame, length, false);
                if (result != ESP_OK) {
                    atomic_fetch_add(&tx_failures, 1);
                    unsigned errors = atomic_fetch_add(&beacon_failures, 1);
                    if (!errors) ESP_LOGE(TAG, "Raw Nintendo beacon TX failed: %s (0x%x)",
                                         esp_err_to_name(result), result);
                }
                return result == ESP_OK;
            }
            offset += size;
        }
        return false;
    }
    const unsigned number = read16(frame + 22) >> 4;
    const dlp_state_t state = dlp_state();
    const bool station = state >= DLP_MENU_LENGTH && state <= DLP_GAME_DATA;
    if (station && atomic_load(&station_tx_inflight)) return false;
    if (station) {
        atomic_store(&station_inflight_sequence, number);
        atomic_store(&station_tx_inflight, true);
    }
    atomic_store(&game_credit_mode, state == DLP_GAME_DATA);
    atomic_store(&command_sequence, number);
    atomic_store(&command_pending, true);
    esp_err_t result = esp_wifi_80211_tx(WIFI_IF_AP, frame, length, false);
    if (result != ESP_OK) {
        atomic_store(&command_pending, false);
        if (station) atomic_store(&station_tx_inflight, false);
        atomic_fetch_add(&tx_failures, 1);
    }
    return result == ESP_OK;
}

static void receive(void *buffer, wifi_promiscuous_pkt_type_t type)
{
    if (type == WIFI_PKT_MGMT) {
        const wifi_promiscuous_pkt_t *packet = buffer;
        if (packet->rx_ctrl.rx_state || packet->rx_ctrl.sig_len < 28) return;
        unsigned subtype = packet->payload[0] & 0xFC;
        if (subtype == 0xB0 || subtype == 0 || subtype == 0x20 ||
            subtype == 0xA0 || subtype == 0xC0) {
            radio_message_t message = {.type = 3};
            size_t length = packet->rx_ctrl.sig_len - 4;
            if (length > sizeof(message.bytes)) length = sizeof(message.bytes);
            message.length = length;
            memcpy(message.bytes, packet->payload, length);
            if (xQueueSend(messages, &message, 0) != pdTRUE)
                atomic_fetch_add(&rx_drops, 1);
        }
        return;
    }
    if (type != WIFI_PKT_DATA) return;
    const wifi_promiscuous_pkt_t *packet = buffer;
    if (packet->rx_ctrl.rx_state || packet->rx_ctrl.sig_len < 28) return;
    size_t length = packet->rx_ctrl.sig_len - 4;
    const uint8_t *frame = packet->payload;
    if (dlp_state() == DLP_PROGRAM && program_radio_logs < 32) {
        ESP_LOGI(TAG,
                 "program radio frame len=%u control=%04x addr1=%02x:%02x:%02x:%02x:%02x:%02x addr2=%02x:%02x:%02x:%02x:%02x:%02x addr3=%02x:%02x:%02x:%02x:%02x:%02x",
                 (unsigned)length, read16(frame),
                 frame[4], frame[5], frame[6], frame[7], frame[8], frame[9],
                 frame[10], frame[11], frame[12], frame[13], frame[14], frame[15],
                 frame[16], frame[17], frame[18], frame[19], frame[20], frame[21]);
        ++program_radio_logs;
    }
    uint16_t control = read16(frame) & 0x03FC;
    if (control != 0x0118 && control != 0x0158)
        return;
    if (memcmp(frame + 4, host_mac, 6) ||
        memcmp(frame + 16, "\x03\x09\xBF\x00\x00\x10", 6))
        return;
    // Every MP reply is answered with the host's MP ACK frame.
    uint8_t ack[28];
    const bool game = atomic_load(&game_credit_mode);
    const uint16_t submitted_command = atomic_load(&command_sequence);
    const uint16_t radio_command = game ?
        atomic_load(&completed_command_sequence) : submitted_command;
    const uint32_t rx_us = (uint32_t)esp_timer_get_time();
    size_t ack_length = dlp_command_ack(ack, sizeof(ack), host_mac, frame + 10,
                                       radio_command);
    if (esp_wifi_80211_tx(WIFI_IF_AP, ack, ack_length, false) != ESP_OK)
        atomic_fetch_add(&tx_failures, 1);
    // A reply to an earlier on-air command must not clear the pending game
    // send or receive credit for the newer command sitting in the TX queue.
    if (game && radio_command != submitted_command) {
        atomic_fetch_add(&game_rx_before_tx_done, 1);
        return;
    }
    if (!atomic_exchange(&command_pending, false)) return;
    atomic_fetch_add(&replies, 1);
    if (length > sizeof(((radio_message_t *)0)->bytes)) return;
    radio_message_t message = {.rx_us = rx_us, .length = length,
                               .radio_command = radio_command, .type = 0};
    memcpy(message.bytes, frame, length);
    if (xQueueSend(messages, &message, 0) != pdTRUE) atomic_fetch_add(&rx_drops, 1);
}

static void event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    // The event task has its own small stack and holds an event-loop mutex.
    // Queue only compact metadata; all logging and Wi-Fi calls run in app_main.
    connection_event_t message = {0};
    if (id == WIFI_EVENT_AP_START) {
        message.type = 3;
    } else if (id == WIFI_EVENT_AP_STOP) {
        message.type = 4;
    } else if (id == WIFI_EVENT_AP_STACONNECTED) {
        const wifi_event_ap_staconnected_t *connected = data;
        message.type = 1;
        message.aid = connected->aid;
        memcpy(message.mac, connected->mac, 6);
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        const wifi_event_ap_stadisconnected_t *disconnected = data;
        message.type = 2;
        message.reason = disconnected->reason;
        memcpy(message.mac, disconnected->mac, 6);
    } else return;
    if (xQueueSend(connection_events, &message, 0) != pdTRUE)
        atomic_fetch_add(&rx_drops, 1);
    (void)arg; (void)base;
}

static bool read_file(const char *path, uint8_t **out, size_t *out_len, size_t max_len)
{
    errno = 0;
    FILE *file = fopen(path, "rb");
    if (!file) {
        ESP_LOGE(TAG, "cannot open %s: errno=%d (%s)", path, errno, strerror(errno));
        return false;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        ESP_LOGE(TAG, "cannot seek %s: errno=%d (%s)", path, errno, strerror(errno));
        fclose(file);
        return false;
    }
    const long size = ftell(file);
    if (size <= 0 || (size_t)size > max_len) {
        ESP_LOGE(TAG, "invalid size for %s: size=%ld max=%u errno=%d (%s)",
                 path, size, (unsigned)max_len, errno, strerror(errno));
        fclose(file);
        return false;
    }
    if (fseek(file, 0, SEEK_SET) != 0) {
        ESP_LOGE(TAG, "cannot rewind %s: errno=%d (%s)", path, errno, strerror(errno));
        fclose(file);
        return false;
    }
    // Assets and the selected NDS can exceed the sender's internal heap.
    // Prefer the board's 8 MB PSRAM so the radio and FreeRTOS objects retain
    // internal RAM for DMA-capable work.
    uint8_t *data = heap_caps_malloc((size_t)size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!data) data = heap_caps_malloc((size_t)size, MALLOC_CAP_8BIT);
    if (!data) {
        ESP_LOGE(TAG, "cannot allocate %ld bytes for %s (free internal=%u psram=%u)",
                 size, path,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        fclose(file);
        return false;
    }
    errno = 0;
    const size_t got = fread(data, 1, (size_t)size, file);
    if (got != (size_t)size) {
        ESP_LOGE(TAG, "short read %s: got=%u expected=%ld eof=%d error=%d errno=%d (%s)",
                 path, (unsigned)got, size, feof(file), ferror(file), errno, strerror(errno));
        free(data);
        fclose(file);
        return false;
    }
    fclose(file);
    *out = data;
    *out_len = (size_t)size;
    return true;
}

static void log_sd_directory(const char *path)
{
    DIR *directory = opendir(path);
    if (!directory) {
        ESP_LOGE(TAG, "cannot list %s: errno=%d (%s)", path, errno, strerror(errno));
        return;
    }
    ESP_LOGI(TAG, "listing %s:", path);
    struct dirent *entry;
    unsigned count = 0;
    while ((entry = readdir(directory)) != NULL && count++ < 64)
        ESP_LOGI(TAG, "  %s", entry->d_name);
    closedir(directory);
}

static bool mount_sd(void)
{
    const spi_bus_config_t bus = {
        .mosi_io_num = BSP_PIN_SD_MOSI,
        .miso_io_num = BSP_PIN_SD_MISO,
        .sclk_io_num = BSP_PIN_SD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    esp_err_t err = spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD SPI bus init failed: %s (0x%x)", esp_err_to_name(err), err);
        return false;
    }
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = BSP_PIN_SD_CS;
    slot.host_id = SPI3_HOST;
    const esp_vfs_fat_mount_config_t mount = {
        .format_if_mount_failed = false,
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };
    err = esp_vfs_fat_sdspi_mount("/sd", &host, &slot, &mount, &s_sd_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD mount failed: %s (0x%x)", esp_err_to_name(err), err);
        return false;
    }
    ESP_LOGI(TAG, "SD mounted at /sd");
    return true;
}

static void configure_exit_button(void)
{
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << BSP_PIN_BTN_BOOT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&config));
}

static bool exit_button_pressed(void)
{
    return gpio_get_level(BSP_PIN_BTN_BOOT) == BSP_BTN_BOOT_ACTIVE_LVL;
}

static bool load_assets(dlp_assets_t *assets)
{
    if (!read_file("/sd/homebrew/assets.bin", &s_assets_blob, &s_assets_blob_len, 2 * 1024 * 1024)) {
        ESP_LOGE(TAG, "assets.bin could not be read from /sd/homebrew/assets.bin");
        log_sd_directory("/sd");
        log_sd_directory("/sd/homebrew");
        return false;
    }
    const uint8_t *assets_start = s_assets_blob;
    const size_t length = s_assets_blob_len;
    ESP_LOGI(TAG, "assets.bin read: %u bytes", (unsigned)length);
    if (length < 48) {
        ESP_LOGE(TAG, "assets.bin too small: %u bytes", (unsigned)length);
        return false;
    }
    if (memcmp(assets_start, "DSGBA001", 8)) {
        ESP_LOGE(TAG, "assets.bin bad magic: %02x %02x %02x %02x %02x %02x %02x %02x",
                 assets_start[0], assets_start[1], assets_start[2], assets_start[3],
                 assets_start[4], assets_start[5], assets_start[6], assets_start[7]);
        return false;
    }
    const uint8_t *data[5];
    size_t sizes[5];
    for (unsigned i = 0; i < 5; ++i) {
        uint32_t offset = read32(assets_start + 8 + i * 8);
        uint32_t size = read32(assets_start + 12 + i * 8);
        ESP_LOGI(TAG, "assets section %u: offset=0x%lx size=%lu", i,
                 (unsigned long)offset, (unsigned long)size);
        if (offset < 48 || offset > length || size > length - offset) {
            ESP_LOGE(TAG, "assets section %u outside file", i);
            return false;
        }
        data[i] = assets_start + offset;
        sizes[i] = size;
    }
    if (sizes[3] != 512 || sizes[4] != 32) {
        ESP_LOGE(TAG, "invalid icon or palette size: icon=%u palette=%u",
                 (unsigned)sizes[3], (unsigned)sizes[4]);
        return false;
    }
    char selected_name[128] = {0};
    nvs_handle_t nvs;
    if (nvs_open("homebrew", NVS_READONLY, &nvs) == ESP_OK) {
        size_t selected_size = sizeof selected_name;
        if (nvs_get_str(nvs, "selected_name", selected_name, &selected_size) != ESP_OK)
            selected_name[0] = '\0';
        nvs_close(nvs);
    }
    if (!selected_name[0]) snprintf(selected_name, sizeof selected_name, "selected.nds");
    char selected_path[160];
    snprintf(selected_path, sizeof selected_path, "/sd/homebrew/%s", selected_name);
    ESP_LOGI(TAG, "Loading selected homebrew: %s", selected_path);
    if (!read_file(selected_path, &s_homebrew, &s_homebrew_len, 4 * 1024 * 1024)) {
        ESP_LOGE(TAG, "selected homebrew could not be read: %s", selected_path);
        return false;
    }
    *assets = (dlp_assets_t){
        .station = data[0], .station_length = sizes[0],
        .menu = data[1], .menu_length = sizes[1],
        .game = s_homebrew, .game_length = s_homebrew_len,
        .icon = data[3], .palette = data[4],
    };
    return true;
}

static void return_to_watch(void)
{
    char label[17] = "ota_0";
    nvs_handle_t nvs;
    if (nvs_open("homebrew", NVS_READONLY, &nvs) == ESP_OK) {
        size_t length = sizeof label;
        nvs_get_str(nvs, "return_label", label, &length);
        nvs_close(nvs);
    }
    const esp_partition_t *watch = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, label);
    if (!watch) {
        ESP_LOGE(TAG, "return partition %s not found; leaving sender active", label);
        return;
    }
    esp_err_t err = esp_ota_set_boot_partition(watch);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot select return partition %s: %s", label, esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "Download Play complete; returning to %s", label);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

void app_main(void)
{
    ESP_LOGI(TAG, "DSPlayGBA ESP32-S3 sender; IDF=%s reset_reason=%d",
             esp_get_idf_version(), esp_reset_reason());
    esp_err_t nvs_result = nvs_flash_init();
    if (nvs_result == ESP_ERR_NVS_NO_FREE_PAGES || nvs_result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Reinitializing incompatible NVS partition: %s", esp_err_to_name(nvs_result));
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_result = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_result);
    configure_exit_button();
    if (!mount_sd()) {
        ESP_LOGE(TAG, "SD mount failed; expected /homebrew/assets.bin and selected.nds");
        return_to_watch();
        return;
    }
    ESP_LOGI(TAG, "NVS ready; initializing network and Wi-Fi");
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_AP, host_mac));
    messages = xQueueCreate(16, sizeof(radio_message_t));
    connection_events = xQueueCreate(16, sizeof(connection_event_t));
    if (!messages || !connection_events) {
        ESP_LOGE(TAG, "Cannot allocate radio queue");
        return;
    }
    dlp_assets_t assets;
    uint16_t stream = (uint16_t)esp_random();
    if (!load_assets(&assets) ||
        !dlp_init(&assets, host_mac, stream, transmit, station_transmit_ready)) {
        ESP_LOGE(TAG, "Invalid embedded distribution assets");
        return_to_watch();
        return;
    }
    ESP_LOGI(TAG, "Assets OK: client=%u menu=%u GBARunner3=%u bytes; host=" MACSTR " stream=%04x",
             (unsigned)assets.station_length, (unsigned)assets.menu_length,
             (unsigned)assets.game_length, MAC2STR(host_mac), stream);
    wifi_config_t config = {0};
    config.ap.ssid[0] = 0x20;
    config.ap.ssid[1] = 0x01;
    config.ap.ssid[2] = 0x40;
    config.ap.ssid[4] = stream;
    config.ap.ssid[5] = stream >> 8;
    config.ap.ssid_len = 32;
    config.ap.ssid_hidden = 1;
    config.ap.channel = 1;
    config.ap.authmode = WIFI_AUTH_OPEN;
    config.ap.max_connection = 1;
    config.ap.beacon_interval = 60000;
    ESP_ERROR_CHECK(esp_wifi_set_protocol(WIFI_IF_AP, WIFI_PROTOCOL_11B));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event, NULL));
    ESP_LOGI(TAG, "Starting Wi-Fi AP");
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_register_80211_tx_cb(transmit_done));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_config_80211_tx_rate(WIFI_IF_AP, WIFI_PHY_RATE_2M_S));
    wifi_promiscuous_filter_t filter = {
        .filter_mask = WIFI_PROMIS_FILTER_MASK_DATA | WIFI_PROMIS_FILTER_MASK_MGMT};
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_filter(&filter));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_rx_cb(receive));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous(true));
    ESP_LOGI(TAG, "Radio ready: channel 1, 2 Mbps short-preamble raw TX");
    ESP_LOGI(TAG, "Open DS Download Play, then select HaxxStation and GBARunner3");
    int previous_state = -1;
    int64_t report_at = 0;
    bool returned = false;
    for (;;) {
        if (exit_button_pressed()) {
            ESP_LOGW(TAG, "BOOT pressed; leaving temporary GBA/DS Download Play mode");
            return_to_watch();
        }
        connection_event_t connection;
        while (xQueueReceive(connection_events, &connection, 0) == pdTRUE) {
            uint64_t now = esp_timer_get_time();
            if (connection.type == 1) {
                ESP_LOGI(TAG, "Station associated: " MACSTR " aid=%u", MAC2STR(connection.mac), connection.aid);
                if (connection.aid != 1) esp_wifi_deauth_sta(connection.aid);
                else {
                    memcpy(client_mac, connection.mac, 6);
                    dlp_associate(connection.mac, now);
                }
            } else if (connection.type == 2) {
                ESP_LOGW(TAG, "Station disconnected: " MACSTR " reason=%u",
                    MAC2STR(connection.mac), connection.reason);
                dlp_disconnect(connection.mac, now);
            } else if (connection.type == 3) {
                ESP_LOGI(TAG, "AP started: channel=1, 802.11b; native beacon=60 s, raw DS beacon=200 ms");
            } else if (connection.type == 4) ESP_LOGW(TAG, "AP stopped");
        }
        radio_message_t message;
        while (xQueueReceive(messages, &message, 0) == pdTRUE) {
            uint64_t now = esp_timer_get_time();
            if (message.type == 3) {
                if (((message.bytes[0] & 0xFC) == 0xA0 || (message.bytes[0] & 0xFC) == 0xC0) && message.length >= 26)
                    ESP_LOGW(TAG, "Disconnect reason=%u", read16(message.bytes + 24));
            }
            else dlp_receive(message.bytes, message.length, now,
                             message.rx_us, message.radio_command);
        }
        uint64_t now = esp_timer_get_time();
        dlp_tick(now);
        if (!returned && dlp_state() == DLP_COMPLETE) {
            returned = true;
            return_to_watch();
        }
        if ((int)dlp_state() != previous_state || now >= report_at) {
            previous_state = dlp_state();
            ESP_LOGI(TAG, "state=%d(%s) position=%lu replies=%u tx_errors=%u rx_drops=%u tx_done=%u tx_done_fail=%u game_rx_before_done=%u station_wait=%u heap=%lu",
                     previous_state, state_name(previous_state), (unsigned long)dlp_position(), atomic_load(&replies),
                     atomic_load(&tx_failures), atomic_load(&rx_drops),
                     atomic_load(&command_tx_done), atomic_load(&command_tx_failed),
                     atomic_load(&game_rx_before_tx_done),
                     atomic_load(&station_backpressure_ticks),
                     (unsigned long)esp_get_free_heap_size());
            report_at = now + 2000000;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}
