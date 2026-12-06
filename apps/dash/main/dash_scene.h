/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#ifndef DASH_SCENE_H
#define DASH_SCENE_H

#include <stdint.h>

#include "dash_imu.h"
#include "lvgl.h"

/** @brief 建自绘层与验证用的标签（在屏上创建，parent 通常是活动屏） */
void dash_scene_init(lv_obj_t *parent);

/**
 * @brief 每帧推进动画并标脏；dt 单位秒。
 *
 * @param in 感知层快照。传 NULL 时退回内部合成信号 —— 台面演示、或 IMU 起不来
 *           的时候界面仍然是活的（也正好是 0.1.7 之前的行为，便于 A/B 对比）。
 */
void dash_scene_tick(float dt, const dash_imu_frame_t *in);

/** @brief 顶栏状态字（IMU OK / CALIB / SIM）。文字没变就不重绘。 */
void dash_scene_set_tag(const char *text);

/** @brief 取走并清零本统计周期的计数（字节数、DRAW_MAIN 耗时、窗口数、分项耗时） */
void dash_scene_take_stats(uint32_t *bytes, uint32_t *draw_us, uint32_t *rects,
                           uint32_t el_us[4]);

/** @brief 当前路面几何参数的静态字符串（"H=.. vis=.. off0=.. duty=.."），用于日志自检 */
const char *dash_scene_geom_str(void);

#endif /* DASH_SCENE_H */
