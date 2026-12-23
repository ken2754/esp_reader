idf_component_register(
    SRCS "wifi_sync.c"
    INCLUDE_DIRS "include"
    REQUIRES epd_hal kinsoku_layout storage esp_wifi esp_http_client lwip
)
