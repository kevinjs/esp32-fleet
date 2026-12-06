# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

idf_component_register(
    SRCS "volume_overlay.c"
    INCLUDE_DIRS "include"
    REQUIRES lvgl
    PRIV_REQUIRES audio_player app_settings
)
