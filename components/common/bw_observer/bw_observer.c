#include "bw_observer.h"
#include "bw_media_arbiter.h"
#include "bw_observer_private.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <string.h>
#include <time.h>

#include "cap_lua.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lauxlib.h"
#include "lua.h"
#include "sdkconfig.h"

static const char *TAG = "bw_observer";
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_buf;
static bw_observer_config_t s_config;
static char s_data_root[160];
static char s_base_url[256];
static char s_token[160];
static char s_device_id[64];
static bw_observer_status_t s_status;
static uint32_t s_pending_audio[CONFIG_BW_OBSERVER_AUDIO_CACHE_SEGMENTS];
static uint32_t s_pending_images[CONFIG_BW_OBSERVER_IMAGE_CACHE_FRAMES];

static int64_t now_ms(void)
{
    time_t wall = time(NULL);
    if (wall >= 1577836800) return (int64_t)wall * 1000;
    return esp_timer_get_time() / 1000;
}

static const char *state_name(bw_observer_state_t state)
{
    switch (state) {
    case BW_OBSERVER_IDLE: return "IDLE";
    case BW_OBSERVER_ARMING: return "ARMING";
    case BW_OBSERVER_RECORDING: return "RECORDING";
    case BW_OBSERVER_DEGRADED: return "DEGRADED";
    case BW_OBSERVER_FINALIZING: return "FINALIZING";
    case BW_OBSERVER_ANALYZING: return "ANALYZING";
    case BW_OBSERVER_SAVED: return "SAVED";
    case BW_OBSERVER_ANALYSIS_PENDING: return "ANALYSIS_PENDING";
    default: return "ERROR";
    }
}

static void transition_locked(bw_observer_state_t state, const char *reason)
{
    ESP_LOGI(TAG, "[BW-OBS] transition %s -> %s reason=%s",
             state_name(s_status.state), state_name(state), reason ? reason : "none");
    s_status.state = state;
}

static void set_error_locked(const char *error)
{
    strlcpy(s_status.last_error, error ? error : "unknown", sizeof(s_status.last_error));
    transition_locked(BW_OBSERVER_ERROR, s_status.last_error);
}

static void pending_update_locked(const char *kind, uint32_t sequence, bool pending)
{
    uint32_t *slots = NULL;
    size_t count = 0;
    if (strcmp(kind, "audio") == 0) {
        slots = s_pending_audio;
        count = sizeof(s_pending_audio) / sizeof(s_pending_audio[0]);
    } else if (strcmp(kind, "image") == 0) {
        slots = s_pending_images;
        count = sizeof(s_pending_images) / sizeof(s_pending_images[0]);
    } else {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        if (slots[i] == sequence) {
            if (!pending) {
                slots[i] = 0;
                if (s_status.pending_uploads > 0) s_status.pending_uploads--;
            }
            return;
        }
    }
    if (!pending) return;
    for (size_t i = 0; i < count; i++) {
        if (slots[i] == 0) {
            slots[i] = sequence;
            s_status.pending_uploads++;
            return;
        }
    }
    ESP_LOGE(TAG, "[BW-UPLOAD] pending tracker full kind=%s seq=%lu", kind, (unsigned long)sequence);
}

static void make_identity(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_device_id, sizeof(s_device_id), "cores3_%02x%02x%02x", mac[3], mac[4], mac[5]);
}

static void release_observer_resources(void)
{
    bw_media_arbiter_release(BW_MEDIA_MIC | BW_MEDIA_SPEAKER | BW_MEDIA_CAMERA | BW_MEDIA_ENCODER,
                             BW_MEDIA_OWNER_OBSERVER);
    bw_media_arbiter_set_observer_task(NULL);
}

