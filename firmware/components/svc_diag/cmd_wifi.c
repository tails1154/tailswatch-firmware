// USB-Serial-JTAG Wi-Fi management.
#include <stdio.h>
#include <string.h>
#include "esp_check.h"
#include "esp_console.h"
#include "svc_diag_priv.h"
#include "svc_wifi.h"

static const char *TAG = "cmd_wifi";
static int result(esp_err_t e) { if (e != ESP_OK) { printf("failed: %s\n", esp_err_to_name(e)); return 1; } return 0; }
static int status(void)
{
    svc_wifi_status_t s; svc_wifi_get(&s);
    const char *state = s.state == SVC_WIFI_CONNECTED ? "connected" : s.state == SVC_WIFI_CONNECTING ? "connecting" : s.state == SVC_WIFI_IDLE ? "idle" : "off";
    printf("wifi: %s, setting %s, ssid %s, rssi %d, saved %u\n", state, s.on ? "on" : "off", s.ssid[0] ? s.ssid : "-", s.rssi, s.saved_count);
    for (unsigned i = 0; i < s.saved_count; i++) printf("  %u: %s%s\n", i, s.saved[i], strcmp(s.saved[i], s.ssid) == 0 ? " (current)" : "");
    if (s.error != SVC_WIFI_ERR_NONE) printf("last error: %u%s%s\n", s.error, s.error_ssid[0] ? " on " : "", s.error_ssid);
    return 0;
}
static int cmd_wifi(int argc, char **argv)
{
    if (argc == 1 || (argc == 2 && strcmp(argv[1], "status") == 0)) return status();
    if (argc == 2 && strcmp(argv[1], "on") == 0) return result(svc_wifi_set_on(true));
    if (argc == 2 && strcmp(argv[1], "off") == 0) return result(svc_wifi_set_on(false));
    if (argc == 3 && strcmp(argv[1], "forget") == 0) return result(svc_wifi_forget(argv[2]));
    if (argc == 4 && strcmp(argv[1], "add") == 0) return result(svc_wifi_add(argv[2], argv[3]));
    if (argc == 2 && strcmp(argv[1], "sync") == 0) return result(svc_wifi_sntp_sync());
    printf("usage: wifi [status|on|off|add <ssid> <password>|forget <ssid>|sync]\n"); return 1;
}
esp_err_t diag_register_wifi(void)
{
    const esp_console_cmd_t cmd = {.command = "wifi", .help = "manage Wi-Fi from USB serial", .hint = "[status|on|off|add <ssid> <password>|forget <ssid>|sync]", .func = cmd_wifi};
    ESP_RETURN_ON_ERROR(esp_console_cmd_register(&cmd), TAG, "wifi"); return ESP_OK;
}
