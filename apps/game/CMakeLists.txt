# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

# game: 律动弹球（重力控制的圆内接球）
# 硬件：Waveshare ESP32-S3-Touch-AMOLED-1.75C (ESP32-S3R8 / 466x466 AMOLED)
cmake_minimum_required(VERSION 3.16)

# 共享组件：boot_switch（长按 BOOT 回 selector）、cjk_font、ui_bg
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# 版本号会写进 esp_app_desc。不写 VERSION 会退化成 git describe（"a61a01e-dirty"），
# 那种串带 '-'，selector 解析 app-<id>-<ver>.bin 时会切错 id，必须显式给。
project(game VERSION 0.9.3)
