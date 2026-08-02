#include "bw_media_arbiter.h"

#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/semphr.h"

static const char *TAG = "bw_media";
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_buf;
static TaskHandle_t s_observer_task;
static bw_media_owner_t s_owner[4];
static uint16_t s_refs[4];

static int resource_index(uint32_t bit)
{
    switch (bit) {
    case BW_MEDIA_MIC: return 0;
    case BW_MEDIA_SPEAKER: return 1;
    case BW_MEDIA_CAMERA: return 2;
    case BW_MEDIA_ENCODER: return 3;
    default: return -1;
    }
}

const char *bw_media_owner_name(bw_media_owner_t owner)
{
    switch (owner) {
    case BW_MEDIA_OWNER_OBSERVER: return "observer";
    case BW_MEDIA_OWNER_RUNTIME: return "runtime";
    case BW_MEDIA_OWNER_SELFTEST: return "selftest";
    case BW_MEDIA_OWNER_EXTERNAL: return "external";
    default: return "none";
    }
}

esp_err_t bw_media_arbiter_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
    }
    return s_lock ? ESP_OK : ESP_ERR_NO_MEM;
}

void bw_media_arbiter_set_observer_task(TaskHandle_t task)
{
    s_observer_task = task;
}

bw_media_owner_t bw_media_arbiter_current_owner(void)
{
    return s_observer_task && xTaskGetCurrentTaskHandle() == s_observer_task
        ? BW_MEDIA_OWNER_OBSERVER : BW_MEDIA_OWNER_EXTERNAL;
}

esp_err_t bw_media_arbiter_acquire(uint32_t resources, bw_media_owner_t owner)
{
    if (!resources || owner == BW_MEDIA_OWNER_NONE) return ESP_ERR_INVALID_ARG;
    ESP_RETURN_ON_ERROR(bw_media_arbiter_init(), TAG, "arbiter init failed");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (uint32_t bit = 1; bit <= BW_MEDIA_ENCODER; bit <<= 1) {
        if (!(resources & bit)) continue;
        int index = resource_index(bit);
        if (index < 0 || (s_owner[index] != BW_MEDIA_OWNER_NONE && s_owner[index] != owner)) {
            ESP_LOGW(TAG, "[BW-MEDIA] acquire rejected resource=0x%lx owner=%s held_by=%s",
                     (unsigned long)bit, bw_media_owner_name(owner),
                     index >= 0 ? bw_media_owner_name(s_owner[index]) : "invalid");
            xSemaphoreGive(s_lock);
            return ESP_ERR_INVALID_STATE;
        }
    }
    for (uint32_t bit = 1; bit <= BW_MEDIA_ENCODER; bit <<= 1) {
        if (!(resources & bit)) continue;
        int index = resource_index(bit);
        s_owner[index] = owner;
        s_refs[index]++;
    }
    ESP_LOGI(TAG, "[BW-MEDIA] acquired resources=0x%lx owner=%s", (unsigned long)resources, bw_media_owner_name(owner));
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

void bw_media_arbiter_release(uint32_t resources, bw_media_owner_t owner)
{
    if (!s_lock || !resources || owner == BW_MEDIA_OWNER_NONE) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (uint32_t bit = 1; bit <= BW_MEDIA_ENCODER; bit <<= 1) {
        if (!(resources & bit)) continue;
        int index = resource_index(bit);
        if (index >= 0 && s_owner[index] == owner && s_refs[index] > 0) {
            if (--s_refs[index] == 0) s_owner[index] = BW_MEDIA_OWNER_NONE;
        }
    }
    ESP_LOGI(TAG, "[BW-MEDIA] released resources=0x%lx owner=%s", (unsigned long)resources, bw_media_owner_name(owner));
    xSemaphoreGive(s_lock);
}

bool bw_media_arbiter_is_owned(uint32_t resource, bw_media_owner_t owner)
{
    int index = resource_index(resource);
    if (!s_lock || index < 0) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool result = s_owner[index] == owner;
    xSemaphoreGive(s_lock);
    return result;
}
