#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "bsp_s3w.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "gameboy_apps.h"
#define GB_AUDIO_ENABLED 0
#if GB_AUDIO_ENABLED
#include "svc_audio.h"
#endif
typedef struct gameboy_screen gameboy_screen_t;
#define ENABLE_SOUND GB_AUDIO_ENABLED
#if GB_AUDIO_ENABLED
static uint8_t audio_read(uint16_t addr);
static void audio_write(uint16_t addr, uint8_t value);
#endif
#include "peanut_gb.h"
#include "ui_nav.h"
#include "ui_overlay.h"
#include "ui_theme.h"
#include "ui_widgets.h"

#define TAG "gameboy"
#define GB_ROM_DIR "/sd/gb"
#define GB_MAX_ROMS 24
#define GB_MAX_ROM_SIZE (8u * 1024u * 1024u)
#define GB_SCREEN_W 320
#define GB_SCREEN_H 288
#define GB_SCREEN_X 160
#define GB_SCREEN_Y 144
#define GB_GAME_IMAGE_Y 40

// The display can move more pixels than the AMOLED link can refresh at a true
// 60 Hz when the emulator image is 2x scaled.  Keeping the emulator at 50 Hz
// leaves enough UI/flush time for touch input without changing the Game Boy's
// input model.
#define GB_FRAME_PERIOD_MS 20

typedef struct {
    gameboy_screen_t *screen;
    size_t index;
} gameboy_rom_item_t;

struct gameboy_screen {
    struct gb_s *gb;
    uint8_t *rom;
    uint8_t *cart_ram;
    size_t rom_size;
    size_t save_size;
    uint16_t *framebuffer;
    lv_image_dsc_t image_dsc;
    lv_obj_t *root;
    lv_obj_t *list;
    lv_obj_t *image;
    lv_obj_t *status;
    lv_obj_t *title;
    lv_obj_t *input;
    uint8_t joypad;
    uint8_t pressed_bit;
    uint8_t apu_regs[0x30];
    struct {
        uint32_t phase;
        uint32_t lfsr;
        uint32_t frames_left;
        bool active;
    } apu[4];
    bool audio_stream_open;
    bool running;
    bool fatal_error;
    char selected_name[128];
    char rom_names[GB_MAX_ROMS][128];
    gameboy_rom_item_t items[GB_MAX_ROMS];
    size_t rom_count;
    char error_text[96];
};

static gameboy_screen_t *s_audio_game;

#if GB_AUDIO_ENABLED
#define GB_AUDIO_NO_LENGTH UINT32_MAX
#define GB_AUDIO_SAMPLES_PER_FRAME (MIX_RATE * GB_FRAME_PERIOD_MS / 1000)

static uint8_t audio_read(uint16_t addr)
{
    if (!s_audio_game || addr < 0xFF10 || addr > 0xFF3F) {
        return 0xFF;
    }
    return s_audio_game->apu_regs[addr - 0xFF10];
}

static uint32_t apu_length_samples(const gameboy_screen_t *s, unsigned channel)
{
    const unsigned offset = channel == 2 ? 0x0B : channel == 3 ? 0x10 : channel == 0 ? 0x01 : 0x06;
    const unsigned max = channel == 2 ? 256 : 64;
    unsigned length = s->apu_regs[offset] & (channel == 2 ? 0xFF : 0x3F);
    length = max - length;
    if (length == 0) {
        length = max;
    }
    return (uint32_t)(((uint64_t)length * MIX_RATE + (channel == 2 ? 255 : 255)) / 256);
}

static void apu_trigger(gameboy_screen_t *s, unsigned channel)
{
    const unsigned enable_offset = channel == 0 ? 0x04 : channel == 1 ? 0x09 : channel == 2 ? 0x0E : 0x13;
    s->apu[channel].active = true;
    s->apu[channel].phase = 0;
    s->apu[channel].lfsr = 0x7FFF;
    s->apu[channel].frames_left = (s->apu_regs[enable_offset] & 0x40)
                                      ? apu_length_samples(s, channel)
                                      : GB_AUDIO_NO_LENGTH;
}