esp_err_t bw_observer_init(const bw_observer_config_t *config)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "state mutex unavailable");
    ESP_RETURN_ON_ERROR(bw_media_arbiter_init(), TAG, "media arbiter init failed");
    memset(&s_status, 0, sizeof(s_status));
    s_status.state = BW_OBSERVER_IDLE;
    s_status.requested_retention_hours = -1;
    strlcpy(s_data_root, config && config->data_root ? config->data_root : "/fatfs", sizeof(s_data_root));
    strlcpy(s_base_url, config && config->adapter_base_url ? config->adapter_base_url : CONFIG_BW_OBSERVER_ADAPTER_BASE_URL,
            sizeof(s_base_url));
    strlcpy(s_token, config && config->device_token ? config->device_token : CONFIG_BW_OBSERVER_ADAPTER_TOKEN,
            sizeof(s_token));
    s_config.data_root = s_data_root;
    s_config.adapter_base_url = s_base_url;
    s_config.device_token = s_token;
    s_config.default_retention_hours = config ? config->default_retention_hours : CONFIG_BW_OBSERVER_DEFAULT_RETENTION_HOURS;
    s_config.max_retention_hours = config ? config->max_retention_hours : CONFIG_BW_OBSERVER_MAX_RETENTION_HOURS;
    make_identity();
    /* Privacy invariant: capture never auto-resumes after reboot. Recovery is upload-only. */
    ESP_LOGI(TAG, "[BW-OBS] initialized device_id=%s adapter=%s token=%s; capture never auto-resumes after reboot",
             s_device_id, s_base_url, s_token[0] ? "configured" : "not-configured");
    ESP_LOGI(TAG, "[BW-MEDIA] arbiter initialized lock_order=state>arbiter>device>file");
    ESP_LOGI(TAG, "[BW-AUDIO] observer segment_seconds=%d", CONFIG_BW_OBSERVER_AUDIO_SEGMENT_SECONDS);
    ESP_LOGI(TAG, "[BW-CAMERA] observer interval_seconds=%d", CONFIG_BW_OBSERVER_IMAGE_INTERVAL_SECONDS);
    ESP_LOGI(TAG, "[BW-UPLOAD] spool audio_limit=%d image_limit=%d",
             CONFIG_BW_OBSERVER_AUDIO_CACHE_SEGMENTS, CONFIG_BW_OBSERVER_IMAGE_CACHE_FRAMES);
    ESP_LOGI(TAG, "[BW-RETENTION] default_h=%d max_h=%d",
             s_config.default_retention_hours, s_config.max_retention_hours);
    return bw_observer_register_lua_module();
}

esp_err_t bw_observer_start(int requested_retention_hours, bool explicit_local_confirmation)
{
    if (!explicit_local_confirmation) {
        ESP_LOGW(TAG, "[BW-OBS] start rejected: explicit local confirmation required");
        return ESP_ERR_INVALID_STATE;
    }
    if (requested_retention_hours < -1 || requested_retention_hours > s_config.max_retention_hours) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status.state != BW_OBSERVER_IDLE) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    memset(&s_status, 0, sizeof(s_status));
    memset(s_pending_audio, 0, sizeof(s_pending_audio));
    memset(s_pending_images, 0, sizeof(s_pending_images));
    s_status.state = BW_OBSERVER_IDLE;
    s_status.requested_retention_hours = requested_retention_hours;
    transition_locked(BW_OBSERVER_ARMING, "explicit_local_confirmation");
    bw_media_arbiter_set_observer_task(xTaskGetCurrentTaskHandle());
    xSemaphoreGive(s_lock);

    /* Fixed lock order: state lock -> media-arbiter lock -> device handle -> file handle. */
    esp_err_t err = bw_media_arbiter_acquire(
        BW_MEDIA_MIC | BW_MEDIA_SPEAKER | BW_MEDIA_CAMERA | BW_MEDIA_ENCODER,
        BW_MEDIA_OWNER_OBSERVER);
    if (err != ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        set_error_locked("media resources busy");
        transition_locked(BW_OBSERVER_IDLE, "arming_failed");
        xSemaphoreGive(s_lock);
        bw_media_arbiter_set_observer_task(NULL);
        return err;
    }

    char capture_id[sizeof(s_status.capture_id)] = {0};
    snprintf(capture_id, sizeof(capture_id), "obs_%s_%lld_%08lx",
             s_device_id,
             (long long)(esp_timer_get_time() / 1000),
             (unsigned long)esp_random());
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_status.capture_id, capture_id, sizeof(s_status.capture_id));
    xSemaphoreGive(s_lock);

    bool spool_created = false;
    int effective = 0;
    err = bw_observer_spool_init(s_data_root, capture_id);
    if (err == ESP_OK) {
        spool_created = true;
        err = bw_observer_http_create_session(s_base_url, s_token, s_device_id, capture_id,
                                              requested_retention_hours, &effective);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (err != ESP_OK) {
        set_error_locked("adapter session create failed");
        transition_locked(BW_OBSERVER_IDLE, "arming_failed");
        xSemaphoreGive(s_lock);
        if (spool_created) {
            (void)bw_observer_spool_cleanup_session(s_data_root, capture_id);
        }
        release_observer_resources();
        return err;
    }
    s_status.effective_retention_hours = effective;
    transition_locked(BW_OBSERVER_RECORDING, "preflight_ok");
    ESP_LOGI(TAG, "[BW-RETENTION] requested_h=%d effective_h=%d policy=v1",
             requested_retention_hours, s_status.effective_retention_hours);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t bw_observer_request_stop(void)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status.state != BW_OBSERVER_RECORDING && s_status.state != BW_OBSERVER_DEGRADED) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_status.stop_requested = true;
    ESP_LOGI(TAG, "[BW-OBS] stop requested source=touch_button");
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

