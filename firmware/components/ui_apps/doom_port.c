#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include "doomgeneric.h"
#include "doom_port.h"
#include "d_event.h"

/* The watch injects events directly through doom_watch_submit_key(). Keep
 * the engine's legacy keyboard configuration symbols available without
 * pulling in the desktop AT-keyboard backend. */
int vanilla_keyboard_mapping = 1;

void I_InitInput(void)
{
}

#define DOOM_FRAME_PIXELS ((size_t)DOOMGENERIC_RESX * DOOMGENERIC_RESY)
#define DOOM_INPUT_QUEUE_LENGTH 48

typedef struct {
    bool pressed;
    unsigned char key;
} doom_key_event_t;

static QueueHandle_t s_key_queue;
static SemaphoreHandle_t s_frame_lock;
static uint16_t *s_frame;

void I_GetEvent(void)
{
    event_t event;
    int pressed;
    unsigned char key;

    while (DG_GetKey(&pressed, &key)) {
        event.type = pressed ? ev_keydown : ev_keyup;
        event.data1 = key;
        event.data2 = pressed && key < 128 ? key : 0;
        event.data3 = 0;
        event.data4 = 0;
        D_PostEvent(&event);
    }
}

void DG_Init(void)
{
    doom_watch_port_init();
}

void DG_DrawFrame(void)
{
    if (!s_frame || !s_frame_lock || !DG_ScreenBuffer) {
        return;
    }
    if (xSemaphoreTake(s_frame_lock, pdMS_TO_TICKS(40)) == pdTRUE) {
        /* -gfxmode rgb565 makes i_video.c write the native RGB565 frame. */
        memcpy(s_frame, DG_ScreenBuffer, DOOM_FRAME_PIXELS * sizeof(uint16_t));
        xSemaphoreGive(s_frame_lock);
    }
}

void DG_SleepMs(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

uint32_t DG_GetTicksMs(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

int DG_GetKey(int *pressed, unsigned char *key)
{
    doom_key_event_t event;
    if (!s_key_queue || !pressed || !key || xQueueReceive(s_key_queue, &event, 0) != pdTRUE) {
        return 0;
    }
    *pressed = event.pressed ? 1 : 0;
    *key = event.key;
    return 1;
}

void DG_SetWindowTitle(const char *title)
{
    (void)title;
}

void doom_watch_port_init(void)
{
    if (!s_key_queue) {
        s_key_queue = xQueueCreate(DOOM_INPUT_QUEUE_LENGTH, sizeof(doom_key_event_t));
    }
    if (!s_frame_lock) {
        s_frame_lock = xSemaphoreCreateMutex();
    }
    if (!s_frame) {
        s_frame = heap_caps_malloc(DOOM_FRAME_PIXELS * sizeof(uint16_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_frame) {
            memset(s_frame, 0, DOOM_FRAME_PIXELS * sizeof(uint16_t));
        }
    }
}

void doom_watch_port_deinit(void)
{
    if (s_key_queue) {
        vQueueDelete(s_key_queue);
        s_key_queue = NULL;
    }
    if (s_frame_lock) {
        vSemaphoreDelete(s_frame_lock);
        s_frame_lock = NULL;
    }
    free(s_frame);
    s_frame = NULL;
}

bool doom_watch_submit_key(bool pressed, unsigned char key)
{
    doom_key_event_t event = {.pressed = pressed, .key = key};
    return s_key_queue && xQueueSend(s_key_queue, &event, 0) == pdTRUE;
}

void doom_watch_copy_frame(uint16_t *destination, size_t pixels)
{
    if (!destination || !s_frame || !s_frame_lock || pixels < DOOM_FRAME_PIXELS) {
        return;
    }
    if (xSemaphoreTake(s_frame_lock, 0) == pdTRUE) {
        memcpy(destination, s_frame, DOOM_FRAME_PIXELS * sizeof(uint16_t));
        xSemaphoreGive(s_frame_lock);
    }
}
