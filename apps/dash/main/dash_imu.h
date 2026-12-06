/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/**
 * dash 的车辆动力学感知层（阶段四 M1）
 *
 * 链路：QMI8658(200 Hz 采样, core 0) -> 四元数姿态融合(Mahony, 自适应可信度)
 *       -> 比力转运动加速度(重力补偿) -> 设备系转车辆系(安装标定存 NVS)
 *       -> 低通 + 死区 -> 质量分级 -> 快照
 *
 * 对外只暴露"车辆系、重力已补偿"的物理量，渲染层不关心传感器细节。
 * 坐标系：X 车头向前、Y 车身向右、Z 向上；加速度单位 G，横摆角速度单位 °/s。
 * 约定：右转时 yaw_dps > 0（绕车辆向上轴的右手旋转方向取反）。
 *
 * 安装约定（固定支架）：屏幕朝驾驶员，屏幕背面朝车头，即"车头 = 设备 -Z"。
 * 俯仰/横滚由重力实测得出，只有航向（车头在水平面内的朝向）来自这条约定 ——
 * 所以屏幕不能几乎朝上/朝下装，那样标定会被拒绝。
 */

typedef enum {
    DASH_IMU_QUALITY_INVALID = 0,   /* 读不到 / 熔断：上层应停止动态反馈 */
    DASH_IMU_QUALITY_DEGRADED,      /* 可用但不可信：收敛中 / 振动大 / 未标定 */
    DASH_IMU_QUALITY_VALID,
} dash_imu_quality_t;

typedef struct {
    float ax_g;                      /* 纵向：+ 加速、- 减速（含发动机制动） */
    float ay_g;                      /* 横向：+ 向右（向心方向） */
    float az_g;                      /* 垂向：+ 向上（已扣重力） */
    float yaw_dps;                   /* 横摆角速度：+ 右转 */
    float pitch_deg;                 /* 车头抬起为正（仅日志/后续阶段用） */
    float roll_deg;                  /* 右侧下沉为正（仅日志/后续阶段用） */
    dash_imu_quality_t quality;
    uint32_t seq;
    int64_t t_us;
} dash_imu_frame_t;

typedef enum {
    DASH_IMU_CALIB_IDLE = 0,         /* 还没开始（可能是没数据） */
    DASH_IMU_CALIB_RUNNING,          /* 正在采 3 s，需要设备静止 */
    DASH_IMU_CALIB_DONE,
    DASH_IMU_CALIB_FAILED,
} dash_imu_calib_t;

/** @brief 上一次标定失败的原因，给屏幕/日志用（成功时为 NONE） */
typedef enum {
    DASH_IMU_FAIL_NONE = 0,
    DASH_IMU_FAIL_FLAT,      /* 屏幕几乎朝上/朝下：车头方向解不出来 */
    DASH_IMU_FAIL_MOVING,    /* |f| 偏离 1G 或陀螺不稳：车在动 / 手在抖 */
    DASH_IMU_FAIL_SENSOR,    /* 采样太少：I2C 读不到 */
} dash_imu_fail_t;

/**
 * @brief 初始化传感器并起 200 Hz 采样任务（pin 在 core 0，不占 LVGL 那个核）。
 *
 * NVS 里有安装标定时直接可用；没有时输出全 0、质量 DEGRADED，**不会自动标定**
 * （自动标定会在台面上把"屏幕朝上"当安装姿态学进去，标出来的横向是错的）。
 * 装到车上、车停稳后短按 BOOT 一次即可：1.2 s 静置 + 3 s 采样 -> 陀螺零偏 +
 * 安装矩阵 + 加速度计标度修正 -> 写回 NVS。
 */
esp_err_t dash_imu_start(void);

/** @brief 取最新一帧快照。返回 false 表示还没有任何有效数据。 */
bool dash_imu_read(dash_imu_frame_t *out);

/** @brief 请求一次静止标定（异步，3 s）。返回后轮询 dash_imu_calib_state()。 */
void dash_imu_request_calib(void);

/** @brief 标定状态；DONE/FAILED 在下一次 request 之前保持不变（FAILED 5 s 后自动收回）。 */
dash_imu_calib_t dash_imu_calib_state(void);

/** @brief 上次标定失败的原因（见 dash_imu_fail_t）；失败时屏幕用这个给出可操作的提示。 */
dash_imu_fail_t dash_imu_calib_fail(void);

/** @brief 当前是否已有一份可用的安装标定（NVS 里存在且校验通过）。 */
bool dash_imu_mount_ready(void);
