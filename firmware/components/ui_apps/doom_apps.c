#include <ctype.h>
#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "bsp_s3w.h"
#include "doom_apps.h"
#include "doom_port.h"
#include "doomgeneric.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ui_nav.h"
#include "ui_overlay.h"
#include "ui_theme.h"
#include "ui_widgets.h"

#define TAG "doom"
#define DOOM_DIR "/sd/doom"
#define DOOM_MAX_WADS 16
#define DOOM_NAME_MAX 96
#define DOOM_FRAME_W 320
#define DOOM_FRAME_H 200
#define DOOM_FRAME_Y 52
#define DOOM_GAME_TICK_MS 10

typedef struct doom_screen doom_screen_t;

typedef struct {
    doom_screen_t *screen;
    size_t index;
} doom_wad_item_t;

struct doom_screen {
    ui_screen_t *nav;
    lv_obj_t *root;
    lv_obj_t *list;
    lv_obj_t *status;
    lv_obj_t *image;
    lv_obj_t *input;
    lv_image_dsc_t image_dsc;
    uint16_t *framebuffer;
    TaskHandle_t task;
    volatile bool task_running;
    volatile bool stop_requested;
    bool running;
    uint32_t last_frame;
    char wad_names[DOOM_MAX_WADS][DOOM_NAME_MAX];
    char selected_path[192];
    size_t wad_count;
};

static const screen_def_t s_doom_screen;

static bool has_wad_extension(const char *name)
{
    if (!name) {
        return false;
    }
    const size_t length = strlen(name);
    return length > 4 && tolower((unsigned char)name[length - 4]) == '.' &&
           tolower((unsigned char)name[length - 3]) == 'w' &&
           tolower((unsigned char)name[length - 2]) == 'a' &&
           tolower((unsigned char)name[length - 1]) == 'd';
}

static void set_wrapped_label(lv_obj_t *label, const char *text)
{
    lv_obj_set_width(label, LV_PCT(100));
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(label, text);
}

static void doom_task(void *arg)
{
    doom_screen_t *s = arg;
    char program[] = "tailswatch-doom";
    char iwad[] = "-iwad";
    char gfxmode[] = "-gfxmode";
    char rgb565[] = "rgb565";
    char warp[] = "-warp";
    char episode[] = "1";
    char map[] = "1";
    char nomusic[] = "-nomusic";
    char nosound[] = "-nosound";
    char *argv[] = {program, iwad, s->selected_path, gfxmode, rgb565,
                    warp, episode, map, nomusic, nosound};

    doomgeneric_Create((int)(sizeof argv / sizeof argv[0]), argv);
    while (!s->stop_requested) {
        doomgeneric_Tick();
        vTaskDelay(pdMS_TO_TICKS(DOOM_GAME_TICK_MS));
    }
    s->task_running = false;
    s->task = NULL;
    vTaskDelete(NULL);
}

static void stop_game(doom_screen_t *s)
{
    if (!s || !s->task_running) {
        s->running = false;
        return;
    }
    s->stop_requested = true;
    for (unsigned i = 0; i < 100 && s->task_running; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s->task_running && s->task) {
        ESP_LOGW(TAG, "Doom task did not stop within 1 second; deleting it");
        vTaskDelete(s->task);
        s->task = NULL;
        s->task_running = false;
    }
    s->running = false;
    doom_watch_port_deinit();
    free(s->framebuffer);
    s->framebuffer = NULL;
}

static void game_control(lv_obj_t *parent, const char *text, int32_t x, int32_t y,
                         int32_t w, int32_t h, uint32_t color)
{
    lv_obj_t *button = lv_obj_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, w, h);
    lv_obj_set_style_radius(button, UI_RADIUS_BUTTON, 0);
    lv_obj_set_style_bg_color(button, ui_color(color), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(button, 2, 0);
    lv_obj_set_style_border_color(button, ui_color(0xFFFFFF), 0);
    lv_obj_set_style_border_opa(button, LV_OPA_20, 0);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_text_font(label, UI_FONT_CAPTION, 0);
    lv_obj_center(label);
}

