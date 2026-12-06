# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

# hello-app: 最小可安装 app
#
# 复制到 apps/<id> 后由 aictl new 改掉 project 名与版本；
# EXTRA_COMPONENT_DIRS 对 examples/<x> 和 apps/<id> 两种位置都是两级上级，
# 所以这份文件搬过去不用改路径。
cmake_minimum_required(VERSION 3.16)

# 共享组件：boot_switch（长按 BOOT 回 selector）、ui_bg（与 selector 同款渐变背景）、
# tap_gesture 等。只引需要的，整个目录会把 audio_player 等重组件卷进来。
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# 显式 VERSION：不写会退化成 git describe（字符串里带 '-'），
# 而镜像库文件名是 app-<id>-<ver>.bin，版本必须干净。
project(hello VERSION 0.1.0)
