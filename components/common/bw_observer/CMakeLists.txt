idf_component_register(
    SRCS
        "bw_media_arbiter.c"
        "bw_observer.c"
        "bw_observer_http.c"
        "bw_observer_spool.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "."
    REQUIRES cap_lua esp_http_client json mbedtls fatfs vfs
)
