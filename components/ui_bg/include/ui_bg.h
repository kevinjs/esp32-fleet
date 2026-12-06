/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 斜向渐变背景（selector 与各 app 共用）
 *
 * LVGL 的 bg_grad_dir 只有竖直/水平两档，给不了任意角度，所以这里在 PSRAM 里
 * 生成一张 466x466 RGB565 的渐变图当 bg_image 铺上去，一张图所有页面复用。
 *
 * 用法：
 *     ui_bg_apply(scr);      // 铺在整屏容器上，子对象保持透明即可看到渐变
 */
#pragma once

#include "lvgl.h"

#define UI_BG_COLOR_TOP     0x07070E    /* 渐变起点：顶部近黑 */
#define UI_BG_COLOR_BOTTOM  0x1A1230    /* 渐变终点：暗紫 */
#define UI_BG_TILT_DEG      30.0f       /* 渐变轴相对竖直方向的夹角（顺时针倾斜） */
#define UI_BG_SIZE          466         /* 生成图的边长（屏幕分辨率） */

/**
 * @brief 给对象铺斜向渐变背景（首次调用时生成图，之后复用）。
 *
 * 生成失败（PSRAM 不足）时退化为纯 UI_BG_COLOR_TOP 底色，不会崩。
 */
void ui_bg_apply(lv_obj_t *obj);

/**
 * @brief 把这张壁纸画进 layer 的 (x, y)..(x+UI_BG_SIZE-1, y+UI_BG_SIZE-1)（绝对坐标）。
 *
 * 给"背景固定、只有上层元素滑动"的分页用：每页在 DRAW_MAIN 里按**屏幕坐标**
 * 调用一次，页面被横向平移时壁纸仍钉在屏幕原点，看起来完全不动；反过来，
 * 任何一次局部重绘（小球挪走的旧位置、滑动时新露出的那一条）也由这一层直接
 * 补上壁纸，不会先露底色再跳变。
 *
 * 必须在 LVGL 绘制上下文（DRAW_MAIN 之类的事件回调）里调用。
 */
void ui_bg_draw(lv_layer_t *layer, int32_t x, int32_t y);
