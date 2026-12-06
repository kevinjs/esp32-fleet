# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

idf_component_register(
    SRCS
        "main.c"
        "plane_imu.c"
        "plane_game.c"
        "plane_ui.c"
    INCLUDE_DIRS
        "."
    PRIV_REQUIRES
        screen_dump
        lvgl
        esp_driver_gpio
        esp_driver_i2c
        esp_timer
        boot_switch
        cjk_font
        ui_bg
        app_settings
        nvs_flash
)
