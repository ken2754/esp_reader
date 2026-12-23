idf_component_register(
    SRCS "storage.c"
    INCLUDE_DIRS "include"
    REQUIRES driver fatfs sdmmc kinsoku_layout
)
