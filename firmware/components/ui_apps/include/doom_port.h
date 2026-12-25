#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "doomkeys.h"

#ifdef __cplusplus
extern "C" {
#endif

void doom_watch_port_init(void);
void doom_watch_port_deinit(void);
bool doom_watch_submit_key(bool pressed, unsigned char key);
void doom_watch_copy_frame(uint16_t *destination, size_t pixels);

#ifdef __cplusplus
}
#endif