static unsigned char key_for_point(const lv_point_t *point)
{
    if (!point || point->y < 285) {
        return 0;
    }
    if (point->x < 185) {
        const int32_t dx = point->x - 92;
        const int32_t dy = point->y - 380;
        if (dx < -32) return KEY_LEFTARROW;
        if (dx > 32) return KEY_RIGHTARROW;
        if (dy < -24) return KEY_UPARROW;
        if (dy > 24) return KEY_DOWNARROW;
        return 0;
    }
    if (point->x >= 270 && point->y < 390) return KEY_FIRE;
    if (point->x >= 270 && point->y < 470) return KEY_USE;
    if (point->x >= 185 && point->y >= 440) return KEY_ESCAPE;
    return 0;
}

static void input_event(lv_event_t *event)
{
    doom_screen_t *s = lv_event_get_user_data(event);
    lv_indev_t *indev = lv_indev_active();
    lv_point_t point = {0, 0};
    if (!s || !indev || !s->running) {
        return;
    }
    lv_indev_get_point(indev, &point);
    const lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) {
        const unsigned char key = key_for_point(&point);
        if (key) {
            s->last_frame = key;
            doom_watch_submit_key(true, key);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        const unsigned char key = (unsigned char)s->last_frame;
        if (key) {
            doom_watch_submit_key(false, key);
            s->last_frame = 0;
        }
    }
}

