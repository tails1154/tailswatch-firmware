#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "calculator_apps.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "ui_widgets.h"

#define CALC_COLS 4
#define CALC_ROWS 5
#define CALC_LEFT 22
#define CALC_TOP 166
#define CALC_GAP 8
#define CALC_BUTTON_W 85
#define CALC_BUTTON_H 58
#define CALC_KEY_COUNT 19

typedef struct calculator_state calculator_state_t;

typedef struct {
    calculator_state_t *state;
    const char *key;
} calc_key_context_t;

struct calculator_state {
    lv_obj_t *display;
    lv_obj_t *expression;
    double accumulator;
    char pending;
    bool entering;
    bool error;
    char text[32];
    calc_key_context_t keys[CALC_KEY_COUNT];
};

static const screen_def_t s_calculator_screen;

static void show_value(calculator_state_t *state, double value)
{
    if (!isfinite(value) || fabs(value) > 999999999999.0) {
        snprintf(state->text, sizeof state->text, "Error");
        state->error = true;
    } else if (fabs(value) < 0.00000001) {
        snprintf(state->text, sizeof state->text, "0");
        state->error = false;
    } else {
        snprintf(state->text, sizeof state->text, "%.10g", value);
        state->error = false;
    }
    lv_label_set_text(state->display, state->text);
}

static bool read_value(const calculator_state_t *state, double *value)
{
    char *end = NULL;

    if (state->error || state->text[0] == '\0') {
        return false;
    }
    *value = strtod(state->text, &end);
    return end != NULL && *end == '\0' && isfinite(*value);
}

static double apply_operation(double left, double right, char op, bool *ok)
{
    *ok = true;
    switch (op) {
    case '+': return left + right;
    case '-': return left - right;
    case '*': return left * right;
    case '/':
        if (fabs(right) < 0.0000000001) {
            *ok = false;
            return 0;
        }
        return left / right;
    default: return right;
    }
}

static void set_expression(calculator_state_t *state, const char *text)
{
    lv_label_set_text(state->expression, text == NULL ? "" : text);
}

static void clear_calculator(calculator_state_t *state)
{
    state->accumulator = 0;
    state->pending = 0;
    state->entering = false;
    state->error = false;
    snprintf(state->text, sizeof state->text, "0");
    lv_label_set_text(state->display, state->text);
    set_expression(state, "");
}

static void press_digit(calculator_state_t *state, char digit)
{
    size_t length;

    if (state->error || !state->entering) {
        state->error = false;
        state->entering = true;
        state->text[0] = digit;
        state->text[1] = '\0';
    } else if (strcmp(state->text, "0") == 0) {
        state->text[0] = digit;
        state->text[1] = '\0';
    } else if ((length = strlen(state->text)) < sizeof state->text - 1) {
        state->text[length] = digit;
        state->text[length + 1] = '\0';
    }
    lv_label_set_text(state->display, state->text);
}

static void press_decimal(calculator_state_t *state)
{
    size_t length;

    if (state->error || !state->entering) {
        state->error = false;
        state->entering = true;
        snprintf(state->text, sizeof state->text, "0.");
    } else if (strchr(state->text, '.') == NULL &&
               (length = strlen(state->text)) < sizeof state->text - 1) {
        state->text[length] = '.';
        state->text[length + 1] = '\0';
    }
    lv_label_set_text(state->display, state->text);
}

static void press_backspace(calculator_state_t *state)
{
    size_t length;

    if (!state->entering || state->error) {
        return;
    }
    length = strlen(state->text);
    if (length > 1) {
        state->text[length - 1] = '\0';
    } else {
        snprintf(state->text, sizeof state->text, "0");
    }
    lv_label_set_text(state->display, state->text);
}

static void press_percent(calculator_state_t *state)
{
    double value;

    if (read_value(state, &value)) {
        show_value(state, value / 100.0);
        state->entering = true;
    }
}

static void press_operator(calculator_state_t *state, char op)
{
    double value;

    if (!read_value(state, &value)) {
        clear_calculator(state);
        return;
    }
    if (state->pending && state->entering) {
        bool ok;
        state->accumulator = apply_operation(state->accumulator, value, state->pending, &ok);
        if (!ok) {
            show_value(state, NAN);
            set_expression(state, "Cannot divide by zero");
            state->pending = 0;
            return;
        }
        show_value(state, state->accumulator);
    } else {
        state->accumulator = value;
    }
    state->pending = op;
    state->entering = false;
    char expression[48];
    snprintf(expression, sizeof expression, "%.10g %c", state->accumulator, op);
    set_expression(state, expression);
}

static void press_equals(calculator_state_t *state)
{
    double value;
    bool ok;

    if (!state->pending || !read_value(state, &value)) {
        return;
    }
    value = apply_operation(state->accumulator, value, state->pending, &ok);
    if (!ok) {
        show_value(state, NAN);
        set_expression(state, "Cannot divide by zero");
    } else {
        show_value(state, value);
        state->accumulator = value;
        set_expression(state, "");
    }
    state->pending = 0;
    state->entering = false;
}