static void audio_write(uint16_t addr, uint8_t value)
{
    if (!s_audio_game || addr < 0xFF10 || addr > 0xFF3F) {
        return;
    }
    gameboy_screen_t *s = s_audio_game;
    const unsigned offset = addr - 0xFF10;
    s->apu_regs[offset] = value;
    if (addr == 0xFF26) {
        if (!(value & 0x80)) {
            for (unsigned i = 0; i < 4; i++) {
                s->apu[i].active = false;
            }
        }
        return;
    }
    if ((addr == 0xFF14 || addr == 0xFF19 || addr == 0xFF1E || addr == 0xFF23) && (value & 0x80) &&
        (s->apu_regs[0x16] & 0x80)) {
        apu_trigger(s, addr == 0xFF14 ? 0 : addr == 0xFF19 ? 1 : addr == 0xFF1E ? 2 : 3);
    }
}

static int32_t apu_square_sample(gameboy_screen_t *s, unsigned channel)
{
    const unsigned base = channel == 0 ? 0 : 5;
    const uint16_t frequency = (uint16_t)(((s->apu_regs[base + 4] & 0x07) << 8) | s->apu_regs[base + 3]);
    if (frequency >= 2048) {
        return 0;
    }
    const uint32_t hz = 131072u / (2048u - frequency);
    const uint32_t step = (uint32_t)(((uint64_t)hz * 65536u) / MIX_RATE);
    const uint8_t phase = (uint8_t)(s->apu[channel].phase >> 13);
    s->apu[channel].phase += step;
    const uint8_t duty = (uint8_t)(s->apu_regs[base + 1] >> 6);
    const bool high = duty == 0 ? phase == 7 : duty == 1 ? phase >= 6 : duty == 2 ? phase >= 4 : phase >= 2;
    return high ? 1 : -1;
}

static int32_t apu_wave_sample(gameboy_screen_t *s)
{
    const uint16_t frequency = (uint16_t)(((s->apu_regs[0x0E] & 0x07) << 8) | s->apu_regs[0x0D]);
    if (!(s->apu_regs[0x0A] & 0x80) || frequency >= 2048) {
        return 0;
    }
    const uint32_t hz = 65536u / (2048u - frequency);
    const uint32_t step = (uint32_t)(((uint64_t)hz * 65536u) / MIX_RATE);
    const uint8_t position = (uint8_t)(s->apu[2].phase >> 11);
    const uint8_t packed = s->apu_regs[0x20 + position / 2];
    const int32_t sample = (position & 1) ? (packed & 0x0F) : (packed >> 4);
    s->apu[2].phase += step;
    return sample - 8;
}

static int32_t apu_noise_sample(gameboy_screen_t *s)
{
    const uint8_t nr43 = s->apu_regs[0x12];
    static const uint16_t divisors[] = {8, 16, 32, 48, 64, 80, 96, 112};
    const uint32_t hz = 524288u / (divisors[nr43 & 7] << (nr43 >> 4));
    const uint32_t step = (uint32_t)(((uint64_t)hz * 65536u) / MIX_RATE);
    const uint32_t old_phase = s->apu[3].phase;
    s->apu[3].phase += step;
    if (s->apu[3].phase < old_phase) {
        const uint16_t bit = (uint16_t)((s->apu[3].lfsr ^ (s->apu[3].lfsr >> 1)) & 1);
        s->apu[3].lfsr = (s->apu[3].lfsr >> 1) | (uint32_t)(bit << 14);
        if (nr43 & 0x08) {
            s->apu[3].lfsr = (s->apu[3].lfsr & ~(1u << 6)) | (bit << 6);
        }
    }
    return (s->apu[3].lfsr & 1) ? -1 : 1;
}

