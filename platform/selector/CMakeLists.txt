# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.16)

# 共享组件（boot_switch / cjk_font / ui_bg / app_settings ...）
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")

# selector 不播音频：排除 audio_player。
# 它 PRIV_REQUIRES esp_audio_codec / esp-dsp，而 selector 的 managed_components 里
# 没有这两个托管组件；不排除的话 CMake 在解析依赖时会直接报
# "Failed to resolve component 'esp_audio_codec' required by component 'audio_player'"。
#
# music_ui / volume_overlay 同理：它们都（间接）依赖 audio_player。EXTRA_COMPONENT_DIRS
# 里的组件默认全部参与构建，只排 audio_player 不够——5eb6df1 抽出这两个组件之后，
# selector 的 configure 就再也过不去了（报的是同样的 esp_audio_codec 解析失败）。
set(EXCLUDE_COMPONENTS audio_player music_ui volume_overlay)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# selector 的版本取 1.0.0，和 ota 槽里的 app 版本号分开看（selector 现在跑在 factory）
project(selector VERSION 1.0.0)
