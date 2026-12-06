/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * volume_overlay：全局音量卡片
 *
 * 交互：在屏幕顶部（100 px 内）按下往下拖 30 px 以上 → 卡片从顶部滑入；
 *       卡里拖滑块实时调音量；2.2 s 无操作自动收起；点卡片外面也能收起。
 *
 * 真值链：滑块 → music_player_set_volume()（软件增益 + 斜坡）→
 *         audio_player 内部 400 ms 去抖后写进 app_settings(NVS)，
 *         所以下一个 app 拿到的也是同一个音量。
 *
 * 两个 app 用法相同，一行：
 *     volume_overlay_init(lv_screen_active());
 */
#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 在 parent 上创建音量卡片，并挂好下拉手势
 *
 * parent 一般是 lv_screen_active()。可以重复调用（会先拆掉旧的）。
 */
void volume_overlay_init(lv_obj_t *parent);

/** @brief 主动展开（一般只有调试用得到） */
void volume_overlay_show(void);

/** @brief 主动收起 */
void volume_overlay_hide(void);

/** @brief 卡片当前是否展开 */
bool volume_overlay_is_open(void);

#ifdef __cplusplus
}
#endif
