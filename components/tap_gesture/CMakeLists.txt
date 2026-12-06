# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

idf_component_register(
    SRCS "tap_gesture.c"
    INCLUDE_DIRS "include"
    REQUIRES lvgl__lvgl
)