static int16_t apu_sample(gameboy_screen_t *s)
{
    if (!(s->apu_regs[0x16] & 0x80)) {
        return 0;
    }
    const uint8_t routing = s->apu_regs[0x15];
    const uint8_t volume = s->apu_regs[0x14];
    const int left_volume = (volume >> 4) & 7;
    const int right_volume = volume & 7;
    int32_t mixed = 0;
    for (unsigned channel = 0; channel < 4; channel++) {
        if (!s->apu[channel].active || s->apu[channel].frames_left == 0) {
            s->apu[channel].active = false;
            continue;
        }
        const bool routed = (routing & (1u << channel)) || (routing & (1u << (channel + 4)));
        if (routed) {
            const int route_gain = ((routing & (1u << channel)) ? right_volume : 0) +
                                   ((routing & (1u << (channel + 4))) ? left_volume : 0);
            int level = channel < 2 ? (int)(s->apu_regs[channel ? 0x07 : 0x02] >> 4) :
                        channel == 2 ? ((s->apu_regs[0x0C] >> 5) & 3) : (s->apu_regs[0x11] >> 4);
            int32_t wave = channel < 2 ? apu_square_sample(s, channel) :
                           channel == 2 ? apu_wave_sample(s) : apu_noise_sample(s);
            if (channel == 2) {
                level = level == 0 ? 0 : level == 1 ? 15 : level == 2 ? 8 : 4;
                wave = wave * level / 8;
            }
            mixed += wave * level * route_gain * 4500 / (15 * 14);
        }
        if (s->apu[channel].frames_left != GB_AUDIO_NO_LENGTH) {
            s->apu[channel].frames_left--;
        }
    }
    return (int16_t)(mixed < -32768 ? -32768 : mixed > 32767 ? 32767 : mixed);
}

static void gameboy_audio_render(gameboy_screen_t *s)
{
    if (!s->audio_stream_open) {
        return;
    }
    int16_t pcm[GB_AUDIO_SAMPLES_PER_FRAME];
    for (size_t i = 0; i < GB_AUDIO_SAMPLES_PER_FRAME; i++) {
        pcm[i] = apu_sample(s);
    }
    (void)svc_audio_stream_write(pcm, GB_AUDIO_SAMPLES_PER_FRAME);
}
#endif

static const screen_def_t s_gameboy_screen;
static void gameboy_touch_event(lv_event_t *event);

static const uint16_t s_shade_colors[4] = {
    0xD7B3, // shade 0 is the lightest DMG palette entry
    0x75EC,
    0x35A8,
    0x1245, // shade 3 is the darkest DMG palette entry
};

static uint16_t shade_color(uint8_t shade)
{
    return s_shade_colors[shade & 3u];
}

static bool is_gb_name(const char *name)
{
    const size_t n = name ? strlen(name) : 0;
    return n > 3 && !strcasecmp(name + n - 3, ".gb");
}

static void gameboy_error(struct gb_s *gb, const enum gb_error_e error, const uint16_t addr)
{
    gameboy_screen_t *s = gb ? gb->direct.priv : NULL;
    if (!s) {
        return;
    }
    s->running = false;
    s->fatal_error = true;
    snprintf(s->error_text, sizeof s->error_text, "Emulator error %d at 0x%04X",
             (int)error, (unsigned)addr);
    if (s->status) {
        lv_label_set_text(s->status, s->error_text);
    }
    ESP_LOGE(TAG, "%s", s->error_text);
}

static uint8_t gameboy_rom_read(struct gb_s *gb, const uint_fast32_t addr)
{
    gameboy_screen_t *s = gb->direct.priv;
    return s && addr < s->rom_size ? s->rom[addr] : 0xFF;
}

static uint8_t gameboy_cart_ram_read(struct gb_s *gb, const uint_fast32_t addr)
{
    gameboy_screen_t *s = gb->direct.priv;
    return s && s->cart_ram && addr < s->save_size ? s->cart_ram[addr] : 0xFF;
}

