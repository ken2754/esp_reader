idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS "."
    REQUIRES epd_hal font_renderer input_driver kinsoku_layout power_pmic storage ui_state wifi_sync nvs_flash
)
