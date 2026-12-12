# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

idf_component_register(
    SRCS
        "main.c"
        "kodi_client.c"
        "kodi_discovery.c"
        "kodi_store.c"
        "ui_kodi.c"
    INCLUDE_DIRS
        "."
    PRIV_REQUIRES
        app_settings
        boot_switch
        cjk_font
        screen_dump
        tap_gesture
        ui_bg
        wifi_config
        nvs_flash
        esp_timer
        esp_http_client
        mbedtls
        cjson
        mdns
)
