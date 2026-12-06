# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

# gmeter: 骑行加速度指示器
# 硬件：Waveshare ESP32-S3-Touch-AMOLED-1.75C (ESP32-S3R8 / 466x466 AMOLED)
cmake_minimum_required(VERSION 3.16)

# 共享组件只引入本工程实际用到的那个：
#   boot_switch：长按 BOOT 返回 selector、启动失败自动回退
# 不要写成整个 ../components 目录：audio_player 等组件依赖本工程没装的托管组件
# （esp_audio_codec / esp-dsp），只要被扫描到，CMake 在展开依赖阶段就会
# 报 "Failed to resolve component 'esp_audio_codec'"。在 IDF 6.x 里
# EXCLUDE_COMPONENTS 已经拦不住这一步（它只在组件列表裁剪时才生效）。
# 以后需要别的共享组件，就在这里逐个追加子目录。
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../components/boot_switch"
    "${CMAKE_CURRENT_LIST_DIR}/../../components/screen_dump"
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# VERSION 必须和 app.json 的 version 一致：selector 显示的就是 esp_app_desc 里的版本
project(gmeter VERSION 1.0.0)