static void gameboy_cart_ram_write(struct gb_s *gb, const uint_fast32_t addr, const uint8_t value)
{
    gameboy_screen_t *s = gb->direct.priv;
    if (s && s->cart_ram && addr < s->save_size) {
        s->cart_ram[addr] = value;
    }
}

static void save_game(gameboy_screen_t *s)
{
    if (!s || !s->cart_ram || s->save_size == 0 || !s->selected_name[0]) {
        return;
    }
    char path[sizeof s->selected_name + sizeof GB_ROM_DIR + 8];
    snprintf(path, sizeof path, GB_ROM_DIR "/%s.sav", s->selected_name);
    FILE *file = fopen(path, "wb");
    if (!file) {
        ESP_LOGW(TAG, "cannot save %s: %s", path, strerror(errno));
        return;
    }
    const size_t written = fwrite(s->cart_ram, 1, s->save_size, file);
    fclose(file);
    ESP_LOGI(TAG, "saved %u bytes to %s", (unsigned)written, path);
}

static void free_game(gameboy_screen_t *s)
{
    if (!s) {
        return;
    }
    save_game(s);
 #if GB_AUDIO_ENABLED
    if (s->audio_stream_open) {
        svc_audio_stream_close();
        s->audio_stream_open = false;
    }
 #endif
    if (s->gb) {
        heap_caps_free(s->gb);
    }
    heap_caps_free(s->cart_ram);
    heap_caps_free(s->rom);
    heap_caps_free(s->framebuffer);
    s->gb = NULL;
    s->cart_ram = NULL;
    s->rom = NULL;
    s->framebuffer = NULL;
    s->rom_size = 0;
    s->save_size = 0;
    s->running = false;
    if (s_audio_game == s) {
        s_audio_game = NULL;
    }
}

static void lcd_draw_line(struct gb_s *gb, const uint8_t *pixels, const uint_fast8_t line)
{
    gameboy_screen_t *s = gb ? gb->direct.priv : NULL;
    if (!s || !s->framebuffer || line >= GB_SCREEN_Y) {
        return;
    }
    uint16_t *row = s->framebuffer + (size_t)line * 2u * GB_SCREEN_W;
    uint16_t *row2 = row + GB_SCREEN_W;
    for (size_t x = 0; x < GB_SCREEN_X; x++) {
        const uint16_t color = shade_color(pixels[x]);
        uint16_t *dst = row + x * 2u;
        dst[0] = color;
        dst[1] = color;
        row2[x * 2u] = color;
        row2[x * 2u + 1u] = color;
    }
}

