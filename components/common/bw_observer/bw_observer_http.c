#include "bw_observer_private.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_check.h"
#include "esp_log.h"
#include "mbedtls/sha256.h"
#include "sdkconfig.h"

static const char *TAG = "bw_observer_http";

typedef struct {
    char *data;
    size_t capacity;
    size_t length;
} response_buffer_t;

static esp_err_t event_handler(esp_http_client_event_t *event)
{
    response_buffer_t *buffer = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_DATA && buffer && buffer->data &&
            buffer->capacity > 0 && event->data_len > 0) {
        if (buffer->length >= buffer->capacity - 1) {
            return ESP_OK;
        }
        size_t copy = (size_t)event->data_len;
        const size_t room = buffer->capacity - buffer->length - 1;
        if (copy > room) copy = room;
        if (copy > 0) {
            memcpy(buffer->data + buffer->length, event->data, copy);
            buffer->length += copy;
            buffer->data[buffer->length] = '\0';
        }
    }
    return ESP_OK;
}

static void set_auth(esp_http_client_handle_t client, const char *token)
{
    if (token && token[0]) {
        char value[192];
        snprintf(value, sizeof(value), "Bearer %s", token);
        esp_http_client_set_header(client, "Authorization", value);
    }
}

static esp_err_t json_request(const char *url, const char *token, esp_http_client_method_t method,
                              const char *json, char *response, size_t response_size, int *status)
{
    response_buffer_t buffer = {.data = response, .capacity = response_size};
    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = CONFIG_BW_OBSERVER_HTTP_TIMEOUT_MS,
        .event_handler = event_handler,
        .user_data = &buffer,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return ESP_ERR_NO_MEM;
    esp_http_client_set_method(client, method);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    set_auth(client, token);
    if (json) esp_http_client_set_post_field(client, json, (int)strlen(json));
    esp_err_t err = esp_http_client_perform(client);
    if (status) *status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    return err;
}

