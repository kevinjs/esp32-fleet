# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

idf_component_register(
    SRCS "ui_bg.c"
    INCLUDE_DIRS "include"
    REQUIRES lvgl
    PRIV_REQUIRES heap
)