static lv_obj_t *control_button(lv_obj_t *parent, const char *text, int32_t x, int32_t y,
                                int32_t width, int32_t height, uint32_t color, bool circle)
{
    lv_obj_t *button = lv_obj_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_size(button, width, height);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_style_radius(button, circle ? LV_RADIUS_CIRCLE : UI_RADIUS_BUTTON, 0);
    lv_obj_set_style_bg_color(button, ui_color(color), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(button, 2, 0);
    lv_obj_set_style_border_color(button, ui_color(0xFFFFFF), 0);
    lv_obj_set_style_border_opa(button, LV_OPA_30, 0);
    lv_obj_clear_flag(button, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, UI_FONT_CAPTION, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_center(label);
    return button;
}

static void build_controls(lv_obj_t *root)
{
    // A real cross-shaped D-pad, rather than four ambiguous rectangular zones.
    // The gaps make it clear where a thumb should land and prevent diagonals
    // from being selected accidentally.
    control_button(root, "▲", 44, 342, 56, 44, 0x314A35, false);
    control_button(root, "◀", 10, 378, 56, 44, 0x314A35, false);
    control_button(root, "▶", 112, 378, 56, 44, 0x314A35, false);
    control_button(root, "▼", 44, 414, 56, 44, 0x314A35, false);

    // Large, offset face buttons match the natural thumb position when the
    // watch is held in the opposite hand.
    control_button(root, "A", 278, 346, 68, 68, 0x6D315E, true);
    control_button(root, "B", 336, 408, 68, 68, 0x31516D, true);

    control_button(root, "SELECT", 174, 458, 86, 34, 0x303038, false);
    control_button(root, "START", 266, 458, 86, 34, 0x303038, false);
}

static void build_game_screen(gameboy_screen_t *s)
{
    lv_obj_clean(s->root);
    s->status = NULL;
    s->title = lv_label_create(s->root);
    lv_obj_set_width(s->title, LV_PCT(100));
    lv_obj_align(s->title, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_set_style_text_align(s->title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s->title, lv_color_hex(0xD7B3), 0);
    lv_label_set_text(s->title, s->selected_name);

    s->image = lv_image_create(s->root);
    s->image_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s->image_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s->image_dsc.header.w = GB_SCREEN_W;
    s->image_dsc.header.h = GB_SCREEN_H;
    s->image_dsc.header.stride = GB_SCREEN_W * sizeof(uint16_t);
    s->image_dsc.data_size = (uint32_t)GB_SCREEN_W * GB_SCREEN_H * sizeof(uint16_t);
    s->image_dsc.data = (const uint8_t *)s->framebuffer;
    lv_image_set_src(s->image, &s->image_dsc);
    lv_obj_set_size(s->image, GB_SCREEN_W, GB_SCREEN_H);
    lv_obj_align(s->image, LV_ALIGN_TOP_MID, 0, GB_GAME_IMAGE_Y);

    build_controls(s->root);

    s->input = lv_obj_create(s->root);
    lv_obj_remove_style_all(s->input);
    lv_obj_set_size(s->input, LV_PCT(100), LV_PCT(100));
    lv_obj_center(s->input);
    lv_obj_add_flag(s->input, LV_OBJ_FLAG_CLICKABLE);
    s3w_add_selection_sound(s->input);
    lv_obj_add_event_cb(s->input, gameboy_touch_event, LV_EVENT_PRESSED, s);
    lv_obj_add_event_cb(s->input, gameboy_touch_event, LV_EVENT_RELEASED, s);
    lv_obj_add_event_cb(s->input, gameboy_touch_event, LV_EVENT_PRESS_LOST, s);
    s->joypad = 0xFF;
}

static uint8_t touch_bit(const lv_point_t *point)
{
    const int32_t x = point->x;
    const int32_t y = point->y;

    // Keep the hit boxes slightly larger than the painted controls.  This is
    // deliberate: the user should be able to play without looking at their
    // thumb, especially near the rounded edge of the glass.
    if (x >= 35 && x <= 109 && y >= 330 && y <= 391) return JOYPAD_UP;
    if (x >= 0 && x <= 75 && y >= 368 && y <= 444) return JOYPAD_LEFT;
    if (x >= 103 && x <= 178 && y >= 368 && y <= 444) return JOYPAD_RIGHT;
    if (x >= 35 && x <= 109 && y >= 405 && y <= 480) return JOYPAD_DOWN;

    const int32_t ax = x - 312;
    const int32_t ay = y - 380;
    if (ax * ax + ay * ay <= 40 * 40) return JOYPAD_A;
    const int32_t bx = x - 370;
    const int32_t by = y - 442;
    if (bx * bx + by * by <= 40 * 40) return JOYPAD_B;

    if (x >= 164 && x <= 270 && y >= 448 && y <= 502) return JOYPAD_SELECT;
    if (x >= 255 && x <= 360 && y >= 448 && y <= 502) return JOYPAD_START;
    return 0;
}

static void gameboy_touch_event(lv_event_t *event)
{
    gameboy_screen_t *s = lv_event_get_user_data(event);
    lv_indev_t *indev = lv_indev_active();
    lv_point_t point = {0, 0};
    if (!s || !indev) {
        return;
    }
    lv_indev_get_point(indev, &point);
    const uint8_t bit = touch_bit(&point);
    const lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) {
        s->pressed_bit = bit;
        if (bit) {
            s->joypad &= (uint8_t)~bit;
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (s->pressed_bit) {
            s->joypad |= s->pressed_bit;
        }
        s->pressed_bit = 0;
    }
}

static bool load_game(gameboy_screen_t *s, const char *name)
{
    if (!s || !name || !is_gb_name(name)) {
        return false;
    }
    char path[sizeof s->selected_name + sizeof GB_ROM_DIR + 8];
    snprintf(path, sizeof path, GB_ROM_DIR "/%s", name);
    FILE *file = fopen(path, "rb");
    if (!file) {
        snprintf(s->error_text, sizeof s->error_text, "Could not open %s", name);
        return false;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return false;
    }
    const long length = ftell(file);
    if (length < 0 || (size_t)length < 0x150 || (size_t)length > GB_MAX_ROM_SIZE) {
        fclose(file);
        snprintf(s->error_text, sizeof s->error_text, "ROM size is not supported");
        return false;
    }
    rewind(file);
    free_game(s);
    s->rom_size = (size_t)length;
    s->rom = heap_caps_malloc(s->rom_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s->gb = heap_caps_calloc(1, sizeof *s->gb, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s->framebuffer = heap_caps_malloc((size_t)GB_SCREEN_W * GB_SCREEN_H * sizeof(uint16_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s->rom || !s->gb || !s->framebuffer || fread(s->rom, 1, s->rom_size, file) != s->rom_size) {
        fclose(file);
        snprintf(s->error_text, sizeof s->error_text, "Not enough memory for this ROM");
        free_game(s);
        return false;
    }
    fclose(file);
    memset(s->framebuffer, 0, (size_t)GB_SCREEN_W * GB_SCREEN_H * sizeof(uint16_t));
#if GB_AUDIO_ENABLED
    memset(s->apu_regs, 0, sizeof s->apu_regs);
    memset(s->apu, 0, sizeof s->apu);
    s->apu[3].lfsr = 0x7FFF;
#endif
    snprintf(s->selected_name, sizeof s->selected_name, "%s", name);
#if GB_AUDIO_ENABLED
    s_audio_game = s;
#endif

    const enum gb_init_error_e init_error = gb_init(s->gb, gameboy_rom_read,
                                                    gameboy_cart_ram_read,
                                                    gameboy_cart_ram_write,
                                                    gameboy_error, s);
    if (init_error != GB_INIT_NO_ERROR) {
        snprintf(s->error_text, sizeof s->error_text, "ROM rejected (code %d)", (int)init_error);
        free_game(s);
        return false;
    }
    if (gb_get_save_size_s(s->gb, &s->save_size) != 0) {
        s->save_size = 0;
    }
    if (s->save_size > 0) {
        s->cart_ram = heap_caps_calloc(1, s->save_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s->cart_ram) {
            snprintf(s->error_text, sizeof s->error_text, "Not enough memory for save RAM");
            free_game(s);
            return false;
        }
        char save_path[sizeof path + 5];
        snprintf(save_path, sizeof save_path, GB_ROM_DIR "/%s.sav", name);
        FILE *save = fopen(save_path, "rb");
        if (save) {
            fread(s->cart_ram, 1, s->save_size, save);
            fclose(save);
        }
    }
    time_t now = time(NULL);
    struct tm local_time;
    if (localtime_r(&now, &local_time)) {
        gb_set_rtc(s->gb, &local_time);
    }
    gb_init_lcd(s->gb, lcd_draw_line);
#if GB_AUDIO_ENABLED
    if (svc_audio_stream_open(78) == ESP_OK) {
        s->audio_stream_open = true;
    } else {
        ESP_LOGW(TAG, "Game Boy audio stream unavailable");
    }
#endif
    s->gb->direct.joypad = 0xFF;
    s->running = true;
    s->fatal_error = false;
    return true;
}

static void rom_clicked(lv_event_t *event)
{
    gameboy_rom_item_t *item = lv_event_get_user_data(event);
    gameboy_screen_t *s = item ? item->screen : NULL;
    if (!s || item->index >= s->rom_count) {
        return;
    }
    if (!load_game(s, s->rom_names[item->index])) {
        const char *message = s->error_text[0] ? s->error_text : "Could not load ROM";
        ui_toast_show(message, 0);
        return;
    }
    build_game_screen(s);
}

static void build_picker(gameboy_screen_t *s)
{
    lv_obj_clean(s->root);
    s->input = NULL;
    s->list = s3w_list_create(s->root);
    s3w_header_create(s->list, "Game Boy face");
    s->status = lv_label_create(s->list);
    lv_obj_set_width(s->status, LV_PCT(100));
    lv_label_set_long_mode(s->status, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(s->status, ui_color(UI_COLOR_TEXT_DIM), 0);
    s->rom_count = 0;
    if (!bsp_sdcard_present()) {
        lv_label_set_text(s->status, "Insert an SD card and add .gb files to /gb");
        return;
    }
    DIR *dir = opendir(GB_ROM_DIR);
    if (!dir) {
        lv_label_set_text(s->status, "Create /gb on the SD card, then add a Game Boy ROM");
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && s->rom_count < GB_MAX_ROMS) {
        if (!is_gb_name(entry->d_name)) {
            continue;
        }
        const size_t name_len = strnlen(entry->d_name, sizeof s->rom_names[0] - 1);
        if (name_len == 0 || name_len >= sizeof s->rom_names[0] - 1) {
            continue;
        }
        memcpy(s->rom_names[s->rom_count], entry->d_name, name_len);
        s->rom_names[s->rom_count][name_len] = '\0';
        s->items[s->rom_count].screen = s;
        s->items[s->rom_count].index = s->rom_count;
        lv_obj_t *row = s3w_list_add_row(s->list, NULL, s->rom_names[s->rom_count], "Play", NULL);
        lv_obj_add_event_cb(row, rom_clicked, LV_EVENT_CLICKED, &s->items[s->rom_count]);
        s->rom_count++;
    }
    closedir(dir);
    if (s->rom_count == 0) {
        lv_label_set_text(s->status, "No .gb files found in /gb");
    } else {
        lv_label_set_text_fmt(s->status, "%u Game Boy ROM%s on SD", (unsigned)s->rom_count,
                              s->rom_count == 1 ? "" : "s");
    }
}

static void emulator_timer(lv_timer_t *timer)
{
    gameboy_screen_t *s = lv_timer_get_user_data(timer);
    if (!s || !s->running || !s->gb) {
        return;
    }
    s->gb->direct.joypad = s->joypad;
    gb_run_frame(s->gb);
#if GB_AUDIO_ENABLED
    gameboy_audio_render(s);
#endif
    if (s->image) {
        lv_obj_invalidate(s->image);
    }
}

static void create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    gameboy_screen_t *s = ui_screen_state(screen);
    s->root = root;
    lv_obj_set_style_bg_color(root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    build_picker(s);
    ui_screen_timer_create(screen, emulator_timer, GB_FRAME_PERIOD_MS, s);
}

static void destroy(ui_screen_t *screen)
{
    free_game(ui_screen_state(screen));
}

static bool back(ui_screen_t *screen)
{
    gameboy_screen_t *s = ui_screen_state(screen);
    if (s->running) {
        free_game(s);
        build_picker(s);
        return true;
    }
    return false;
}

void gameboy_apps_init(void)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;
    ui_nav_register(&s_gameboy_screen);
}

static const screen_def_t s_gameboy_screen = {
    .id = "gameboy",
    .on_create = create,
    .on_destroy = destroy,
    .on_back = back,
    .flags = UI_SCREEN_KEEP_ON | UI_SCREEN_FULLSCREEN | UI_SCREEN_NO_SWIPE_BACK,
    .state_size = sizeof(gameboy_screen_t),
};
