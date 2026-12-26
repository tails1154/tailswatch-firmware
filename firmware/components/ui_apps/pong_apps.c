#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>

#include "pong_apps.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "ui_widgets.h"

#define PONG_BOARD_X 22
#define PONG_BOARD_Y 78
#define PONG_BOARD_W 366
#define PONG_BOARD_H 286
#define PONG_PADDLE_W 92
#define PONG_PADDLE_H 18
#define PONG_BALL 18
#define PONG_TICK_MS 33

typedef struct {
    lv_obj_t *board;
    lv_obj_t *player;
    lv_obj_t *opponent;
    lv_obj_t *ball;
    lv_obj_t *score;
    lv_obj_t *pause_label;
    float player_x;
    float opponent_x;
    float ball_x;
    float ball_y;
    float ball_vx;
    float ball_vy;
    int player_score;
    int opponent_score;
    int move;
    bool paused;
} pong_state_t;

static const screen_def_t s_pong_screen;

static float clamp_x(float x)
{
    const float max = PONG_BOARD_W - PONG_PADDLE_W;
    return x < 0 ? 0 : x > max ? max : x;
}

static void set_paddle(lv_obj_t *paddle, float x, int y)
{
    lv_obj_set_pos(paddle, (int32_t)x, y);
}

static void reset_ball(pong_state_t *s, int direction)
{
    s->ball_x = (PONG_BOARD_W - PONG_BALL) / 2.0f;
    s->ball_y = (PONG_BOARD_H - PONG_BALL) / 2.0f;
    s->ball_vx = direction < 0 ? -3.1f : 3.1f;
    s->ball_vy = direction < 0 ? -3.4f : 3.4f;
}

static void update_score(pong_state_t *s)
{
    char text[24];
    snprintf(text, sizeof text, "%d   :   %d", s->player_score, s->opponent_score);
    lv_label_set_text(s->score, text);
}

static bool overlaps(float ball_x, float paddle_x)
{
    return ball_x + PONG_BALL >= paddle_x && ball_x <= paddle_x + PONG_PADDLE_W;
}

static void score_point(pong_state_t *s, bool player_scored)
{
    if (player_scored) {
        s->player_score++;
        reset_ball(s, -1);
    } else {
        s->opponent_score++;
        reset_ball(s, 1);
    }
    update_score(s);
}

static void game_tick(lv_timer_t *timer)
{
    pong_state_t *s = lv_timer_get_user_data(timer);
    const float top_y = 20.0f;
    const float player_y = PONG_BOARD_H - 34.0f;

    if (s == NULL || s->paused) {
        return;
    }
    if (s->move != 0) {
        s->player_x = clamp_x(s->player_x + (float)s->move * 7.0f);
    }
    if (s->opponent_x + PONG_PADDLE_W / 2.0f < s->ball_x + PONG_BALL / 2.0f) {
        s->opponent_x += 3.5f;
    } else {
        s->opponent_x -= 3.5f;
    }
    s->opponent_x = clamp_x(s->opponent_x);

    s->ball_x += s->ball_vx;
    s->ball_y += s->ball_vy;
    if (s->ball_x <= 0 || s->ball_x >= PONG_BOARD_W - PONG_BALL) {
        s->ball_x = s->ball_x <= 0 ? 0 : PONG_BOARD_W - PONG_BALL;
        s->ball_vx = -s->ball_vx;
    }
    if (s->ball_vy < 0 && s->ball_y <= top_y + PONG_PADDLE_H &&
        s->ball_y >= top_y - PONG_BALL && overlaps(s->ball_x, s->opponent_x)) {
        const float offset = (s->ball_x + PONG_BALL / 2.0f) -
                             (s->opponent_x + PONG_PADDLE_W / 2.0f);
        s->ball_y = top_y + PONG_PADDLE_H;
        s->ball_vy = 3.4f;
        s->ball_vx = offset * 0.10f;
    }
    if (s->ball_vy > 0 && s->ball_y + PONG_BALL >= player_y &&
        s->ball_y <= player_y + PONG_PADDLE_H && overlaps(s->ball_x, s->player_x)) {
        const float offset = (s->ball_x + PONG_BALL / 2.0f) -
                             (s->player_x + PONG_PADDLE_W / 2.0f);
        s->ball_y = player_y - PONG_BALL;
        s->ball_vy = -3.4f;
        s->ball_vx = offset * 0.10f;
    }
    if (s->ball_y < -PONG_BALL) {
        score_point(s, true);
    } else if (s->ball_y > PONG_BOARD_H) {
        score_point(s, false);
    }

    set_paddle(s->player, s->player_x, (int)player_y);
    set_paddle(s->opponent, s->opponent_x, (int)top_y);
    lv_obj_set_pos(s->ball, (int32_t)s->ball_x, (int32_t)s->ball_y);
}