bool bw_observer_should_stop(void)
{
    if (!s_lock) return true;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool stop = s_status.stop_requested;
    xSemaphoreGive(s_lock);
    return stop;
}

esp_err_t bw_observer_next_path(const char *kind, uint32_t sequence, char *out_path, size_t out_size)
{
    char capture_id[sizeof(s_status.capture_id)] = {0};
    if (sequence == 0) return ESP_ERR_INVALID_ARG;
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(capture_id, s_status.capture_id, sizeof(capture_id));
    xSemaphoreGive(s_lock);
    if (!capture_id[0]) return ESP_ERR_INVALID_STATE;
    bw_observer_spool_stats_t spool = {0};
    esp_err_t capacity_err = bw_observer_spool_preflight(s_data_root, kind, &spool);
    if (capacity_err != ESP_OK) {
        ESP_LOGW(TAG, "[BW-SPOOL] next path rejected kind=%s seq=%lu bytes=%llu files=%lu free=%llu err=%s",
                 kind,
                 (unsigned long)sequence,
                 (unsigned long long)spool.bytes,
                 (unsigned long)spool.file_count,
                 (unsigned long long)spool.free_bytes,
                 esp_err_to_name(capacity_err));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_status.state == BW_OBSERVER_RECORDING) transition_locked(BW_OBSERVER_DEGRADED, "spool_capacity");
        strlcpy(s_status.last_error, "observer spool capacity reached", sizeof(s_status.last_error));
        xSemaphoreGive(s_lock);
        return capacity_err;
    }
    return bw_observer_spool_path(s_data_root, capture_id, kind, sequence, out_path, out_size);
}

