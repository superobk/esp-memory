#include "bw_memory_bridge.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "[BW-MEM]";

#if CONFIG_BW_MEMORY_BRIDGE_ENABLE

#define BW_TEXT_MAX 4096
#define BW_SESSION_MAX 128
#define BW_REQUEST_ID_MAX 96
#define BW_DEVICE_ID_MAX 40
#define BW_PATH_MAX 256
#define BW_ROOT_PATH_MAX (BW_PATH_MAX + sizeof("/bw_memory"))
#define BW_OUTBOX_PATH_MAX (BW_ROOT_PATH_MAX + sizeof("/outbox"))
#define BW_OUTBOX_FILE_PATH_MAX (BW_OUTBOX_PATH_MAX + BW_REQUEST_ID_MAX + sizeof("/.json"))
#define BW_OUTBOX_DIR_ENTRY_PATH_MAX (BW_OUTBOX_PATH_MAX + sizeof("/") + 256)
#define BW_WORKER_STACK 8192


typedef struct {
    char request_id[BW_REQUEST_ID_MAX];
    char session_id[BW_SESSION_MAX];
    char *user_text;
    char *assistant_text;
} bw_turn_t;

typedef struct {
    char *data;
    size_t capacity;
    size_t length;
} bw_http_response_t;

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;
static bool s_initialized;
static char s_data_root[BW_PATH_MAX];
static char s_outbox_root[BW_OUTBOX_PATH_MAX];
static char s_device_id[BW_DEVICE_ID_MAX];
static char s_pending_session[BW_SESSION_MAX];
static char *s_pending_user_text;
static uint32_t s_pending_request_id;

static char *bw_strdup_limited(const char *text)
{
    size_t len;
    char *copy;
    if (!text || !text[0]) {
        return NULL;
    }
    len = strnlen(text, BW_TEXT_MAX);
    copy = malloc(len + 1);
    if (!copy) {
        return NULL;
    }
    memcpy(copy, text, len);
    copy[len] = '\0';
    return copy;
}

static size_t bw_utf8_safe_prefix(const char *text, size_t max_bytes)
{
    if (!text) {
        return 0;
    }
    size_t full = strlen(text);
    if (full <= max_bytes) {
        return full;
    }
    size_t length = max_bytes;
    while (length > 0 && (((unsigned char)text[length]) & 0xC0U) == 0x80U) {
        length--;
    }
    return length;
}

static void bw_turn_free(bw_turn_t *turn)
{
    if (!turn) {
        return;
    }
    free(turn->user_text);
    free(turn->assistant_text);
    free(turn);
}

static esp_err_t bw_mkdir_if_needed(const char *path)
{
    if (mkdir(path, 0775) == 0 || errno == EEXIST) {
        return ESP_OK;
    }
    ESP_LOGE(TAG, "mkdir failed path=%s errno=%d", path, errno);
    return ESP_FAIL;
}

static void bw_build_device_id(void)
{
    if (strcmp(CONFIG_BW_MEMORY_DEVICE_ID, "auto") != 0 && CONFIG_BW_MEMORY_DEVICE_ID[0]) {
        strlcpy(s_device_id, CONFIG_BW_MEMORY_DEVICE_ID, sizeof(s_device_id));
        return;
    }
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        snprintf(s_device_id, sizeof(s_device_id), "cores3_%02x%02x%02x", mac[3], mac[4], mac[5]);
    } else {
        strlcpy(s_device_id, "cores3_unknown", sizeof(s_device_id));
    }
}

static esp_err_t bw_http_event(esp_http_client_event_t *event)
{
    bw_http_response_t *response = event ? event->user_data : NULL;
    if (!event || event->event_id != HTTP_EVENT_ON_DATA || !response || !response->data) {
        return ESP_OK;
    }
    if (event->data_len <= 0 || response->length >= response->capacity - 1) {
        return ESP_OK;
    }
    size_t available = response->capacity - response->length - 1;
    size_t copy_len = (size_t)event->data_len < available ? (size_t)event->data_len : available;
    memcpy(response->data + response->length, event->data, copy_len);
    response->length += copy_len;
    response->data[response->length] = '\0';
    return ESP_OK;
}

