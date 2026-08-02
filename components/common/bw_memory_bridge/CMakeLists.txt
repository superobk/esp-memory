idf_component_register(
    SRCS "bw_memory_bridge.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_client json vfs fatfs esp_timer esp_hw_support
)
