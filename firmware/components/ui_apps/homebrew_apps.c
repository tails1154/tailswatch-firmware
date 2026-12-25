#include <dirent.h>
#include <stdio.h>
#include <string.h>

#include "bsp_s3w.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "homebrew_apps.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "ui_nav.h"
#include "ui_overlay.h"
#include "ui_theme.h"
#include "ui_widgets.h"

static const char *TAG = "homebrew";
static const screen_def_t s_screen;

typedef struct {
    lv_obj_t *list;
    lv_obj_t *status;
    lv_obj_t *start;
    char selected[128];
} homebrew_screen_t;

static bool nds_name(const char *name)
{
    const size_t n = name ? strlen(name) : 0;
    return n > 4 && !strcasecmp(name + n - 4, ".nds");
}

static esp_err_t copy_selected(const char *name)
{
    char source[160];
    snprintf(source, sizeof source, "/sd/homebrew/%s", name);
    FILE *in = fopen(source, "rb");
    if (!in) return ESP_ERR_NOT_FOUND;
    FILE *out = fopen("/sd/homebrew/selected.nds", "wb");
    if (!out) { fclose(in); return ESP_ERR_INVALID_STATE; }
    uint8_t buffer[8192];
    size_t n;
    esp_err_t err = ESP_OK;
    while ((n = fread(buffer, 1, sizeof buffer, in)) != 0) {
        if (fwrite(buffer, 1, n, out) != n) { err = ESP_FAIL; break; }
    }
    if (ferror(in)) err = ESP_FAIL;
    fclose(out);
    fclose(in);
    return err;
}

static esp_err_t start_sender(void)
{
    const esp_partition_t *current = esp_ota_get_running_partition();
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("homebrew", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_str(nvs, "return_label", current ? current->label : "ota_0");
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err != ESP_OK) return err;
    const esp_partition_t *sender = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_2, "sender_app");
    if (!sender) return ESP_ERR_NOT_FOUND;
    return esp_ota_set_boot_partition(sender);
}

static void sender_clicked(lv_event_t *event)
{
    const char *name = lv_event_get_user_data(event);
    homebrew_screen_t *s = ui_screen_state(ui_nav_top());
    if (!bsp_sdcard_present()) {
        lv_label_set_text(s->status, "Insert an SD card with /homebrew/*.nds");
        return;
    }
    snprintf(s->selected, sizeof s->selected, "%s", name);
    lv_label_set_text_fmt(s->status, "Selected: %s\nPress Enter GBA mode to start", s->selected);
    lv_obj_remove_state(s->start, LV_STATE_DISABLED);
}

static void start_clicked(lv_event_t *event)
{
    homebrew_screen_t *s = lv_event_get_user_data(event);
    if (!s->selected[0]) return;
    esp_err_t err = copy_selected(s->selected);
    if (err == ESP_OK) err = start_sender();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot start %s: %s", s->selected, esp_err_to_name(err));
        ui_toast_show(esp_err_to_name(err), 0);
        return;
    }
    lv_label_set_text(s->status, "Starting DS sender…");
    lv_refr_now(NULL);
    vTaskDelay(pdMS_TO_TICKS(250));
    esp_restart();
}

static void refresh(lv_timer_t *timer)
{
    homebrew_screen_t *s = lv_timer_get_user_data(timer);
    if (!bsp_sdcard_present()) {
        lv_label_set_text(s->status, "No SD card. Add /homebrew/*.nds");
        return;
    }
    DIR *dir = opendir("/sd/homebrew");
    if (!dir) {
        lv_label_set_text(s->status, "Create /homebrew and add .nds files");
        return;
    }
    struct dirent *entry;
    unsigned count = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (!nds_name(entry->d_name)) continue;
        count++;
        lv_obj_t *row = s3w_list_add_row(s->list, NULL, entry->d_name, "Send to DS", NULL);
        lv_obj_add_event_cb(row, sender_clicked, LV_EVENT_CLICKED, lv_strdup(entry->d_name));
    }
    closedir(dir);
    char text[80];
    snprintf(text, sizeof text, "%u homebrew file%s on SD", count, count == 1 ? "" : "s");
    lv_label_set_text(s->status, text);
    lv_timer_pause(timer);
}

static void create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    homebrew_screen_t *s = ui_screen_state(screen);
    s->list = s3w_list_create(root);
    s3w_header_create(s->list, "Homebrew Sender");
    s->status = lv_label_create(s->list);
    lv_obj_set_width(s->status, LV_PCT(100));
    lv_label_set_long_mode(s->status, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s->status, ui_color(UI_COLOR_TEXT_DIM), 0);
    s->start = s3w_button_create(s->list, S3W_BUTTON_PRIMARY, "Enter GBA mode");
    lv_obj_add_state(s->start, LV_STATE_DISABLED);
    lv_obj_add_event_cb(s->start, start_clicked, LV_EVENT_CLICKED, s);
    ui_screen_timer_create(screen, refresh, 250, s);
}

void homebrew_apps_init(void)
{
    static bool done;
    if (done) return;
    done = true;
    ui_nav_register(&s_screen);
}

static const screen_def_t s_screen = {
    .id = "homebrew_sender",
    .on_create = create,
    .state_size = sizeof(homebrew_screen_t),
};