esp_err_t bw_observer_upload_file(const char *kind, uint32_t sequence, const char *path,
                                  int64_t timestamp_ms, uint32_t duration_ms)
{
    char capture_id[sizeof(s_status.capture_id)] = {0};
    if (!kind || !path || sequence == 0 || !s_lock) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(capture_id, s_status.capture_id, sizeof(capture_id));
    xSemaphoreGive(s_lock);
    if (!capture_id[0]) return ESP_ERR_INVALID_STATE;

    esp_err_t meta_err = bw_observer_spool_write_meta(path, timestamp_ms, duration_ms);
    if (meta_err != ESP_OK) {
        ESP_LOGE(TAG, "[BW-UPLOAD] failed to persist retry metadata kind=%s seq=%lu err=%s",
                 kind, (unsigned long)sequence, esp_err_to_name(meta_err));
        return meta_err;
    }
    esp_err_t err = bw_observer_http_upload_file(s_base_url, s_token, capture_id,
                                                 kind, sequence, path, timestamp_ms, duration_ms);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (err == ESP_OK) {
        if (strcmp(kind, "audio") == 0) s_status.audio_segments++;
        else s_status.image_frames++;
        pending_update_locked(kind, sequence, false);
        if (s_status.state == BW_OBSERVER_DEGRADED) transition_locked(BW_OBSERVER_RECORDING, "upload_recovered");
        (void)bw_observer_spool_remove(path);
    } else {
        pending_update_locked(kind, sequence, true);
        if (s_status.state == BW_OBSERVER_RECORDING) transition_locked(BW_OBSERVER_DEGRADED, "upload_failed");
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t bw_observer_finish(void)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status.state != BW_OBSERVER_RECORDING && s_status.state != BW_OBSERVER_DEGRADED) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    transition_locked(BW_OBSERVER_FINALIZING, "user_stop");
    char capture_id[sizeof(s_status.capture_id)];
    strlcpy(capture_id, s_status.capture_id, sizeof(capture_id));
    const uint32_t pending_uploads = s_status.pending_uploads;
    const int64_t stopped_at_ms = now_ms();
    xSemaphoreGive(s_lock);

    /* Persist stop intent before network I/O. A reboot only resumes upload/finalize, never capture. */
    esp_err_t manifest_err = bw_observer_spool_mark_stop_pending(
        s_data_root, capture_id, stopped_at_ms);
    if (manifest_err != ESP_OK) {
        ESP_LOGE(TAG, "[BW-UPLOAD] failed to persist stop intent capture_id=%s err=%s",
                 capture_id, esp_err_to_name(manifest_err));
    }

    esp_err_t err = ESP_OK;
    if (pending_uploads == 0 && manifest_err == ESP_OK) {
        err = bw_observer_http_stop_session(s_base_url, s_token, capture_id, stopped_at_ms);
        if (err == ESP_OK) (void)bw_observer_spool_cleanup_session(s_data_root, capture_id);
    } else {
        ESP_LOGW(TAG, "[BW-UPLOAD] finalize deferred capture_id=%s pending=%lu",
                 capture_id, (unsigned long)pending_uploads);
    }

    release_observer_resources();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (err == ESP_OK && pending_uploads == 0 && manifest_err == ESP_OK) {
        transition_locked(BW_OBSERVER_ANALYZING, "adapter_accepted_stop");
        ESP_LOGI(TAG, "[BW-EVENT] analysis scheduled capture_id=%s", capture_id);
        ESP_LOGI(TAG, "[BW-MEM] observer memory pending capture_id=%s", capture_id);
        transition_locked(BW_OBSERVER_IDLE, "media_released");
    } else {
        transition_locked(BW_OBSERVER_ANALYSIS_PENDING, "upload_or_stop_retry_pending");
        transition_locked(BW_OBSERVER_IDLE, "media_released_pending_recovery");
    }
    s_status.stop_requested = false;
    xSemaphoreGive(s_lock);
    return manifest_err != ESP_OK ? manifest_err : ESP_OK;
}

static bool has_extension(const char *name, const char *extension)
{
    const size_t name_len = strlen(name);
    const size_t ext_len = strlen(extension);
    return name_len > ext_len && strcmp(name + name_len - ext_len, extension) == 0;
}

