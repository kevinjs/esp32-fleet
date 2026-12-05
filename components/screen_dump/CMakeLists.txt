idf_component_register(
    SRCS "screen_dump.c"
    INCLUDE_DIRS "include"
    REQUIRES lvgl
    PRIV_REQUIRES esp_rom
)
