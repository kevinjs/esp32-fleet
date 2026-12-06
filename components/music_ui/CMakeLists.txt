# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

# music_ui：音乐播放器整页界面 + DLNA 投屏胶水
#
# 从 music/main 搬到组件里，让两个工程共用同一份源码：
#   - music/  独立音乐播放器 app（保留，可单独编译调试）
#   - game/   合并后的 app（音乐页 + 律动弹球页，左滑切换）
#
# 依赖说明：
#   waveshare bsp 只在 music_ui_start() 这条"独立 app"入口里用到（起显示），
#   合并 app 走的是 music_ui_create(parent)，显示由调用方启动。
idf_component_register(
    SRCS
        "music_ui.c"
        "music_dlna.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        lvgl
    PRIV_REQUIRES
        audio_player        # music_player.h：播放/暂停/进度/频谱
        dlna_renderer       # SSDP + SOAP + GENA
        wifi_config         # 与 selector 共用的 Wi-Fi 凭证与自动连接
        remote_image        # 专辑封面异步下载
        cjk_font            # 共享中文字库
        ui_bg               # 与 selector 一致的背景渐变
        volume_overlay      # 顶部下拉音量卡片
        esp_wifi            # 投屏时关 modem sleep
        esp_netif           # SNTP 校时（https 封面证书校验）
        esp_timer
        heap
        waveshare__esp32_s3_touch_amoled_1_75c   # 仅 music_ui_start() 起显示用
)
