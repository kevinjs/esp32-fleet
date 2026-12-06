/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 音乐播放器整页界面：渐变背景 + 曲目/格式/状态文字 + 圆周律动 + 播放按钮。
 *
 * 两个入口：
 *   music_ui_start()          独立 app（music/）用：自己起显示 + 加锁 + 建页面
 *   music_ui_create(parent)   合并 app（game/）用：在给定的页对象上建界面，
 *                             显示与锁由调用方负责（同一个进程里还有别的页）
 *
 * 界面只读播放器快照，不碰解码器和文件；按钮点击只是 music_player_toggle()。
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 独立 app 入口：启动显示、加锁、在活动屏幕上建界面、挂音量卡片。
 *
 * 首帧出来后调用方应立刻 boot_switch_mark_boot_ok()。
 */
esp_err_t music_ui_start(void);

/**
 * @brief 在 parent 上构建整页界面。
 *
 * 调用前提：显示已经启动、已持有 LVGL 锁、字库已 init（cjk_font_init）。
 * parent 应当是一个 466x466、不可滚动的页对象（位于屏幕原点或分页容器里）。
 */
esp_err_t music_ui_create(lv_obj_t *parent);

/**
 * @brief 页面可见性：不在前台时停掉刷新/频谱定时器。
 *
 * 只在 LVGL 任务上下文里调用（分页滚动结束回调）。停掉后不再产生任何重绘，
 * 但音频照常播放 —— 切到游戏页时音乐不断。
 */
void music_ui_set_active(bool active);

#ifdef __cplusplus
}
#endif
