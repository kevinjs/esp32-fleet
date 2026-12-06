# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

# music：独立音乐播放器 app
#
# 界面与投屏胶水已经搬到 components/music_ui（与合并后的 game app 共用一份源码），
# 这里只剩 app_main：NVS / boot_switch / 起播放器 / 起投屏。
idf_component_register(
    SRCS
        "main.c"
    INCLUDE_DIRS
        "."
    PRIV_REQUIRES
        boot_switch
        music_ui            # 整页界面 + DLNA 胶水（与 game 共用）
        audio_player        # music_player_init / status
        app_settings        # 亮度跟随 selector
        esp_wifi
        esp_netif
        nvs_flash
)