esp_err_t bw_observer_http_create_session(const char *base_url, const char *token,
                                           const char *device_id, const char *capture_id,
                                           int requested_retention_hours,
                                           int *out_effective_retention_hours)
{
    char url[320];
    char body[512];
    char response[768] = {0};
    int status = 0;
    snprintf(url, sizeof(url), "%s/v1/events/sessions", base_url);
    if (requested_retention_hours >= 0) {
        snprintf(body, sizeof(body),
                 "{\"device_id\":\"%s\",\"capture_id\":\"%s\",\"retention_hours\":%d,"
                 "\"capture_profile\":\"balanced\",\"started_at\":\"1970-01-01T00:00:00Z\"}",
                 device_id, capture_id, requested_retention_hours);
    } else {
        snprintf(body, sizeof(body),
                 "{\"device_id\":\"%s\",\"capture_id\":\"%s\","
                 "\"capture_profile\":\"balanced\",\"started_at\":\"1970-01-01T00:00:00Z\"}",
                 device_id, capture_id);
    }
    esp_err_t err = json_request(url, token, HTTP_METHOD_POST, body, response, sizeof(response), &status);
    if (err != ESP_OK || (status != 200 && status != 201)) {
        ESP_LOGE(TAG, "[BW-OBS] session create failed err=%s status=%d", esp_err_to_name(err), status);
        return err == ESP_OK ? ESP_FAIL : err;
    }
    cJSON *root = cJSON_Parse(response);
    cJSON *effective = root ? cJSON_GetObjectItem(root, "effective_retention_hours") : NULL;
    if (!cJSON_IsNumber(effective)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }
    *out_effective_retention_hours = effective->valueint;
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t sha256_file(const char *path, char out_hex[65], size_t *out_size)
{
    FILE *file = fopen(path, "rb");
    if (!file) return ESP_ERR_NOT_FOUND;
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    uint8_t buffer[2048];
    size_t total = 0;
    esp_err_t read_err = ESP_OK;
    while (true) {
        size_t count = fread(buffer, 1, sizeof(buffer), file);
        if (count > 0) {
            mbedtls_sha256_update(&ctx, buffer, count);
            total += count;
        }
        if (count < sizeof(buffer)) {
            if (ferror(file)) read_err = ESP_FAIL;
            break;
        }
    }
    fclose(file);
    if (read_err != ESP_OK) {
        mbedtls_sha256_free(&ctx);
        return read_err;
    }
    uint8_t digest[32];
    mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    for (size_t i = 0; i < sizeof(digest); i++) sprintf(out_hex + i * 2, "%02x", digest[i]);
    out_hex[64] = '\0';
    if (out_size) *out_size = total;
    return ESP_OK;
}

esp_err_t bw_observer_http_upload_file(const char *base_url, const char *token,
                                       const char *capture_id, const char *kind,
                                       uint32_t sequence, const char *path,
                                       int64_t timestamp_ms, uint32_t duration_ms)
{
    char url[384];
    char sha[65];
    char sequence_text[24];
    char timestamp_text[32];
    char duration_text[24];
    size_t file_size = 0;
    ESP_RETURN_ON_ERROR(sha256_file(path, sha, &file_size), TAG, "hash media failed");
    snprintf(url, sizeof(url), "%s/v1/events/sessions/%s/media/%s/%lu",
             base_url, capture_id, kind, (unsigned long)sequence);
    esp_http_client_config_t config = {.url = url, .timeout_ms = CONFIG_BW_OBSERVER_HTTP_TIMEOUT_MS};
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return ESP_ERR_NO_MEM;
    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", strcmp(kind, "audio") == 0 ? "audio/aac" : "image/jpeg");
    esp_http_client_set_header(client, "X-BW-SHA256", sha);
    snprintf(sequence_text, sizeof(sequence_text), "%s-%lu", kind, (unsigned long)sequence);
    esp_http_client_set_header(client, "X-BW-Request-ID", sequence_text);
    snprintf(timestamp_text, sizeof(timestamp_text), "%lld", (long long)timestamp_ms);
    esp_http_client_set_header(client, "X-BW-Timestamp-MS", timestamp_text);
    if (duration_ms > 0) {
        snprintf(duration_text, sizeof(duration_text), "%lu", (unsigned long)duration_ms);
        esp_http_client_set_header(client, "X-BW-Duration-MS", duration_text);
    }
    set_auth(client, token);
    esp_err_t err = esp_http_client_open(client, (int)file_size);
    if (err == ESP_OK) {
        FILE *file = fopen(path, "rb");
        if (!file) err = ESP_ERR_NOT_FOUND;
        while (err == ESP_OK && file) {
            uint8_t buffer[2048];
            size_t count = fread(buffer, 1, sizeof(buffer), file);
            if (count == 0) {
                if (ferror(file)) err = ESP_FAIL;
                break;
            }
            size_t written_total = 0;
            while (written_total < count) {
                int chunk = esp_http_client_write(
                    client,
                    (const char *)buffer + written_total,
                    (int)(count - written_total));
                if (chunk <= 0) {
                    err = ESP_FAIL;
                    break;
                }
                written_total += (size_t)chunk;
            }
        }
        if (file) fclose(file);
    }
    if (err == ESP_OK) {
        int read_len = esp_http_client_fetch_headers(client);
        (void)read_len;
        int status = esp_http_client_get_status_code(client);
        if (status != 200 && status != 201) err = ESP_FAIL;
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    ESP_LOGI(TAG, "[BW-UPLOAD] kind=%s seq=%lu bytes=%lu result=%s",
             kind, (unsigned long)sequence, (unsigned long)file_size, esp_err_to_name(err));
    return err;
}

esp_err_t bw_observer_http_stop_session(const char *base_url, const char *token,
                                        const char *capture_id, int64_t stopped_at_ms)
{
    char url[384];
    char body[256];
    char response[256] = {0};
    int status = 0;
    snprintf(url, sizeof(url), "%s/v1/events/sessions/%s/stop", base_url, capture_id);
    (void)stopped_at_ms;  /* Server normalizes the explicit epoch fallback. */
    snprintf(body, sizeof(body),
             "{\"request_id\":\"stop-%s\",\"stopped_at\":\"1970-01-01T00:00:00Z\"}",
             capture_id);
    esp_err_t err = json_request(url, token, HTTP_METHOD_POST, body, response, sizeof(response), &status);
    return err == ESP_OK && status == 202 ? ESP_OK : ESP_FAIL;
}
