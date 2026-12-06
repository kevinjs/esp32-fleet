# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

# game：音乐播放器 + 律动弹球（合并 app，单入口两页）
#
# 音乐页的界面与投屏胶水在 components/music_ui（与独立 music app 共用一份源码），
# 这里只剩 app_main（单一显示/播放器/投屏初始化 + 分页容器）、IMU、物理和弹球页。
#
# game_audio.c 已经废弃：它原来自己起一套 DLNA renderer 和播放器初始化，
# 合并后统一由 music_dlna + music_player 承担，所以不再编进固件
# （文件保留在源码里，方便对照旧实现）。
idf_component_register(
    SRCS
        "main.c"
        "game_imu.c"
        "game_logic.c"
        "game_ui.c"
        "ui_trace.c"        # 临时诊断：flush 探针（定位完删掉这行和两个文件）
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
        volume_overlay     # 顶部下拉音量卡片（两页共用）
        music_ui           # 音乐页整页界面 + DLNA 胶水（与 music app 共用）
        audio_player       # music_player_init / status / spectrum
        dlna_renderer
        wifi_config        # 弹球页小字要读 Wi-Fi 状态
        esp_wifi
        nvs_flash
        app_settings       # 亮度跟随 selector 设置页
)
