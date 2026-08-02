#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BW_MEDIA_MIC     = 1u << 0,
    BW_MEDIA_SPEAKER = 1u << 1,
    BW_MEDIA_CAMERA  = 1u << 2,
    BW_MEDIA_ENCODER = 1u << 3,
} bw_media_resource_t;

typedef enum {
    BW_MEDIA_OWNER_NONE = 0,
    BW_MEDIA_OWNER_OBSERVER,
    BW_MEDIA_OWNER_RUNTIME,
    BW_MEDIA_OWNER_SELFTEST,
    BW_MEDIA_OWNER_EXTERNAL,
} bw_media_owner_t;

esp_err_t bw_media_arbiter_init(void);
esp_err_t bw_media_arbiter_acquire(uint32_t resources, bw_media_owner_t owner);
void bw_media_arbiter_release(uint32_t resources, bw_media_owner_t owner);
bool bw_media_arbiter_is_owned(uint32_t resource, bw_media_owner_t owner);
void bw_media_arbiter_set_observer_task(TaskHandle_t task);
bw_media_owner_t bw_media_arbiter_current_owner(void);
const char *bw_media_owner_name(bw_media_owner_t owner);

#ifdef __cplusplus
}
#endif
