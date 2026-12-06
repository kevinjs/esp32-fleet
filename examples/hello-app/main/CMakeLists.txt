# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

idf_component_register(
    SRCS
        "main.c"
    INCLUDE_DIRS
        "."
    PRIV_REQUIRES
        boot_switch
        ui_bg
)
