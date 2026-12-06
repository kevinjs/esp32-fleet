/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 姿态解算：加速度计 + 陀螺仪互补滤波，输出地平仪需要的俯仰/滚转。
 *
 * IMU 轴向（实测）：+X = 屏幕上方（纵向/车前后），+Y = 屏幕右方（横向），
 *                   +Z = 屏幕法线（朝外）。
 *
 * 零姿态约定 = **竖直握持**（屏幕面向用户、顶部朝上）：
 *   此时加速度计读到的是 +X 方向的 1g，pitch = roll = 0，
 *   地平仪上就是"天空在上、地面在下、分界线水平"。
 *   屏幕朝上平放 → pitch = +90°（抬头到底）；
 *   屏幕朝下平放 → pitch = -90°。
 *   |pitch| > 81° 时屏幕平面内的"上"方向退化，roll 交给陀螺积分、不做加速度计校正。
 *
 * 为什么不用 gmeter_filter_tilt_deg()：
 *   那个是纯重力方向解算，时间常数 0.5 s，快速翻转时地平线要"追"半秒；
 *   而且骑行加减速会污染重力方向（3 m/s² 的加速 ≈ 17° 的假俯仰）。
 *   这里用陀螺积分做快速响应、加速度计做慢速校正（互补滤波），
 *   并在 |a| 明显偏离 1 g 时把校正权重压小，避免加减速把姿态拉歪。
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float roll_deg;   /**< 滚转：右倾为正，范围 ±180 */
    float pitch_deg;  /**< 俯仰：抬头（屏幕转向朝上）为正，范围 ±90 */
    float k;          /**< 互补系数，越大越信加速度计 */
    bool  seeded;     /**< 是否已用第一帧初始化 */
} gmeter_attitude_t;

/** @brief 初始化；k 建议 0.02（约 0.5 s 时间常数），传 0 则用默认值。 */
void gmeter_attitude_init(gmeter_attitude_t *a, float k);

/** @brief 丢掉内部状态，下一次 update 用加速度计重新定基准。 */
void gmeter_attitude_reset(gmeter_attitude_t *a);

/**
 * @brief 单步更新。
 *
 * @param accel 加速度（m/s²，含重力，已去零偏）
 * @param gyro  角速度（°/s，已去零偏），可为 NULL
 * @param dt_s  本次采样间隔（s）
 */
void gmeter_attitude_update(gmeter_attitude_t *a, const float accel[3],
                            const float gyro[3], float dt_s);

#ifdef __cplusplus
}
#endif