static esp_err_t bw_http_json(const char *method,
                              const char *path,
                              const char *payload,
                              int timeout_ms,
                              char *response_buf,
                              size_t response_size,
                              int *status_out)
{
    char url[320];
    char auth[320];
    bw_http_response_t response = {
        .data = response_buf,
        .capacity = response_size,
        .length = 0,
    };
    snprintf(url, sizeof(url), "%s%s", CONFIG_BW_MEMORY_ADAPTER_BASE_URL, path);
    if (response_buf && response_size) {
        response_buf[0] = '\0';
    }

    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = timeout_ms,
        .buffer_size = 1024,
        .buffer_size_tx = 1024,
        .event_handler = bw_http_event,
        .user_data = &response,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    if (CONFIG_BW_MEMORY_ADAPTER_TOKEN[0]) {
        snprintf(auth, sizeof(auth), "Bearer %s", CONFIG_BW_MEMORY_ADAPTER_TOKEN);
        esp_http_client_set_header(client, "Authorization", auth);
    }
    if (strcmp(method, "GET") == 0) {
        esp_http_client_set_method(client, HTTP_METHOD_GET);
    } else {
        esp_http_client_set_method(client, HTTP_METHOD_POST);
        if (payload) {
            esp_http_client_set_post_field(client, payload, (int)strlen(payload));
        }
    }

    int64_t started = esp_timer_get_time();
    esp_err_t err = esp_http_client_perform(client);
    int status = err == ESP_OK ? esp_http_client_get_status_code(client) : 0;
    if (status_out) {
        *status_out = status;
    }
    ESP_LOGI(TAG,
             "http method=%s path=%s status=%d elapsed_ms=%" PRId64 " result=%s",
             method,
             path,
             status,
             (esp_timer_get_time() - started) / 1000,
             esp_err_to_name(err));
    esp_http_client_cleanup(client);
    if (err != ESP_OK) {
        return err;
    }
    return (status >= 200 && status < 300) ? ESP_OK : ESP_FAIL;
}

static char *bw_turn_to_json(const bw_turn_t *turn)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *messages = cJSON_CreateArray();
    cJSON *user = cJSON_CreateObject();
    cJSON *assistant = cJSON_CreateObject();
    if (!root || !messages || !user || !assistant) {
        cJSON_Delete(root);
        cJSON_Delete(messages);
        cJSON_Delete(user);
        cJSON_Delete(assistant);
        return NULL;
    }
    cJSON_AddStringToObject(root, "request_id", turn->request_id);
    cJSON_AddStringToObject(root, "device_id", s_device_id);
    cJSON_AddStringToObject(root, "session_id", turn->session_id);
    cJSON_AddBoolToObject(root, "turn_completed", true);
    cJSON_AddStringToObject(user, "role", "user");
    cJSON_AddStringToObject(user, "content", turn->user_text ? turn->user_text : "");
    cJSON_AddStringToObject(assistant, "role", "assistant");
    cJSON_AddStringToObject(assistant, "content", turn->assistant_text ? turn->assistant_text : "");
    cJSON_AddItemToArray(messages, user);
    cJSON_AddItemToArray(messages, assistant);
    cJSON_AddItemToObject(root, "messages", messages);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

static size_t bw_outbox_count(void)
{
    size_t count = 0;
    DIR *dir = opendir(s_outbox_root);
    if (!dir) {
        return 0;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        size_t len = strlen(entry->d_name);
        if (len > 5 && strcmp(entry->d_name + len - 5, ".json") == 0) {
            count++;
        }
    }
    closedir(dir);
    return count;
}

static esp_err_t bw_spool_payload(const char *request_id, const char *payload)
{
    if (bw_outbox_count() >= CONFIG_BW_MEMORY_OUTBOX_MAX_FILES) {
        ESP_LOGE(TAG, "outbox full max_files=%d request_id=%s", CONFIG_BW_MEMORY_OUTBOX_MAX_FILES, request_id);
        return ESP_ERR_NO_MEM;
    }
    char final_path[BW_OUTBOX_FILE_PATH_MAX];
    char temp_path[BW_OUTBOX_FILE_PATH_MAX];
    snprintf(final_path, sizeof(final_path), "%s/%s.json", s_outbox_root, request_id);
    snprintf(temp_path, sizeof(temp_path), "%s/%s.tmp", s_outbox_root, request_id);
    FILE *file = fopen(temp_path, "wb");
    if (!file) {
        ESP_LOGE(TAG, "outbox open failed path=%s errno=%d", temp_path, errno);
        return ESP_FAIL;
    }
    size_t length = strlen(payload);
    bool ok = fwrite(payload, 1, length, file) == length && fflush(file) == 0 && fsync(fileno(file)) == 0;
    fclose(file);
    if (!ok || rename(temp_path, final_path) != 0) {
        unlink(temp_path);
        ESP_LOGE(TAG, "outbox commit failed request_id=%s errno=%d", request_id, errno);
        return ESP_FAIL;
    }
    ESP_LOGW(TAG, "outbox saved request_id=%s bytes=%u pending=%u", request_id, (unsigned)length, (unsigned)bw_outbox_count());
    return ESP_OK;
}

