/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include <string.h>

#include "gmeter_attitude.h"
#include "gmeter_config.h"

#define ATT_PI       3.14159265358979f
#define ATT_RAD2DEG  (180.0f / ATT_PI)
#define ATT_G        9.80665f

/** @brief 把角度折到 ±180 */
static float wrap180(float deg)
{
    while (deg > 180.0f) {
        deg -= 360.0f;
    }
    while (deg < -180.0f) {
        deg += 360.0f;
    }
    return deg;
}

void gmeter_attitude_init(gmeter_attitude_t *a, float k)
{
    if (a == NULL) {
        return;
    }
    memset(a, 0, sizeof(*a));
    a->k = (k > 0.0f) ? k : 0.02f;
}

void gmeter_attitude_reset(gmeter_attitude_t *a)
{
    if (a == NULL) {
        return;
    }
    a->seeded = false;
}

void gmeter_attitude_update(gmeter_attitude_t *a, const float accel[3],
                            const float gyro[3], float dt_s)
{
    if (a == NULL || accel == NULL) {
        return;
    }
    if (dt_s <= 0.0f || dt_s > 0.5f) {
        dt_s = 0.01f;   /* 首帧或被长时间抢占，退回名义周期 */
    }

    const float norm = sqrtf(accel[0] * accel[0] + accel[1] * accel[1] +
                             accel[2] * accel[2]);
    if (norm < 1e-3f) {
        return;         /* 自由落体或读数为空，这一帧没有可用参考 */
    }
    const float nx = accel[0] / norm;
    const float ny = accel[1] / norm;
    const float nz = accel[2] / norm;

    /*
     * IMU 轴向（实测：竖直握持时 gx≈9.8、平放时 gz≈9.8）：
     *   +X = 屏幕上方（纵向 / 车前后）
     *   +Y = 屏幕右方（横向 / 左右）
     *   +Z = 屏幕法线（朝外）
     * 加速度计静止读数指向"上"，于是：
     *   roll  —— 这个"上"在屏幕平面内的方向 (nx, ny) 相对 +X 的偏角；
     *            roll = 0 时天地分界线水平、天空在上。
     *   pitch —— 屏幕法线方向的"上"分量：竖直握持 0°，屏幕朝上平放 +90°。
     * 屏幕几乎水平时 (nx, ny) 只剩噪声，roll 无解（万向节锁），此时跳过校正。
     */
    const float rho = sqrtf(nx * nx + ny * ny);
    const bool roll_valid = (rho > 0.15f);      /* 约相当于 |pitch| < 81° */
    const float roll_acc = atan2f(ny, nx) * ATT_RAD2DEG;
    const float pitch_acc = atan2f(nz, rho) * ATT_RAD2DEG;

    if (!a->seeded) {
        a->roll_deg = roll_valid ? roll_acc : 0.0f;
        a->pitch_deg = pitch_acc;
        a->seeded = true;
        return;
    }

    /* 1) 陀螺积分：负责快速响应（roll 绕 Z，pitch 绕 Y） */
    if (gyro != NULL) {
        a->roll_deg += GMETER_ATT_GYRO_ROLL_SIGN * gyro[2] * dt_s;
        a->pitch_deg += GMETER_ATT_GYRO_PITCH_SIGN * gyro[1] * dt_s;
    }
    a->roll_deg = wrap180(a->roll_deg);

    /* 2) 加速度计校正：动态加速度越大，越不要信它 */
    float k = a->k;
    const float g_err = fabsf(norm - ATT_G) / ATT_G;
    if (g_err > GMETER_ATT_ACCEL_TRUST_ERR) {
        k *= 0.1f;
    }
    if (g_err > GMETER_ATT_ACCEL_IGNORE_ERR) {
        k = 0.0f;
    }

    if (roll_valid) {
        a->roll_deg += k * wrap180(roll_acc - a->roll_deg);
    }
    a->pitch_deg += k * wrap180(pitch_acc - a->pitch_deg);

    /* 3) 俯仰限幅：±90° 是平放，再往外解算就没有意义了 */
    if (a->pitch_deg > GMETER_ATT_PITCH_LIMIT) {
        a->pitch_deg = GMETER_ATT_PITCH_LIMIT;
    } else if (a->pitch_deg < -GMETER_ATT_PITCH_LIMIT) {
        a->pitch_deg = -GMETER_ATT_PITCH_LIMIT;
    }
}