static void handle_key(calculator_state_t *state, const char *key)
{
    if (key[0] >= '0' && key[0] <= '9' && key[1] == '\0') {
        press_digit(state, key[0]);
    } else if (strcmp(key, ".") == 0) {
        press_decimal(state);
    } else if (strcmp(key, "=") == 0) {
        press_equals(state);
    } else if (strcmp(key, "C") == 0) {
        clear_calculator(state);
    } else if (strcmp(key, "DEL") == 0) {
        press_backspace(state);
    } else if (strcmp(key, "%") == 0) {
        press_percent(state);
    } else {
        press_operator(state, key[0]);
    }
}

static void calculator_key_clicked(lv_event_t *event)
{
    const calc_key_context_t *context = lv_event_get_user_data(event);

    if (context != NULL && context->state != NULL && context->key != NULL) {
        handle_key(context->state, context->key);
    }
}

static lv_obj_t *create_key(lv_obj_t *parent, calc_key_context_t *context,
                            const char *label, int32_t x, int32_t y, uint32_t color)
{
    lv_obj_t *button = lv_obj_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_size(button, CALC_BUTTON_W, CALC_BUTTON_H);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_style_radius(button, 22, 0);
    lv_obj_set_style_bg_color(button, ui_color(color), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(button, ui_color(0xFFFFFF), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(button, LV_OPA_30, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(button, 1, 0);
    lv_obj_set_style_border_color(button, ui_color(0xFFFFFF), 0);
    lv_obj_set_style_border_opa(button, LV_OPA_20, 0);
    lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *text = lv_label_create(button);
    lv_label_set_text(text, label);
    lv_obj_set_style_text_font(text, UI_FONT_BODY, 0);
    lv_obj_set_style_text_color(text, lv_color_white(), 0);
    lv_obj_center(text);
    s3w_add_selection_sound(button);
    lv_obj_add_event_cb(button, calculator_key_clicked, LV_EVENT_CLICKED, context);
    return button;
}

static void create(ui_screen_t *screen, lv_obj_t *root, const void *args)
{
    (void)args;
    calculator_state_t *state = ui_screen_state(screen);
    state->display = lv_label_create(root);
    state->expression = lv_label_create(root);
    lv_obj_set_size(state->expression, 360, 30);
    lv_obj_set_pos(state->expression, 24, 20);
    lv_obj_set_style_text_font(state->expression, UI_FONT_CAPTION, 0);
    lv_obj_set_style_text_color(state->expression, ui_color(UI_COLOR_TEXT_DIM), 0);
    lv_label_set_long_mode(state->expression, LV_LABEL_LONG_DOT);
    lv_obj_set_size(state->display, 362, 86);
    lv_obj_set_pos(state->display, 24, 50);
    lv_obj_set_style_text_font(state->display, UI_FONT_TITLE, 0);
    lv_obj_set_style_text_color(state->display, lv_color_white(), 0);
    lv_obj_set_style_text_align(state->display, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(state->display, LV_LABEL_LONG_DOT);
    clear_calculator(state);

    static const char *const keys[CALC_ROWS][CALC_COLS] = {
        {"C", "DEL", "%", "/"},
        {"7", "8", "9", "*"},
        {"4", "5", "6", "-"},
        {"1", "2", "3", "+"},
        {"0", ".", "=", NULL},
    };
    for (int row = 0; row < CALC_ROWS; row++) {
        for (int col = 0; col < CALC_COLS; col++) {
            const char *key = keys[row][col];
            if (key == NULL) {
                continue;
            }
            const bool operator_key = strchr("/*-+", key[0]) != NULL || strcmp(key, "=") == 0;
            const bool utility_key = strcmp(key, "C") == 0 || strcmp(key, "DEL") == 0 ||
                                     strcmp(key, "%") == 0;
            const uint32_t color = operator_key ? 0x315F9B : utility_key ? 0x3A3A42 : 0x202126;
            calc_key_context_t *context = &state->keys[row * CALC_COLS + col];
            context->state = state;
            context->key = key;
            create_key(root, context, key,
                       CALC_LEFT + col * (CALC_BUTTON_W + CALC_GAP),
                       CALC_TOP + row * (CALC_BUTTON_H + CALC_GAP), color);
        }
    }
}

static bool back(ui_screen_t *screen)
{
    (void)screen;
    return false;
}

void calculator_apps_init(void)
{
    static bool initialized;

    if (!initialized) {
        initialized = true;
        ui_nav_register(&s_calculator_screen);
    }
}

static const screen_def_t s_calculator_screen = {
    .id = "calculator",
    .on_create = create,
    .on_back = back,
    .flags = UI_SCREEN_FULLSCREEN,
    .state_size = sizeof(calculator_state_t),
};
