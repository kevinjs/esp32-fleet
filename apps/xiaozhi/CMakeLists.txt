# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

# xiaozhi: 小智语音助手（原生 ESP-IDF 实现，不依赖 Brookesia）
# 硬件：Waveshare ESP32-S3-Touch-AMOLED-1.75C (ESP32-S3R8 / 466x466 AMOLED)
cmake_minimum_required(VERSION 3.16)

# 共享组件（boot_switch：长按 BOOT 回 selector、启动失败自动回退）
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")
# xiaozhi 用自己的音频通路（xz_audio）：排除共享的 audio_player。
# 它依赖 esp-dsp，本工程没装该托管组件；而 music_ui / volume_overlay 又
# 私有依赖 audio_player，只排 audio_player 不够——music_ui 是从 music app
# 抽出来的整页播放器界面，xiaozhi 用不到，一并排掉才不会在解析依赖时报
# "Failed to resolve component 'esp-dsp'"。
set(EXCLUDE_COMPONENTS audio_player music_ui volume_overlay)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# VERSION 必须和 app.json 的 version 一致：selector 显示的就是 esp_app_desc 里的版本
project(xiaozhi VERSION 0.1.8)
