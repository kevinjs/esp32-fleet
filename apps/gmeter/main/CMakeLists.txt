# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

idf_component_register(
    SRCS
        "main.c"
        "gmeter_imu.c"
        "gmeter_filter.c"
        "gmeter_attitude.c"
        "gmeter_ui.c"
    INCLUDE_DIRS
        "."
    PRIV_REQUIRES
        screen_dump
        esp_driver_i2c
        esp_driver_gpio
        esp_timer
        boot_switch
)