static void build_game_screen(doom_screen_t *s)
{
    lv_obj_clean(s->root);
    s->image = lv_image_create(s->root);
    s->image_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s->image_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s->image_dsc.header.w = DOOM_FRAME_W;
    s->image_dsc.header.h = DOOM_FRAME_H;
    s->image_dsc.header.stride = DOOM_FRAME_W * sizeof(uint16_t);
    s->image_dsc.data_size = DOOM_FRAME_W * DOOM_FRAME_H * sizeof(uint16_t);
    s->image_dsc.data = (const uint8_t *)s->framebuffer;
    lv_image_set_src(s->image, &s->image_dsc);
    lv_obj_set_size(s->image, DOOM_FRAME_W, DOOM_FRAME_H);
    lv_obj_align(s->image, LV_ALIGN_TOP_MID, 0, DOOM_FRAME_Y);

    game_control(s->root, "▲", 48, 302, 58, 38, 0x273B6B);
    game_control(s->root, "◀", 8, 340, 58, 38, 0x273B6B);
    game_control(s->root, "▶", 88, 340, 58, 38, 0x273B6B);
    game_control(s->root, "▼", 48, 378, 58, 38, 0x273B6B);
    game_control(s->root, "FIRE", 278, 302, 92, 58, 0x6A2947);
    game_control(s->root, "USE", 278, 368, 92, 58, 0x284F58);
    game_control(s->root, "MENU", 166, 448, 78, 38, 0x36363E);

    s->input = lv_obj_create(s->root);
    lv_obj_remove_style_all(s->input);
    lv_obj_set_size(s->input, LV_PCT(100), LV_PCT(100));
    lv_obj_center(s->input);
    lv_obj_set_style_bg_opa(s->input, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(s->input, LV_OBJ_FLAG_CLICKABLE);
    s3w_add_selection_sound(s->input);
    lv_obj_add_event_cb(s->input, input_event, LV_EVENT_PRESSED, s);
    lv_obj_add_event_cb(s->input, input_event, LV_EVENT_RELEASED, s);
    lv_obj_add_event_cb(s->input, input_event, LV_EVENT_PRESS_LOST, s);
}

static bool start_game(doom_screen_t *s, const char *name)
{
    if (!s || !name || !has_wad_extension(name)) {
        return false;
    }
    snprintf(s->selected_path, sizeof s->selected_path, DOOM_DIR "/%s", name);
    s->framebuffer = heap_caps_calloc(DOOM_FRAME_W * DOOM_FRAME_H, sizeof(uint16_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s->framebuffer) {
        lv_label_set_text(s->status, "Not enough PSRAM for the Doom framebuffer");
        return false;
    }
    doom_watch_port_init();
    s->stop_requested = false;
    s->running = true;
    /* Mark the task live before creation so a fast Back press cannot free
     * the screen state while the scheduler is about to start the engine. */
    s->task_running = true;
    build_game_screen(s);
    if (xTaskCreate(doom_task, "doom_engine", 16384, s, 4, &s->task) != pdPASS) {
        s->running = false;
        s->task_running = false;
        doom_watch_port_deinit();
        free(s->framebuffer);
        s->framebuffer = NULL;
        return false;
    }
    return true;
}

static void wad_clicked(lv_event_t *event)
{
    doom_wad_item_t *item = lv_event_get_user_data(event);
    doom_screen_t *s = item ? item->screen : NULL;
    if (!s || item->index >= s->wad_count) {
        return;
    }
    if (!start_game(s, s->wad_names[item->index])) {
        ui_toast_show("Could not start Doom", 0);
    }
}

static void build_picker(doom_screen_t *s)
{
    lv_obj_clean(s->root);
    s->list = s3w_list_create(s->root);
    s3w_header_create(s->list, "Doom");
    s->status = lv_label_create(s->list);
    lv_obj_set_style_text_color(s->status, ui_color(UI_COLOR_TEXT_DIM), 0);
    set_wrapped_label(s->status, "FreeDoom is included as a legal game-data option. Put freedoom1.wad in /doom on the SD card.");
    s->wad_count = 0;
    if (!bsp_sdcard_present()) {
        lv_label_set_text(s->status, "Insert an SD card, create /doom, and copy freedoom1.wad there.");
        return;
    }
    DIR *dir = opendir(DOOM_DIR);
    if (!dir) {
        lv_label_set_text(s->status, "Create /doom on the SD card, then copy freedoom1.wad there.");
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && s->wad_count < DOOM_MAX_WADS) {
        if (!has_wad_extension(entry->d_name)) {
            continue;
        }
        snprintf(s->wad_names[s->wad_count], sizeof s->wad_names[0], "%.95s", entry->d_name);
        doom_wad_item_t *item = heap_caps_malloc(sizeof *item, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!item) {
            break;
        }
        item->screen = s;
        item->index = s->wad_count;
        lv_obj_t *row = s3w_list_add_row(s->list, NULL, s->wad_names[s->wad_count], "Play", NULL);
        lv_obj_add_event_cb(row, wad_clicked, LV_EVENT_CLICKED, item);
        s->wad_count++;
    }
    closedir(dir);
    if (s->wad_count == 0) {
        lv_label_set_text(s->status, "No WAD files found. Copy freedoom1.wad to /doom on the SD card.");
    } else {
        lv_label_set_text_fmt(s->status, "%u WAD%s found on SD", (unsigned)s->wad_count,
                              s->wad_count == 1 ? "" : "s");
    }
}

static void refresh(lv_timer_t *timer)
{
    doom_screen_t *s = lv_timer_get_user_data(timer);
    if (!s || !s->running || !s->framebuffer || !s->image) {
        return;
    }
    doom_watch_copy_frame(s->framebuffer, DOOM_FRAME_W * DOOM_FRAME_H);
    lv_obj_invalidate(s->image);
}

static void create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    doom_screen_t *s = ui_screen_state(screen);
    s->nav = screen;
    s->root = root;
    lv_obj_set_style_bg_color(root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    build_picker(s);
    ui_screen_timer_create(screen, refresh, 33, s);
}

static void destroy(ui_screen_t *screen)
{
    stop_game(ui_screen_state(screen));
}

static bool back(ui_screen_t *screen)
{
    doom_screen_t *s = ui_screen_state(screen);
    if (s->running) {
        stop_game(s);
        build_picker(s);
        return true;
    }
    return false;
}

void doom_apps_init(void)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;
    ui_nav_register(&s_doom_screen);
}

static const screen_def_t s_doom_screen = {
    .id = "doom",
    .on_create = create,
    .on_destroy = destroy,
    .on_back = back,
    .flags = UI_SCREEN_KEEP_ON | UI_SCREEN_FULLSCREEN | UI_SCREEN_NO_SWIPE_BACK,
    .state_size = sizeof(doom_screen_t),
};
