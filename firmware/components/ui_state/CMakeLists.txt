idf_component_register(
    SRCS "ui_state.c"
    INCLUDE_DIRS "include"
    REQUIRES epd_hal font_renderer kinsoku_layout storage
)
