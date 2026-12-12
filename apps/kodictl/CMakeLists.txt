# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

# kodictl: 局域网 Kodi 遥控器
# 硬件：Waveshare ESP32-S3-Touch-AMOLED-1.75C (ESP32-S3R8 / 466x466 AMOLED)
cmake_minimum_required(VERSION 3.16)

# 共享组件：boot_switch / cjk_font / wifi_config / tap_gesture / ui_bg
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")

# 本 app 不播放音频；共享的 audio_player 依赖本工程未安装的
# esp_audio_codec/esp-dsp，不排除会在 CMake 解析依赖时报 unknown name。
# music_ui / volume_overlay 私有依赖 audio_player，一起排掉。
set(EXCLUDE_COMPONENTS audio_player music_ui volume_overlay)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# 显式版本号：版本只在 app.json 改，两处必须一致（aictl check 会卡）
project(kodictl VERSION 0.4.3)
