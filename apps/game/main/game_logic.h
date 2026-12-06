/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 游戏状态机（与界面解耦）。
 *
 * 坐标约定：以屏幕中心为原点，x 向右、y 向下（与 LVGL 一致）。
 * 角度约定：0° = 12 点方向，顺时针增大，范围 0~360。
 *
 * 弧面：圆弧内沿是"底座"，25 个采样点各自向内长出一根针，针尖半径由音乐频谱
 * 驱动（安静时退化成平滑圆弧）。物理碰撞用的就是这 25 个针尖连成的折线，
 * 所以"看到的波形"和"球撞到的波形"是同一份数据。
 *
 * 所有函数只在 LVGL 任务里调用（界面定时器），不做加锁。
 */
#pragma once

#include <stdbool.h>

typedef struct {
    bool  over;       /* 球撞到没有圆弧的圆边 */
    int   score;      /* 接住的次数 */
    float bx;         /* 球位置（相对屏幕中心） */
    float by;
    float arc_deg;    /* 圆弧中心角 */
} game_view_t;

/**
 * @brief 重开一局。
 *
 * @param arc_deg 圆弧初始位置；球会朝这个方向飞出，所以第一下必定接住
 */
void game_reset(float arc_deg);

/**
 * @brief 推进一帧。
 *
 * @param dt_s         距离上一帧的秒数
 * @param gravity_deg  重力方向（0~360）；gravity_valid=false 时忽略
 * @param gravity_valid 为 false 表示屏幕接近平放，方向不可信，圆弧保持原位
 */
void game_step(float dt_s, float gravity_deg, bool gravity_valid);

/** @brief 读当前状态供界面渲染 */
void game_view(game_view_t *out);

/* -------------------------------------------------------------------------- */
/*  频谱波形                                                                    */
/* -------------------------------------------------------------------------- */

/**
 * @brief 灌入一帧频谱能量，换算成 25 个针尖半径。
 *
 * @param bands      频带能量数组（0..1），低频在前；NULL / count<=0 表示静音
 * @param band_count 频带数（与界面无关，内部按比例分组到 25 个采样点）
 *
 * 内部做三件事：分组取均值 -> [1,2,1]/4 平滑 -> 邻点斜率限幅，
 * 最后按上升/下降不同的系数做时间平滑，避免边界剧烈抖动把球"抽"飞。
 */
void game_set_wave(const float *bands, int band_count);

/**
 * @brief 取 25 个针尖半径（像素，从屏幕中心算起）。
 *
 * 返回实际写入的点数。界面直接用它画针，不要自己再算一遍 —— 视觉与物理必须同源。
 */
int game_surface(float *r_out, int max_count);

/** @brief 底座（弧线内沿）半径，界面画弧用 */
float game_surface_base(void);

/**
 * @brief 针根半径（= 底座内沿 - 悬空距离），界面画针的起点用。
 *
 * 静音时针长是 GAME_NEEDLE_MIN（与底座线宽一致），所以针尖落在
 * `game_needle_root() - GAME_NEEDLE_MIN`，看起来是一圈悬空的小刻度。
 */
float game_needle_root(void);