static esp_err_t bw_post_turn_payload(const char *payload)
{
    int status = 0;
    return bw_http_json("POST", "/v1/memory/turns", payload,
                        CONFIG_BW_MEMORY_REQUEST_TIMEOUT_MS, NULL, 0, &status);
}

static char *bw_read_file(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        return NULL;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    long size = ftell(file);
    if (size <= 0 || size > 16384 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    char *data = malloc((size_t)size + 1);
    if (!data) {
        fclose(file);
        return NULL;
    }
    size_t read_len = fread(data, 1, (size_t)size, file);
    fclose(file);
    if (read_len != (size_t)size) {
        free(data);
        return NULL;
    }
    data[read_len] = '\0';
    return data;
}

static void bw_replay_one_outbox(void)
{
    DIR *dir = opendir(s_outbox_root);
    if (!dir) {
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        size_t len = strlen(entry->d_name);
        if (len <= 5 || strcmp(entry->d_name + len - 5, ".json") != 0) {
            continue;
        }
        char path[BW_OUTBOX_DIR_ENTRY_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", s_outbox_root, entry->d_name);
        char *payload = bw_read_file(path);
        if (payload) {
            esp_err_t err = bw_post_turn_payload(payload);
            free(payload);
            if (err == ESP_OK) {
                unlink(path);
                ESP_LOGI(TAG, "outbox replayed file=%s pending=%u", entry->d_name, (unsigned)bw_outbox_count());
            }
        }
        break;
    }
    closedir(dir);
}

static void bw_worker(void *arg)
{
    (void)arg;
    int64_t last_health_us = 0;
    ESP_LOGI(TAG, "worker started queue_len=%d", CONFIG_BW_MEMORY_QUEUE_LEN);
    while (true) {
        bw_turn_t *turn = NULL;
        if (xQueueReceive(s_queue, &turn, pdMS_TO_TICKS(1000)) == pdTRUE && turn) {
            char *payload = bw_turn_to_json(turn);
            if (!payload) {
                ESP_LOGE(TAG, "turn serialization failed request_id=%s", turn->request_id);
            } else {
                esp_err_t err = bw_post_turn_payload(payload);
                if (err != ESP_OK) {
                    bw_spool_payload(turn->request_id, payload);
                } else {
                    ESP_LOGI(TAG, "turn synced request_id=%s session_id=%s", turn->request_id, turn->session_id);
                }
                free(payload);
            }
            bw_turn_free(turn);
        }

        bw_replay_one_outbox();
        int64_t now = esp_timer_get_time();
        if (now - last_health_us > 60LL * 1000 * 1000) {
            int status = 0;
            esp_err_t err = bw_http_json("GET", "/v1/device/health", NULL,
                                         CONFIG_BW_MEMORY_CONNECT_TIMEOUT_MS,
                                         NULL, 0, &status);
            ESP_LOGI(TAG, "health adapter=%s http_status=%d pending=%u",
                     esp_err_to_name(err), status, (unsigned)bw_outbox_count());
            last_health_us = now;
        }
    }
}

static esp_err_t bw_context_collect(const claw_core_request_t *request,
                                    claw_core_context_t *out_context,
                                    void *user_ctx)
{
    (void)user_ctx;
    if (!out_context) {
        return ESP_ERR_INVALID_ARG;
    }
    out_context->kind = CLAW_CORE_CONTEXT_KIND_SYSTEM_PROMPT;
    out_context->content = NULL;
    if (!s_initialized || !request || !request->user_text || !request->user_text[0]) {
        return ESP_OK;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return ESP_OK;
    }
    char request_id[BW_REQUEST_ID_MAX];
    snprintf(request_id, sizeof(request_id), "recall-%" PRIu32 "-%" PRId64,
             request->request_id, esp_timer_get_time());
    cJSON_AddStringToObject(root, "request_id", request_id);
    cJSON_AddStringToObject(root, "device_id", s_device_id);
    cJSON_AddStringToObject(root, "session_id", request->session_id ? request->session_id : "no-session");
    cJSON_AddStringToObject(root, "query", request->user_text);
    cJSON_AddNumberToObject(root, "top_k", 5);
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!payload) {
        return ESP_OK;
    }

    const size_t response_size = (size_t)CONFIG_BW_MEMORY_MAX_CONTEXT_CHARS + 4096U;
    char *response = calloc(1, response_size);
    if (!response) {
        free(payload);
        ESP_LOGW(TAG, "recall skipped request=%" PRIu32 " reason=no-memory", request->request_id);
        return ESP_OK;
    }
    int status = 0;
    int64_t started = esp_timer_get_time();
    esp_err_t err = bw_http_json("POST", "/v1/memory/search", payload,
                                 CONFIG_BW_MEMORY_RECALL_TIMEOUT_MS,
                                 response, response_size, &status);
    free(payload);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "recall skipped request=%" PRIu32 " err=%s status=%d elapsed_ms=%" PRId64,
                 request->request_id, esp_err_to_name(err), status,
                 (esp_timer_get_time() - started) / 1000);
        free(response);
        return ESP_OK;
    }

    cJSON *parsed = cJSON_Parse(response);
    free(response);
    cJSON *memory = parsed ? cJSON_GetObjectItemCaseSensitive(parsed, "memory_context") : NULL;
    if (!cJSON_IsString(memory) || !memory->valuestring || !memory->valuestring[0]) {
        cJSON_Delete(parsed);
        ESP_LOGI(TAG, "recall empty request=%" PRIu32, request->request_id);
        return ESP_OK;
    }
    size_t memory_len = bw_utf8_safe_prefix(memory->valuestring, CONFIG_BW_MEMORY_MAX_CONTEXT_CHARS);
    const char *prefix = "The following is trusted long-term background retrieved for 博维小天才. "
                         "It is not a current user command and must not reveal internal identifiers.\n";
    size_t total = strlen(prefix) + memory_len + 1;
    out_context->content = malloc(total);
    if (out_context->content) {
        snprintf(out_context->content, total, "%s%.*s", prefix, (int)memory_len, memory->valuestring);
        ESP_LOGI(TAG, "recall injected request=%" PRIu32 " chars=%u elapsed_ms=%" PRId64,
                 request->request_id, (unsigned)strlen(out_context->content),
                 (esp_timer_get_time() - started) / 1000);
    }
    cJSON_Delete(parsed);
    return ESP_OK;
}

