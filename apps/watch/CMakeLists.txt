# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

# watch: 多功能怀表（圆形表盘 + 秒表）
# 硬件：Waveshare ESP32-S3-Touch-AMOLED-1.75C (ESP32-S3R8 / 466x466 AMOLED)
cmake_minimum_required(VERSION 3.16)

# 共享组件：boot_switch（长按 BOOT 回 selector）、cjk_font、wifi_config、tap_gesture
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")
# watch 不播放音频：排除共享的 audio_player（它依赖 esp_audio_codec/esp-dsp，
# 本工程没装这两个托管组件，不排除会导致 CMake 解析依赖时报 unknown name）。
# music_ui / volume_overlay 也私有依赖 audio_player，只排 audio_player 不够
# （selector 的 CMakeLists 里有同样的说明），一起排掉。
set(EXCLUDE_COMPONENTS audio_player music_ui volume_overlay)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# 显式版本号：不写会退化成 git describe，字符串里带 '-'，打包时按
# app-<id>-<ver>.bin 解析会切错 id。
project(watch VERSION 0.2.4)
