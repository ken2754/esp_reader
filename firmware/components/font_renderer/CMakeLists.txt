idf_component_register(
    SRCS "font_renderer.c"
    INCLUDE_DIRS "include"
    REQUIRES epd_hal kinsoku_layout spi_flash esp_partition
)
