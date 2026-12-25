#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start polling the TailsWatch+ notification queue after Wi-Fi and the UI are ready. */
esp_err_t svc_notify_start(void);

#ifdef __cplusplus
}
#endif