static void board_touch(lv_event_t *event)
{
    pong_state_t *s = lv_event_get_user_data(event);
    lv_indev_t *indev = lv_indev_active();
    lv_point_t point = {0, 0};

    if (s == NULL || indev == NULL) {
        return;
    }
    lv_indev_get_point(indev, &point);
    s->player_x = clamp_x((float)(point.x - PONG_BOARD_X) - PONG_PADDLE_W / 2.0f);
}

static void move_button_event(lv_event_t *event)
{
    pong_state_t *s = lv_event_get_user_data(event);
    const int direction = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(event));
    const lv_event_code_t code = lv_event_get_code(event);

    if (s == NULL) {
        return;
    }
    if (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING) {
        s->move = direction;
    } else if ((code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) && s->move == direction) {
        s->move = 0;
    }
}

static void toggle_pause(lv_event_t *event)
{
    pong_state_t *s = lv_event_get_user_data(event);
    if (s == NULL) {
        return;
    }
    s->paused = !s->paused;
    lv_label_set_text(s->pause_label, s->paused ? "Resume" : "Pause");
}

static lv_obj_t *control_button(lv_obj_t *parent, pong_state_t *s, const char *text,
                                int32_t x, int32_t y, int direction)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_size(button, 174, 64);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_style_radius(button, 24, 0);
    lv_obj_set_style_bg_color(button, ui_color(0x202126), 0);
    lv_obj_set_style_bg_color(button, ui_color(0x315F9B), LV_STATE_PRESSED);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, UI_FONT_BODY, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_center(label);
    s3w_add_selection_sound(button);
    lv_obj_set_user_data(button, (void *)(intptr_t)direction);
    lv_obj_add_event_cb(button, move_button_event, LV_EVENT_PRESSED, s);
    lv_obj_add_event_cb(button, move_button_event, LV_EVENT_PRESSING, s);
    lv_obj_add_event_cb(button, move_button_event, LV_EVENT_RELEASED, s);
    lv_obj_add_event_cb(button, move_button_event, LV_EVENT_PRESS_LOST, s);
    return button;
}

