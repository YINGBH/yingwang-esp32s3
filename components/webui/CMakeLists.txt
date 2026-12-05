idf_component_register(
    SRCS "webui.c"
    INCLUDE_DIRS "include"
    EMBED_TXTFILES "webui_page.html"
    REQUIRES esp_http_server app_state config_store net_wifi bsp_nologo json app_update esp_partition esp_app_format esp_timer usb_console esl_ble logring net_clock spi_flash nvs_flash
)