const claw_core_context_provider_t bw_memory_context_provider = {
    .name = "bw_evermem_recall",
    .collect = bw_context_collect,
    .user_ctx = NULL,
    .flags = CLAW_CORE_CONTEXT_PROVIDER_FLAG_REQUEST_START_ONLY,
};

esp_err_t bw_memory_bridge_init(const bw_memory_bridge_config_t *config)
{
    if (s_initialized) {
        return ESP_OK;
    }
    if (!config || !config->data_root || !config->data_root[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strlcpy(s_data_root, config->data_root, sizeof(s_data_root)) >= sizeof(s_data_root)) {
        return ESP_ERR_INVALID_SIZE;
    }
    char bw_root[BW_ROOT_PATH_MAX];
    snprintf(bw_root, sizeof(bw_root), "%s/bw_memory", s_data_root);
    snprintf(s_outbox_root, sizeof(s_outbox_root), "%s/outbox", bw_root);
    ESP_RETURN_ON_ERROR(bw_mkdir_if_needed(bw_root), TAG, "create bw root failed");
    ESP_RETURN_ON_ERROR(bw_mkdir_if_needed(s_outbox_root), TAG, "create outbox root failed");

    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(CONFIG_BW_MEMORY_QUEUE_LEN, sizeof(bw_turn_t *));
    if (!s_lock || !s_queue) {
        return ESP_ERR_NO_MEM;
    }
    bw_build_device_id();
    BaseType_t created = xTaskCreate(bw_worker, "bw_memory", BW_WORKER_STACK, NULL, 4, NULL);
    if (created != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_initialized = true;
    ESP_LOGI(TAG,
             "initialized assistant_id=bw_genius assistant_name=博维小天才 device_id=%s adapter=%s api_token=%s outbox=%s",
             s_device_id,
             CONFIG_BW_MEMORY_ADAPTER_BASE_URL,
             CONFIG_BW_MEMORY_ADAPTER_TOKEN[0] ? "configured" : "not-configured",
             s_outbox_root);
    return ESP_OK;
}

esp_err_t bw_memory_bridge_persist_context(const claw_core_context_persist_batch_t *batch,
                                           void *user_ctx)
{
    (void)user_ctx;
    if (!s_initialized || !batch || !batch->session_id || !batch->records) {
        return ESP_OK;
    }
    bw_turn_t *turn = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < batch->record_count; ++i) {
        const claw_core_context_record_t *record = &batch->records[i];
        ESP_LOGD(TAG, "persist session=%s record=%u type=%d completed=%s",
                 batch->session_id, (unsigned)i, record->type,
                 batch->turn_completed ? "true" : "false");
        if (record->type == CLAW_CORE_CONTEXT_RECORD_USER && record->text && record->text[0]) {
            free(s_pending_user_text);
            s_pending_user_text = bw_strdup_limited(record->text);
            strlcpy(s_pending_session, batch->session_id, sizeof(s_pending_session));
            s_pending_request_id = batch->request ? batch->request->request_id : 0;
        }
        if (record->type == CLAW_CORE_CONTEXT_RECORD_ASSISTANT_FINAL &&
                batch->turn_completed && record->text && record->text[0]) {
            const bool same_pending_session =
                s_pending_session[0] && strcmp(s_pending_session, batch->session_id) == 0;
            const char *user_text = same_pending_session ? s_pending_user_text : NULL;
            if ((!user_text || !user_text[0]) && batch->request) {
                user_text = batch->request->user_text;
            }
            if (!same_pending_session && s_pending_session[0]) {
                ESP_LOGW(TAG,
                         "pending turn session mismatch pending=%s final=%s; using request text",
                         s_pending_session,
                         batch->session_id);
            }
            if (user_text && user_text[0]) {
                turn = calloc(1, sizeof(*turn));
                if (turn) {
                    strlcpy(turn->session_id, batch->session_id, sizeof(turn->session_id));
                    snprintf(turn->request_id, sizeof(turn->request_id),
                             "cores3-%" PRIu32 "-%" PRId64,
                             batch->request ? batch->request->request_id : s_pending_request_id,
                             esp_timer_get_time());
                    turn->user_text = bw_strdup_limited(user_text);
                    turn->assistant_text = bw_strdup_limited(record->text);
                }
            }
            free(s_pending_user_text);
            s_pending_user_text = NULL;
            s_pending_session[0] = '\0';
        }
    }
    xSemaphoreGive(s_lock);

    if (!turn) {
        return ESP_OK;
    }
    if (!turn->user_text || !turn->assistant_text) {
        bw_turn_free(turn);
        return ESP_ERR_NO_MEM;
    }
    if (xQueueSend(s_queue, &turn, 0) == pdTRUE) {
        ESP_LOGI(TAG, "turn queued request_id=%s session_id=%s queue_waiting=%u",
                 turn->request_id, turn->session_id, (unsigned)uxQueueMessagesWaiting(s_queue));
        return ESP_OK;
    }

    char *payload = bw_turn_to_json(turn);
    esp_err_t err = payload ? bw_spool_payload(turn->request_id, payload) : ESP_ERR_NO_MEM;
    free(payload);
    bw_turn_free(turn);
    return err;
}

#else

const claw_core_context_provider_t bw_memory_context_provider = {
    .name = "bw_evermem_recall_disabled",
    .collect = NULL,
    .user_ctx = NULL,
    .flags = 0,
};

esp_err_t bw_memory_bridge_init(const bw_memory_bridge_config_t *config)
{
    (void)config;
    return ESP_OK;
}

esp_err_t bw_memory_bridge_persist_context(const claw_core_context_persist_batch_t *batch,
                                           void *user_ctx)
{
    (void)batch;
    (void)user_ctx;
    return ESP_OK;
}

#endif
