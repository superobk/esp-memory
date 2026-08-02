#pragma once

#include "claw_core.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *data_root;
} bw_memory_bridge_config_t;

esp_err_t bw_memory_bridge_init(const bw_memory_bridge_config_t *config);

esp_err_t bw_memory_bridge_persist_context(
    const claw_core_context_persist_batch_t *batch,
    void *user_ctx);

extern const claw_core_context_provider_t bw_memory_context_provider;

#ifdef __cplusplus
}
#endif
