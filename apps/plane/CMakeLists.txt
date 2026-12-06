# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

# plane: 长空 —— 体感避障飞机（倾斜控制，圆屏内躲障碍）
# 硬件：Waveshare ESP32-S3-Touch-AMOLED-1.75C (ESP32-S3R8 / 466x466 AMOLED)
cmake_minimum_required(VERSION 3.16)

# 只引本工程用到的共享组件。不能写成整个 ../components 目录：
# audio_player 等组件依赖本工程没装的托管组件（esp_audio_codec / esp-dsp），
# 只要被扫描到，CMake 在展开依赖阶段就会报 "Failed to resolve component"。
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../components/screen_dump"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/boot_switch"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/cjk_font"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/ui_bg"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/app_settings"
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# 显式给 VERSION：不写会退化成 git describe（带 '-' 的串），
# selector 解析 app-<id>-<ver>.bin 时会切错 id。
project(plane VERSION 0.1.0)
