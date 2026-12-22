# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

idf_component_register(
    SRCS
        "main.c"
        "dash_scene.c"
        "dash_imu.c"
        "dash_log.c"
    INCLUDE_DIRS
        "."
    PRIV_REQUIRES
        lvgl
        esp_timer
        esp_driver_gpio
        esp_driver_i2c
        boot_switch
        screen_dump
        nvs_flash
        spi_flash
)
