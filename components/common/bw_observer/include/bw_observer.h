#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BW_OBSERVER_IDLE = 0,
    BW_OBSERVER_ARMING,
    BW_OBSERVER_RECORDING,
    BW_OBSERVER_DEGRADED,
    BW_OBSERVER_FINALIZING,
    BW_OBSERVER_ANALYZING,
    BW_OBSERVER_SAVED,
    BW_OBSERVER_ANALYSIS_PENDING,
    BW_OBSERVER_ERROR,
} bw_observer_state_t;

typedef struct {
    const char *data_root;
    const char *adapter_base_url;
    const char *device_token;
    int default_retention_hours;
    int max_retention_hours;
} bw_observer_config_t;

typedef struct {
    bw_observer_state_t state;
    char capture_id[160];
    int requested_retention_hours;
    int effective_retention_hours;
    uint32_t audio_segments;
    uint32_t image_frames;
    uint32_t pending_uploads;
    bool stop_requested;
    char last_error[96];
} bw_observer_status_t;

esp_err_t bw_observer_init(const bw_observer_config_t *config);
esp_err_t bw_observer_start(int requested_retention_hours, bool explicit_local_confirmation);
esp_err_t bw_observer_request_stop(void);
esp_err_t bw_observer_finish(void);
/** Force-release observer resources after an externally terminated Lua job. */
esp_err_t bw_observer_abort(const char *reason);
bool bw_observer_should_stop(void);
esp_err_t bw_observer_get_status(bw_observer_status_t *out_status);
esp_err_t bw_observer_next_path(const char *kind, uint32_t sequence, char *out_path, size_t out_size);
esp_err_t bw_observer_upload_file(const char *kind, uint32_t sequence, const char *path,
                                  int64_t timestamp_ms, uint32_t duration_ms);
esp_err_t bw_observer_recover_pending(uint32_t *out_recovered, uint32_t *out_remaining);
esp_err_t bw_observer_register_lua_module(void);

#ifdef __cplusplus
}
#endif