static esp_err_t recover_kind(const char *capture_id, const char *kind, const char *extension,
                              uint32_t *recovered, uint32_t *remaining)
{
    char directory[384];
    snprintf(directory, sizeof(directory), "%s/bw_observer/%s/%s", s_data_root, capture_id, kind);
    DIR *dir = opendir(directory);
    if (!dir) return errno == ENOENT ? ESP_OK : ESP_FAIL;
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.' || !has_extension(entry->d_name, extension)) continue;
        char path[448];
        const size_t directory_len = strlen(directory);
        const size_t entry_name_len = strnlen(entry->d_name, sizeof(entry->d_name));
        if (directory_len + 1 + entry_name_len >= sizeof(path)) {
            ESP_LOGW(TAG, "[BW-UPLOAD] ignoring overlong spool path");
            (*remaining)++;
            continue;
        }
        memcpy(path, directory, directory_len);
        path[directory_len] = '/';
        memcpy(path + directory_len + 1, entry->d_name, entry_name_len + 1);
        char sequence_text[32] = {0};
        const char *dot = strrchr(entry->d_name, '.');
        const size_t digits = dot ? (size_t)(dot - entry->d_name) : 0;
        if (digits == 0 || digits >= sizeof(sequence_text)) {
            (*remaining)++;
            continue;
        }
        memcpy(sequence_text, entry->d_name, digits);
        const uint32_t sequence = (uint32_t)strtoul(sequence_text, NULL, 10);
        if (sequence == 0) {
            ESP_LOGW(TAG, "[BW-UPLOAD] ignoring invalid zero sequence file=%s", path);
            (*remaining)++;
            continue;
        }
        int64_t timestamp_ms = 0;
        uint32_t duration_ms = strcmp(kind, "audio") == 0
            ? CONFIG_BW_OBSERVER_AUDIO_SEGMENT_SECONDS * 1000U : 0;
        if (bw_observer_spool_read_meta(path, &timestamp_ms, &duration_ms) != ESP_OK) {
            struct stat statbuf = {0};
            if (stat(path, &statbuf) == 0 && statbuf.st_mtime >= 1577836800) {
                timestamp_ms = (int64_t)statbuf.st_mtime * 1000;
            } else {
                timestamp_ms = now_ms();
            }
            (void)bw_observer_spool_write_meta(path, timestamp_ms, duration_ms);
        }
        esp_err_t err = bw_observer_http_upload_file(
            s_base_url, s_token, capture_id, kind, sequence, path, timestamp_ms, duration_ms);
        if (err == ESP_OK) {
            (void)bw_observer_spool_remove(path);
            (*recovered)++;
        } else {
            (*remaining)++;
        }
    }
    closedir(dir);
    return ESP_OK;
}