static void create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    pong_state_t *s = ui_screen_state(screen);
    lv_obj_set_style_bg_color(root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);

    lv_obj_t *title = lv_label_create(root);
    lv_label_set_text(title, "PONG");
    lv_obj_set_style_text_font(title, UI_FONT_TITLE, 0);
    lv_obj_set_style_text_color(title, ui_color(0x40C8E0), 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 24, 18);
    s->score = lv_label_create(root);
    lv_obj_set_style_text_font(s->score, UI_FONT_BODY, 0);
    lv_obj_set_style_text_color(s->score, lv_color_white(), 0);
    lv_obj_align(s->score, LV_ALIGN_TOP_MID, 0, 20);

    lv_obj_t *pause = lv_button_create(root);
    lv_obj_set_size(pause, 92, 48);
    lv_obj_align(pause, LV_ALIGN_TOP_RIGHT, -22, 14);
    lv_obj_set_style_radius(pause, 18, 0);
    lv_obj_set_style_bg_color(pause, ui_color(0x202126), 0);
    s->pause_label = lv_label_create(pause);
    lv_label_set_text(s->pause_label, "Pause");
    lv_obj_set_style_text_font(s->pause_label, UI_FONT_CAPTION, 0);
    lv_obj_set_style_text_color(s->pause_label, lv_color_white(), 0);
    lv_obj_center(s->pause_label);
    lv_obj_add_event_cb(pause, toggle_pause, LV_EVENT_CLICKED, s);
    s3w_add_selection_sound(pause);

    s->board = lv_obj_create(root);
    lv_obj_remove_style_all(s->board);
    lv_obj_set_size(s->board, PONG_BOARD_W, PONG_BOARD_H);
    lv_obj_set_pos(s->board, PONG_BOARD_X, PONG_BOARD_Y);
    lv_obj_set_style_radius(s->board, 26, 0);
    lv_obj_set_style_bg_color(s->board, ui_color(0x10131A), 0);
    lv_obj_set_style_bg_opa(s->board, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s->board, 2, 0);
    lv_obj_set_style_border_color(s->board, ui_color(0x315F9B), 0);
    lv_obj_remove_flag(s->board, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s->board, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s->board, board_touch, LV_EVENT_PRESSED, s);
    lv_obj_add_event_cb(s->board, board_touch, LV_EVENT_PRESSING, s);

    // Court divider: separate dashes make the play field readable on the AMOLED panel.
    for (int i = 0; i < 11; i++) {
        lv_obj_t *dash = lv_obj_create(s->board);
        lv_obj_remove_style_all(dash);
        lv_obj_set_size(dash, 4, 12);
        lv_obj_set_pos(dash, (PONG_BOARD_W - 4) / 2, 12 + i * 25);
        lv_obj_set_style_bg_color(dash, ui_color(0x315F9B), 0);
        lv_obj_set_style_bg_opa(dash, LV_OPA_70, 0);
        lv_obj_remove_flag(dash, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }

    s->opponent = lv_obj_create(s->board);
    s->player = lv_obj_create(s->board);
    s->ball = lv_obj_create(s->board);
    lv_obj_remove_style_all(s->opponent);
    lv_obj_remove_style_all(s->player);
    lv_obj_remove_style_all(s->ball);
    lv_obj_set_size(s->opponent, PONG_PADDLE_W, PONG_PADDLE_H);
    lv_obj_set_size(s->player, PONG_PADDLE_W, PONG_PADDLE_H);
    lv_obj_set_size(s->ball, PONG_BALL, PONG_BALL);
    lv_obj_set_style_radius(s->opponent, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_radius(s->player, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_radius(s->ball, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s->opponent, ui_color(0xBF5AF2), 0);
    lv_obj_set_style_bg_color(s->player, ui_color(0x40C8E0), 0);
    lv_obj_set_style_bg_color(s->ball, lv_color_white(), 0);

    s->player_x = (PONG_BOARD_W - PONG_PADDLE_W) / 2.0f;
    s->opponent_x = s->player_x;
    s->player_score = 0;
    s->opponent_score = 0;
    s->move = 0;
    s->paused = false;
    reset_ball(s, 1);
    update_score(s);
    set_paddle(s->player, s->player_x, PONG_BOARD_H - PONG_PADDLE_H - 16);
    set_paddle(s->opponent, s->opponent_x, 20);
    lv_obj_set_pos(s->ball, (int32_t)s->ball_x, (int32_t)s->ball_y);

    control_button(root, s, LV_SYMBOL_LEFT "  LEFT", 22, 404, -1);
    control_button(root, s, "RIGHT  " LV_SYMBOL_RIGHT, 214, 404, 1);
    ui_screen_timer_create(screen, game_tick, PONG_TICK_MS, s);
}

void pong_apps_init(void)
{
    static bool initialized;
    if (!initialized) {
        initialized = true;
        ui_nav_register(&s_pong_screen);
    }
}

static const screen_def_t s_pong_screen = {
    .id = "pong",
    .on_create = create,
    .flags = UI_SCREEN_KEEP_ON | UI_SCREEN_FULLSCREEN | UI_SCREEN_NO_SWIPE_BACK,
    .state_size = sizeof(pong_state_t),
};
