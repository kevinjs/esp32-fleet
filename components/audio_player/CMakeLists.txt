# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

# audio_player：本地 WAV + DLNA 投屏播放通路 + 48 带频谱
#
# 从 music/main/music_player.c 原样搬过来的（逻辑一行没改，只把参数头换成
# audio_player_cfg.h）。music 与 game 共用同一份，避免 QQ 音乐 CDN 的那些
# 调优（8KB read / 512KB fifo / 预填充 / 关 modem sleep）踩两遍。
idf_component_register(
    SRCS
        "music_player.c"
    INCLUDE_DIRS
        "include"
    PRIV_REQUIRES
        app_settings
        esp_codec_dev      # ES8311 喇叭
        esp_driver_i2s
        esp_audio_codec    # esp_audio_simple_dec：WAV/MP3/FLAC 容器解析 + PCM 解码
        esp-dsp            # 1024 点实数 FFT（dsps_fft2r_fc32），48 带频谱
                           # 注意：组件名就是清单里的 "esp-dsp"，写成 esp_dsp 会解析失败
        esp_http_client    # 投屏流拉取（DLNA 推过来的 mp3/flac URL）
        esp_timer
        spiffs             # storage 分区（读 music-*.wav）
        waveshare__esp32_s3_touch_amoled_1_75c   # bsp_audio_init / speaker_init
)
