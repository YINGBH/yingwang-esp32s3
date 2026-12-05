idf_component_register(
    SRCS "stats.c"
    INCLUDE_DIRS "include"
    REQUIRES nvs_flash esp_timer freertos
)
