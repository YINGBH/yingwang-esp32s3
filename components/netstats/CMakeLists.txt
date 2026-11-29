idf_component_register(
    SRCS "netstats.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_client json mbedtls esp-tls net_clock
)
