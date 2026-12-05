idf_component_register(
    SRCS "remote_image.c"
    INCLUDE_DIRS "include"
    REQUIRES lvgl
    PRIV_REQUIRES esp_http_client esp_new_jpeg mbedtls esp_timer
)
