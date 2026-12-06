/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 游戏界面：圆形场地 + 重力圆弧 + 小球。
 *
 * 界面只负责画：物理状态全部在 game_logic，重力方向来自 game_imu。
 *
 * 合并 app 之后它只是"分页里的一页"：显示启动、字库初始化、音量卡片都由
 * main.c 统一负责，这里只往给定的页对象上建界面。
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 在 parent（466x466 的页对象）上建游戏界面。
 *
 * 调用前提：显示已启动、已持有 LVGL 锁、game_imu_start() 已经跑过。
 * 内部创建 20ms 定时器推进物理与刷新画面。
 */
esp_err_t game_ui_create(lv_obj_t *parent);

/**
 * @brief 页面可见性：切到别的页时暂停 20ms 定时器（省 CPU，也让物理停住）。
 *
 * 只在 LVGL 任务上下文里调用。
 */
void game_ui_set_active(bool active);

#ifdef __cplusplus
}
#endif
