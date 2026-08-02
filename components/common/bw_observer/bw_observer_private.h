#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    uint64_t bytes;
    uint64_t free_bytes;
    uint32_t file_count;
} bw_observer_spool_stats_t;

esp_err_t bw_observer_http_create_session(const char *base_url, const char *token,
                                           const char *device_id, const char *capture_id,
                                           int requested_retention_hours,
                                           int *out_effective_retention_hours);
esp_err_t bw_observer_http_upload_file(const char *base_url, const char *token,
                                       const char *capture_id, const char *kind,
                                       uint32_t sequence, const char *path,
                                       int64_t timestamp_ms, uint32_t duration_ms);
esp_err_t bw_observer_http_stop_session(const char *base_url, const char *token,
                                        const char *capture_id, int64_t stopped_at_ms);
esp_err_t bw_observer_spool_init(const char *data_root, const char *capture_id);
esp_err_t bw_observer_spool_get_stats(const char *data_root, bw_observer_spool_stats_t *out_stats);
esp_err_t bw_observer_spool_preflight(const char *data_root, const char *kind,
                                      bw_observer_spool_stats_t *out_stats);
esp_err_t bw_observer_spool_path(const char *data_root, const char *capture_id,
                                 const char *kind, uint32_t sequence,
                                 char *out_path, size_t out_size);
esp_err_t bw_observer_spool_write_meta(const char *path, int64_t timestamp_ms, uint32_t duration_ms);
esp_err_t bw_observer_spool_read_meta(const char *path, int64_t *timestamp_ms, uint32_t *duration_ms);
esp_err_t bw_observer_spool_mark_stop_pending(const char *data_root, const char *capture_id, int64_t stopped_at_ms);
esp_err_t bw_observer_spool_read_manifest(const char *data_root, const char *capture_id,
                                          bool *out_stop_pending, int64_t *out_stopped_at_ms);
esp_err_t bw_observer_spool_remove(const char *path);
esp_err_t bw_observer_spool_cleanup_session(const char *data_root, const char *capture_id);
