#include "bw_observer_private.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdkconfig.h"

static const char *TAG = "bw_spool";

static esp_err_t ensure_dir(const char *path)
{
    if (mkdir(path, 0755) == 0 || errno == EEXIST) return ESP_OK;
    ESP_LOGE(TAG, "[BW-UPLOAD] mkdir failed path=%s errno=%d", path, errno);
    return ESP_FAIL;
}

static esp_err_t atomic_text_write(const char *path, const char *text)
{
    char temp[448];
    int written = snprintf(temp, sizeof(temp), "%s.tmp", path);
    if (written <= 0 || (size_t)written >= sizeof(temp)) return ESP_ERR_INVALID_SIZE;
    FILE *file = fopen(temp, "wb");
    if (!file) return ESP_FAIL;
    const size_t bytes = strlen(text);
    const bool okay = fwrite(text, 1, bytes, file) == bytes && fflush(file) == 0 && fsync(fileno(file)) == 0;
    fclose(file);
    if (!okay || rename(temp, path) != 0) {
        unlink(temp);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t session_path(const char *data_root, const char *capture_id, char *out, size_t out_size)
{
    int written = snprintf(out, out_size, "%s/bw_observer/%s", data_root, capture_id);
    return written > 0 && (size_t)written < out_size ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

static esp_err_t scan_spool_directory(const char *path, bw_observer_spool_stats_t *stats, unsigned depth)
{
    if (depth > 4) return ESP_ERR_INVALID_SIZE;
    DIR *dir = opendir(path);
    if (!dir) return errno == ENOENT ? ESP_OK : ESP_FAIL;
    struct dirent *entry = NULL;
    esp_err_t result = ESP_OK;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char child[448];
        int written = snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
        if (written <= 0 || (size_t)written >= sizeof(child)) {
            result = ESP_ERR_INVALID_SIZE;
            break;
        }
        struct stat info = {0};
        if (stat(child, &info) != 0) {
            result = ESP_FAIL;
            break;
        }
        if (S_ISDIR(info.st_mode)) {
            result = scan_spool_directory(child, stats, depth + 1);
            if (result != ESP_OK) break;
        } else if (S_ISREG(info.st_mode)) {
            stats->file_count++;
            stats->bytes += (uint64_t)info.st_size;
        }
    }
    closedir(dir);
    return result;
}

esp_err_t bw_observer_spool_get_stats(const char *data_root, bw_observer_spool_stats_t *out_stats)
{
    if (!data_root || !out_stats) return ESP_ERR_INVALID_ARG;
    memset(out_stats, 0, sizeof(*out_stats));
    char root[256];
    int written = snprintf(root, sizeof(root), "%s/bw_observer", data_root);
    if (written <= 0 || (size_t)written >= sizeof(root)) return ESP_ERR_INVALID_SIZE;
    ESP_RETURN_ON_ERROR(scan_spool_directory(root, out_stats, 0), TAG, "scan observer spool failed");

    uint64_t total_bytes = 0;
    esp_err_t info_err = esp_vfs_fat_info(data_root, &total_bytes, &out_stats->free_bytes);
    if (info_err != ESP_OK) {
        ESP_LOGE(TAG, "[BW-SPOOL] fatfs info failed path=%s err=%s",
                 data_root, esp_err_to_name(info_err));
        return info_err;
    }
    return ESP_OK;
}

esp_err_t bw_observer_spool_preflight(const char *data_root, const char *kind,
                                      bw_observer_spool_stats_t *out_stats)
{
    if (!kind) return ESP_ERR_INVALID_ARG;
    uint64_t reserve_bytes = 0;
    if (strcmp(kind, "audio") == 0) reserve_bytes = CONFIG_BW_OBSERVER_AUDIO_RESERVE_BYTES;
    else if (strcmp(kind, "image") == 0) reserve_bytes = CONFIG_BW_OBSERVER_IMAGE_RESERVE_BYTES;
    else return ESP_ERR_INVALID_ARG;

    bw_observer_spool_stats_t stats = {0};
    ESP_RETURN_ON_ERROR(bw_observer_spool_get_stats(data_root, &stats), TAG, "spool stats unavailable");
    if (out_stats) *out_stats = stats;

    const bool bytes_exceeded = stats.bytes + reserve_bytes > CONFIG_BW_OBSERVER_MAX_SPOOL_BYTES;
    const bool files_exceeded = stats.file_count + 2U > CONFIG_BW_OBSERVER_MAX_SPOOL_FILES;
    const bool free_exceeded = stats.free_bytes < reserve_bytes + CONFIG_BW_OBSERVER_MIN_FREE_BYTES;
    if (bytes_exceeded || files_exceeded || free_exceeded) {
        ESP_LOGW(TAG,
                 "[BW-SPOOL] preflight rejected kind=%s bytes=%llu files=%lu free=%llu reserve=%llu limits=%d/%d/%d",
                 kind,
                 (unsigned long long)stats.bytes,
                 (unsigned long)stats.file_count,
                 (unsigned long long)stats.free_bytes,
                 (unsigned long long)reserve_bytes,
                 CONFIG_BW_OBSERVER_MAX_SPOOL_BYTES,
                 CONFIG_BW_OBSERVER_MAX_SPOOL_FILES,
                 CONFIG_BW_OBSERVER_MIN_FREE_BYTES);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t bw_observer_spool_init(const char *data_root, const char *capture_id)
{
    if (!data_root || !capture_id) return ESP_ERR_INVALID_ARG;
    char root[256];
    char session[320];
    char audio[352];
    char image[352];
    snprintf(root, sizeof(root), "%s/bw_observer", data_root);
    ESP_RETURN_ON_ERROR(session_path(data_root, capture_id, session, sizeof(session)), TAG, "session path too long");
    snprintf(audio, sizeof(audio), "%s/audio", session);
    snprintf(image, sizeof(image), "%s/image", session);
    ESP_RETURN_ON_ERROR(ensure_dir(root), TAG, "create observer root failed");
    ESP_RETURN_ON_ERROR(ensure_dir(session), TAG, "create session spool failed");
    ESP_RETURN_ON_ERROR(ensure_dir(audio), TAG, "create audio spool failed");
    ESP_RETURN_ON_ERROR(ensure_dir(image), TAG, "create image spool failed");

    char manifest[384];
    char body[384];
    snprintf(manifest, sizeof(manifest), "%s/manifest.json", session);
    snprintf(body, sizeof(body),
             "{\"capture_id\":\"%s\",\"capture_active\":true,\"stop_pending\":false,"
             "\"stopped_at_ms\":0,\"recovery\":\"upload_only\"}\n",
             capture_id);
    ESP_RETURN_ON_ERROR(atomic_text_write(manifest, body), TAG, "write observer manifest failed");
    ESP_LOGI(TAG, "[BW-UPLOAD] spool initialized capture_id=%s", capture_id);
    return ESP_OK;
}

esp_err_t bw_observer_spool_path(const char *data_root, const char *capture_id,
                                 const char *kind, uint32_t sequence,
                                 char *out_path, size_t out_size)
{
    if (!data_root || !capture_id || !kind || !out_path || out_size == 0) return ESP_ERR_INVALID_ARG;
    const char *extension = strcmp(kind, "audio") == 0 ? "aac" : strcmp(kind, "image") == 0 ? "jpg" : NULL;
    if (!extension) return ESP_ERR_INVALID_ARG;
    int written = snprintf(out_path, out_size, "%s/bw_observer/%s/%s/%06lu.%s",
                           data_root, capture_id, kind, (unsigned long)sequence, extension);
    return written > 0 && (size_t)written < out_size ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t bw_observer_spool_write_meta(const char *path, int64_t timestamp_ms, uint32_t duration_ms)
{
    if (!path) return ESP_ERR_INVALID_ARG;
    char meta[448];
    char body[160];
    int written = snprintf(meta, sizeof(meta), "%s.meta", path);
    if (written <= 0 || (size_t)written >= sizeof(meta)) return ESP_ERR_INVALID_SIZE;
    snprintf(body, sizeof(body), "%lld %lu\n", (long long)timestamp_ms, (unsigned long)duration_ms);
    return atomic_text_write(meta, body);
}

esp_err_t bw_observer_spool_read_meta(const char *path, int64_t *timestamp_ms, uint32_t *duration_ms)
{
    if (!path || !timestamp_ms || !duration_ms) return ESP_ERR_INVALID_ARG;
    char meta[448];
    int written = snprintf(meta, sizeof(meta), "%s.meta", path);
    if (written <= 0 || (size_t)written >= sizeof(meta)) return ESP_ERR_INVALID_SIZE;
    FILE *file = fopen(meta, "rb");
    if (!file) return ESP_ERR_NOT_FOUND;
    long long timestamp = 0;
    unsigned long duration = 0;
    int count = fscanf(file, "%lld %lu", &timestamp, &duration);
    fclose(file);
    if (count != 2) return ESP_ERR_INVALID_RESPONSE;
    *timestamp_ms = (int64_t)timestamp;
    *duration_ms = (uint32_t)duration;
    return ESP_OK;
}

esp_err_t bw_observer_spool_mark_stop_pending(const char *data_root, const char *capture_id, int64_t stopped_at_ms)
{
    char session[320];
    char manifest[384];
    char body[384];
    ESP_RETURN_ON_ERROR(session_path(data_root, capture_id, session, sizeof(session)), TAG, "session path too long");
    snprintf(manifest, sizeof(manifest), "%s/manifest.json", session);
    snprintf(body, sizeof(body),
             "{\"capture_id\":\"%s\",\"capture_active\":false,\"stop_pending\":true,"
             "\"stopped_at_ms\":%lld,\"recovery\":\"upload_only\"}\n",
             capture_id, (long long)stopped_at_ms);
    return atomic_text_write(manifest, body);
}

esp_err_t bw_observer_spool_read_manifest(const char *data_root, const char *capture_id,
                                          bool *out_stop_pending, int64_t *out_stopped_at_ms)
{
    if (!out_stop_pending || !out_stopped_at_ms) return ESP_ERR_INVALID_ARG;
    char session[320];
    char manifest[384];
    ESP_RETURN_ON_ERROR(session_path(data_root, capture_id, session, sizeof(session)), TAG, "session path too long");
    snprintf(manifest, sizeof(manifest), "%s/manifest.json", session);
    FILE *file = fopen(manifest, "rb");
    if (!file) return ESP_ERR_NOT_FOUND;
    char body[512] = {0};
    size_t count = fread(body, 1, sizeof(body) - 1, file);
    fclose(file);
    body[count] = '\0';
    const bool active = strstr(body, "\"capture_active\":true") != NULL;
    const bool pending = strstr(body, "\"stop_pending\":true") != NULL;
    const char *stopped = strstr(body, "\"stopped_at_ms\":");
    long long value = 0;
    if (stopped) (void)sscanf(stopped, "\"stopped_at_ms\":%lld", &value);
    /* A reboot converts an active capture into upload-only stop recovery. */
    *out_stop_pending = pending || active;
    *out_stopped_at_ms = (int64_t)value;
    return ESP_OK;
}

esp_err_t bw_observer_spool_remove(const char *path)
{
    if (!path) return ESP_ERR_INVALID_ARG;
    char meta[448];
    snprintf(meta, sizeof(meta), "%s.meta", path);
    if (unlink(path) != 0 && errno != ENOENT) return ESP_FAIL;
    if (unlink(meta) != 0 && errno != ENOENT) return ESP_FAIL;
    return ESP_OK;
}

static bool directory_has_media(const char *path)
{
    DIR *dir = opendir(path);
    if (!dir) return false;
    bool found = false;
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        const char *dot = strrchr(entry->d_name, '.');
        if (dot && (strcmp(dot, ".aac") == 0 || strcmp(dot, ".jpg") == 0)) {
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

esp_err_t bw_observer_spool_cleanup_session(const char *data_root, const char *capture_id)
{
    char session[320];
    char audio[352];
    char image[352];
    char manifest[384];
    ESP_RETURN_ON_ERROR(session_path(data_root, capture_id, session, sizeof(session)), TAG, "session path too long");
    snprintf(audio, sizeof(audio), "%s/audio", session);
    snprintf(image, sizeof(image), "%s/image", session);
    if (directory_has_media(audio) || directory_has_media(image)) return ESP_ERR_INVALID_STATE;
    snprintf(manifest, sizeof(manifest), "%s/manifest.json", session);
    unlink(manifest);
    rmdir(audio);
    rmdir(image);
    rmdir(session);
    return ESP_OK;
}
