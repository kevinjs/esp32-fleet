/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化显示、中文字库并构建遥控器界面。
 *
 * 内部会读取 NVS 里上次的连接参数并交给 kodi_client 连接。
 */
esp_err_t ui_kodi_start(void);

/**
 * @brief 把所有已注册的 pointer 输入设备调成界面用的滚动/惯性参数。
 *
 * `screen_dump_start()` 会在 UI 之后再造一个合成触摸 indev，
 * 它在创建时拿不到本页的参数（LVGL 没有 scroll_throw 的 getter），
 * 所以在 main 里补一次，让注入手势的手感和真实手指一致。
 */
void ui_kodi_indev_tuning(void);

#ifdef __cplusplus
}
#endif
