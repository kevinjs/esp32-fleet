/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * plane_imu：QMI8658 采样 + 互补滤波姿态
 *
 * 与 gmeter 的 gmeter_imu + gmeter_attitude 同一套模型（轴向、符号、
 * 补偿系数都照抄实测结果），只是本工程只需要 {roll, pitch} 两个角：
 *
 *   IMU 轴向（实测）：+X = 屏幕上方，+Y = 屏幕右方，+Z = 屏幕法线
 *   竖直握持：accel ≈ (+9.8, 0, 0) -> pitch = 0
 *   屏幕平放：accel ≈ (0, 0, +9.8) -> pitch = +90°
 *
 * 为什么要陀螺：加速度计解算的时间常数在 0.5 s 量级，快速倾斜会滞后 3~4 帧；
 * 这里用陀螺积分负责快、加速度计负责准（k=0.02），并在 |a| 偏离 1g 时
 * 压低加速度计权重（手腕急停急起的线性加速度会带来十几度假俯仰）。
 *
 * 注意：这里拿到的 roll 符号取决于 +Y 的实际指向，**不要在公式里硬编码方向**，
 * 方向校正统一由 plane_config.h 的 PLANE_ROLL_SIGN / PLANE_PITCH_SIGN 负责。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float roll;     /**< 屏幕平面内倾角，±180° */
    float pitch;    /**< 屏幕法线偏离竖直的角度，竖直 0°、平放 +90° */
    bool valid;     /**< 是否已经解出过有效姿态 */
    uint32_t seq;   /**< 采样序号，用于判断是否拿到新帧 */
} plane_imu_sample_t;

/**
 * @brief 初始化 QMI8658 并起 100 Hz 采样任务。
 *
 * 失败（I2C 无响应）时返回错误，游戏降级为触摸拖动。
 */
esp_err_t plane_imu_start(void);

/**
 * @brief 取最近一帧姿态（拷贝，不阻塞采样任务）。
 *
 * @return true 表示已经至少有一帧有效数据
 */
bool plane_imu_read(plane_imu_sample_t *out);

#ifdef __cplusplus
}
#endif
