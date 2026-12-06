# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

idf_component_register(
    SRCS
        "main.c"
        "xz_audio.c"
        "xz_ui.c"
        "xz_wifi.c"
        "xz_chat.c"
    INCLUDE_DIRS
        "."
    # 中文字库与表情包都不在镜像里：由 components 从 storage 分区读取
    PRIV_REQUIRES
        screen_dump
        boot_switch
        wifi_config
        cjk_font
        face_avatar
        ui_bg
        app_settings
        esp_xiaozhi
        mcp-c-sdk
        esp_audio_codec
        esp_codec_dev
        esp_driver_i2s
        esp_driver_gpio
        esp_wifi
        esp_netif
        esp_event
        nvs_flash
        esp_timer
)
