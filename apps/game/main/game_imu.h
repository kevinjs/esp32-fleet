/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 重力方向感应（QMI8658，I2C 0x6B/0x6A）。
 *
 * 只关心一件事：设备屏幕平面内，"重力指向哪一侧"。
 * 手持设备绕屏幕法线转动时，这个方向会跟着转，正好用来驱动圆弧沿圆周移动。
 *
 * 与 gmeter 的 gmeter_imu.c 是同一套硬件访问方式，但那边带线性加速度分离
 * 和标定流程，这里只需要重力方向，所以单独实现一份轻量的。
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

/** @brief 初始化 IMU 并启动采样任务（10ms 一次） */
esp_err_t game_imu_start(void);

/**
 * @brief 取当前重力方向。
 *
 * @param deg_out 输出：屏幕平面内重力方位角，0° = 12 点方向，顺时针增大，范围 0~360
 * @param mag_out 输出：屏幕平面内重力分量大小（m/s²），可为 NULL
 * @return true 表示数据有效（|g_xy| 足够大）；false 表示设备接近平放，方向不可信，
 *         此时 deg_out 保持上一次的值
 */
bool game_imu_get(float *deg_out, float *mag_out);