esp_err_t bw_observer_recover_pending(uint32_t *out_recovered, uint32_t *out_remaining)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool idle = s_status.state == BW_OBSERVER_IDLE;
    xSemaphoreGive(s_lock);
    if (!idle) return ESP_ERR_INVALID_STATE;

    uint32_t recovered = 0;
    uint32_t remaining = 0;
    char root[256];
    snprintf(root, sizeof(root), "%s/bw_observer", s_data_root);
    DIR *dir = opendir(root);
    if (!dir) {
        if (out_recovered) *out_recovered = 0;
        if (out_remaining) *out_remaining = 0;
        return errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        const char *capture_id = entry->d_name;
        uint32_t session_recovered = 0;
        uint32_t session_remaining = 0;
        ESP_LOGI(TAG, "[BW-UPLOAD] recovery scan capture_id=%s", capture_id);
        esp_err_t scan_err = recover_kind(
            capture_id, "audio", ".aac", &session_recovered, &session_remaining);
        if (scan_err == ESP_OK) {
            scan_err = recover_kind(
                capture_id, "image", ".jpg", &session_recovered, &session_remaining);
        }
        if (scan_err != ESP_OK) {
            ESP_LOGE(TAG, "[BW-UPLOAD] recovery scan failed capture_id=%s err=%s",
                     capture_id, esp_err_to_name(scan_err));
            session_remaining++;
        }
        recovered += session_recovered;
        remaining += session_remaining;
        if (session_remaining == 0) {
            bool stop_pending = false;
            int64_t stopped_at_ms = 0;
            if (bw_observer_spool_read_manifest(s_data_root, capture_id, &stop_pending, &stopped_at_ms) == ESP_OK
                    && stop_pending) {
                if (stopped_at_ms < 1577836800000LL) stopped_at_ms = now_ms();
                esp_err_t stop_err = bw_observer_http_stop_session(
                    s_base_url, s_token, capture_id, stopped_at_ms);
                if (stop_err == ESP_OK) {
                    (void)bw_observer_spool_cleanup_session(s_data_root, capture_id);
                    ESP_LOGI(TAG, "[BW-UPLOAD] recovery finalized capture_id=%s", capture_id);
                } else {
                    remaining++;
                }
            }
        }
    }
    closedir(dir);
    if (out_recovered) *out_recovered = recovered;
    if (out_remaining) *out_remaining = remaining;
    ESP_LOGI(TAG, "[BW-UPLOAD] recovery result recovered=%lu remaining=%lu",
             (unsigned long)recovered, (unsigned long)remaining);
    return remaining == 0 ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t bw_observer_abort(const char *reason)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool active = s_status.state != BW_OBSERVER_IDLE;
    if (active) {
        s_status.stop_requested = true;
        strlcpy(s_status.last_error, reason ? reason : "forced abort", sizeof(s_status.last_error));
        ESP_LOGW(TAG, "[BW-OBS] forced abort reason=%s", s_status.last_error);
        transition_locked(BW_OBSERVER_ERROR, s_status.last_error);
    }
    char capture_id[sizeof(s_status.capture_id)] = {0};
    strlcpy(capture_id, s_status.capture_id, sizeof(capture_id));
    xSemaphoreGive(s_lock);
    if (active && capture_id[0]) {
        (void)bw_observer_spool_mark_stop_pending(s_data_root, capture_id, now_ms());
        release_observer_resources();
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    transition_locked(BW_OBSERVER_IDLE, "forced_abort_resources_released");
    s_status.stop_requested = false;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t bw_observer_get_status(bw_observer_status_t *out_status)
{
    if (!out_status || !s_lock) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out_status = s_status;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

static void push_status(lua_State *L)
{
    bw_observer_status_t status = {0};
    bw_observer_get_status(&status);
    lua_newtable(L);
    lua_pushstring(L, state_name(status.state)); lua_setfield(L, -2, "state");
    lua_pushstring(L, status.capture_id); lua_setfield(L, -2, "capture_id");
    lua_pushinteger(L, status.requested_retention_hours); lua_setfield(L, -2, "requested_retention_hours");
    lua_pushinteger(L, status.effective_retention_hours); lua_setfield(L, -2, "effective_retention_hours");
    lua_pushinteger(L, status.audio_segments); lua_setfield(L, -2, "audio_segments");
    lua_pushinteger(L, status.image_frames); lua_setfield(L, -2, "image_frames");
    lua_pushinteger(L, status.pending_uploads); lua_setfield(L, -2, "pending_uploads");
    lua_pushboolean(L, status.stop_requested); lua_setfield(L, -2, "stop_requested");
    lua_pushstring(L, status.last_error); lua_setfield(L, -2, "last_error");
}

static int lua_bw_observer_start(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_getfield(L, 1, "explicit_local_confirmation");
    bool confirmed = lua_toboolean(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 1, "retention_hours");
    int retention = lua_isnil(L, -1) ? -1 : (int)luaL_checkinteger(L, -1);
    lua_pop(L, 1);
    esp_err_t err = bw_observer_start(retention, confirmed);
    if (err != ESP_OK) return luaL_error(L, "bw_observer.start failed: %s", esp_err_to_name(err));
    push_status(L);
    return 1;
}

static int lua_bw_observer_stop(lua_State *L)
{
    esp_err_t err = bw_observer_request_stop();
    lua_pushboolean(L, err == ESP_OK);
    return 1;
}

static int lua_bw_observer_finish(lua_State *L)
{
    esp_err_t err = bw_observer_finish();
    if (err != ESP_OK) return luaL_error(L, "bw_observer.finish failed: %s", esp_err_to_name(err));
    lua_pushboolean(L, 1);
    return 1;
}

static int lua_bw_observer_status(lua_State *L) { push_status(L); return 1; }

static int lua_bw_observer_spool_status(lua_State *L)
{
    bw_observer_spool_stats_t stats = {0};
    esp_err_t err = bw_observer_spool_get_stats(s_data_root, &stats);
    lua_newtable(L);
    lua_pushboolean(L, err == ESP_OK); lua_setfield(L, -2, "ok");
    lua_pushinteger(L, (lua_Integer)stats.bytes); lua_setfield(L, -2, "bytes");
    lua_pushinteger(L, (lua_Integer)stats.free_bytes); lua_setfield(L, -2, "free_bytes");
    lua_pushinteger(L, stats.file_count); lua_setfield(L, -2, "file_count");
    lua_pushinteger(L, CONFIG_BW_OBSERVER_MAX_SPOOL_BYTES); lua_setfield(L, -2, "max_bytes");
    lua_pushinteger(L, CONFIG_BW_OBSERVER_MAX_SPOOL_FILES); lua_setfield(L, -2, "max_files");
    lua_pushinteger(L, CONFIG_BW_OBSERVER_MIN_FREE_BYTES); lua_setfield(L, -2, "min_free_bytes");
    if (err != ESP_OK) {
        lua_pushstring(L, esp_err_to_name(err)); lua_setfield(L, -2, "error");
    }
    return 1;
}

static int lua_bw_observer_should_stop(lua_State *L) { lua_pushboolean(L, bw_observer_should_stop()); return 1; }
static int lua_bw_observer_now_ms(lua_State *L) { lua_pushinteger(L, (lua_Integer)now_ms()); return 1; }
static int lua_bw_observer_sleep_ms(lua_State *L) {
    uint32_t ms = (uint32_t)luaL_checkinteger(L, 1);
    vTaskDelay(pdMS_TO_TICKS(ms));
    return 0;
}

static int lua_bw_observer_recover(lua_State *L)
{
    uint32_t recovered = 0;
    uint32_t remaining = 0;
    esp_err_t err = bw_observer_recover_pending(&recovered, &remaining);
    lua_newtable(L);
    lua_pushinteger(L, recovered); lua_setfield(L, -2, "recovered");
    lua_pushinteger(L, remaining); lua_setfield(L, -2, "remaining");
    lua_pushboolean(L, err == ESP_OK); lua_setfield(L, -2, "complete");
    return 1;
}

static int lua_bw_observer_next_path(lua_State *L)
{
    const char *kind = luaL_checkstring(L, 1);
    lua_Integer sequence_value = luaL_checkinteger(L, 2);
    luaL_argcheck(L, sequence_value > 0 && sequence_value <= 0xFFFFFFFFLL, 2,
                  "sequence must be in 1..4294967295");
    uint32_t sequence = (uint32_t)sequence_value;
    char path[384];
    esp_err_t err = bw_observer_next_path(kind, sequence, path, sizeof(path));
    if (err != ESP_OK) return luaL_error(L, "next_path failed: %s", esp_err_to_name(err));
    lua_pushstring(L, path);
    return 1;
}

static int lua_bw_observer_upload(lua_State *L)
{
    const char *kind = luaL_checkstring(L, 1);
    lua_Integer sequence_value = luaL_checkinteger(L, 2);
    luaL_argcheck(L, sequence_value > 0 && sequence_value <= 0xFFFFFFFFLL, 2,
                  "sequence must be in 1..4294967295");
    uint32_t sequence = (uint32_t)sequence_value;
    const char *path = luaL_checkstring(L, 3);
    int64_t timestamp_ms = (int64_t)luaL_checkinteger(L, 4);
    uint32_t duration_ms = (uint32_t)luaL_optinteger(L, 5, 0);
    esp_err_t err = bw_observer_upload_file(kind, sequence, path, timestamp_ms, duration_ms);
    lua_pushboolean(L, err == ESP_OK);
    if (err != ESP_OK) { lua_pushstring(L, esp_err_to_name(err)); return 2; }
    return 1;
}

static int luaopen_bw_observer(lua_State *L)
{
    static const luaL_Reg functions[] = {
        {"start", lua_bw_observer_start},
        {"stop", lua_bw_observer_stop},
        {"finish", lua_bw_observer_finish},
        {"status", lua_bw_observer_status},
        {"spool_status", lua_bw_observer_spool_status},
        {"should_stop", lua_bw_observer_should_stop},
        {"recover", lua_bw_observer_recover},
        {"next_path", lua_bw_observer_next_path},
        {"upload", lua_bw_observer_upload},
        {"now_ms", lua_bw_observer_now_ms},
        {"sleep_ms", lua_bw_observer_sleep_ms},
        {NULL, NULL},
    };
    lua_newtable(L);
    luaL_setfuncs(L, functions, 0);
    return 1;
}

esp_err_t bw_observer_register_lua_module(void)
{
    return cap_lua_register_module("bw_observer", luaopen_bw_observer);
}
