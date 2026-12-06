/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

/* BSP 只用来拿 I2C 总线句柄（bsp_i2c_get_handle 内部会按需初始化） */
#include "bsp/esp-bsp.h"

/*
 * qmi8658.h 无条件 #define M_PI，与 IDF v6 (picolibc) 的 math.h 冲突，
 * 官方示例 04_Immersive_block 也用同样的办法绕开。
 */
#ifdef M_PI
#undef M_PI
#endif
#include "qmi8658.h"

#include "plane_config.h"
#include "plane_imu.h"

static const char *TAG = "plane.imu";

/* ---------------- 姿态解算参数（与 gmeter 一致） ---------------- */
#define ATT_PI              3.14159265358979f
#define ATT_RAD2DEG         (180.0f / ATT_PI)
#define ATT_G               9.80665f
#define ATT_K               0.05f       /* 互补系数：200 Hz 采样下约 0.1 s 时间常数 */
#define ATT_GYRO_ROLL_SIGN  (1.0f)
#define ATT_GYRO_PITCH_SIGN (-1.0f)
#define ATT_ACCEL_TRUST_ERR 0.10f       /* |a| 偏 10% 开始降权 */
#define ATT_ACCEL_IGNORE_ERR 0.35f      /* 偏 35% 完全不信加速度计 */
#define ATT_PITCH_LIMIT     89.0f

/* ---------------- QMI8658 ---------------- */
/* 不同板卡 SA0 接法可能不同，按 0x6B → 0x6A 探测 */
static const uint8_t s_addr_candidates[] = {0x6B, 0x6A};

static qmi8658_dev_t s_dev;
static uint8_t s_addr_used = 0;
static bool s_sensor_ready = false;

/* 采样任务与游戏线程之间的一写一读快照 */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static plane_imu_sample_t s_snapshot;

/* 姿态状态只被采样任务访问 */
static struct {
    float roll, pitch;
    bool seeded;
} s_att;

/* -------------------------------------------------------------------------- */
/*  互补滤波                                                                    */
/* -------------------------------------------------------------------------- */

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

static void att_update(const float accel[3], const float gyro[3], float dt_s)
{
    if (dt_s <= 0.0f || dt_s > 0.5f) {
        dt_s = PLANE_IMU_PERIOD_MS / 1000.0f;
    }

    const float norm = sqrtf(accel[0] * accel[0] + accel[1] * accel[1] +
                             accel[2] * accel[2]);
    if (norm < 1e-3f) {
        return;
    }
    const float nx = accel[0] / norm;
    const float ny = accel[1] / norm;
    const float nz = accel[2] / norm;

    /*
     * roll  —— "上"在屏幕平面内的方向 (nx, ny) 相对 +X 的偏角；
     * pitch —— 屏幕法线的"上"分量：竖直握持 0°，平放 +90°。
     * 屏幕几乎水平时 (nx, ny) 只剩噪声，roll 无解（万向节锁），跳过校正。
     */
    const float rho = sqrtf(nx * nx + ny * ny);
    const bool roll_valid = (rho > 0.15f);
    const float roll_acc = atan2f(ny, nx) * ATT_RAD2DEG;
    const float pitch_acc = atan2f(nz, rho) * ATT_RAD2DEG;

    if (!s_att.seeded) {
        s_att.roll = roll_valid ? roll_acc : 0.0f;
        s_att.pitch = pitch_acc;
        s_att.seeded = true;
        return;
    }

    /* 1) 陀螺积分：负责快速响应（roll 绕 Z，pitch 绕 Y） */
    s_att.roll += ATT_GYRO_ROLL_SIGN * gyro[2] * dt_s;
    s_att.pitch += ATT_GYRO_PITCH_SIGN * gyro[1] * dt_s;
    s_att.roll = wrap180(s_att.roll);

    /* 2) 加速度计校正：动态加速度越大，越不要信它 */
    float k = ATT_K;
    const float g_err = fabsf(norm - ATT_G) / ATT_G;
    if (g_err > ATT_ACCEL_TRUST_ERR) {
        k *= 0.1f;
    }
    if (g_err > ATT_ACCEL_IGNORE_ERR) {
        k = 0.0f;
    }

    if (roll_valid) {
        s_att.roll += k * wrap180(roll_acc - s_att.roll);
    }
    s_att.pitch += k * wrap180(pitch_acc - s_att.pitch);

    /* 3) 俯仰限幅：±90° 是平放，再往外解算没有意义 */
    if (s_att.pitch > ATT_PITCH_LIMIT) {
        s_att.pitch = ATT_PITCH_LIMIT;
    } else if (s_att.pitch < -ATT_PITCH_LIMIT) {
        s_att.pitch = -ATT_PITCH_LIMIT;
    }
}

/* -------------------------------------------------------------------------- */
/*  驱动                                                                        */
/* -------------------------------------------------------------------------- */

static esp_err_t sensor_init(void)
{
    if (s_sensor_ready) {
        return ESP_OK;
    }

    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == NULL) {
        ESP_LOGE(TAG, "I2C bus is not available");
        return ESP_FAIL;
    }

    esp_err_t err = ESP_FAIL;
    for (size_t i = 0; i < sizeof(s_addr_candidates); i++) {
        err = qmi8658_init(&s_dev, bus, s_addr_candidates[i]);
        if (err == ESP_OK) {
            s_addr_used = s_addr_candidates[i];
            break;
        }
        ESP_LOGW(TAG, "no response at 0x%02X (%s)", s_addr_candidates[i], esp_err_to_name(err));
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "qmi8658 not found at 0x6B/0x6A, check I2C (SDA=15 SCL=14)");
        return err;
    }

    /* 加速度：±8G / 500Hz，单位 m/s² */
    err = qmi8658_set_accel_range(&s_dev, QMI8658_ACCEL_RANGE_8G);
    if (err == ESP_OK) {
        err = qmi8658_set_accel_odr(&s_dev, QMI8658_ACCEL_ODR_500HZ);
    }
    if (err == ESP_OK) {
        qmi8658_set_accel_unit_mps2(&s_dev, true);
        /* 陀螺：256dps 足够（单局手腕转动不会超过 ±90°），分辨率更好 */
        err = qmi8658_set_gyro_range(&s_dev, QMI8658_GYRO_RANGE_256DPS);
    }
    if (err == ESP_OK) {
        err = qmi8658_set_gyro_odr(&s_dev, QMI8658_GYRO_ODR_500HZ);
    }
    if (err == ESP_OK) {
        qmi8658_set_gyro_unit_dps(&s_dev, true);
        err = qmi8658_enable_sensors(&s_dev, QMI8658_ENABLE_ACCEL | QMI8658_ENABLE_GYRO);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "sensor config failed: %s", esp_err_to_name(err));
        return err;
    }

    s_sensor_ready = true;
    ESP_LOGI(TAG, "IMU ready @0x%02X: accel 8G/500Hz, gyro 256dps/500Hz", s_addr_used);
    return ESP_OK;
}

/**
 * @brief 200 Hz 采样任务。
 *
 * 只做"读 → 滤波 → 发布快照"，不碰 LVGL，也不等待任何东西；
 * 游戏侧 60 Hz tick 每帧读最近一帧，姿态最多旧 5 ms。
 * 采样率不能再降：100 Hz 时一帧要等 10 ms，叠加 16 ms tick 与 16 ms 刷新，
 * 倾斜到画面动起来的延迟会明显到能感觉出来。
 */
static void imu_task(void *arg)
{
    (void)arg;

    float accel[3] = {0};
    float gyro[3] = {0};
    int64_t last_us = esp_timer_get_time();
    int64_t next_log_us = last_us + 1000000;
    TickType_t last_wake = xTaskGetTickCount();
    uint32_t ok_cnt = 0;
    uint32_t err_cnt = 0;

    while (true) {
        const int64_t now_us = esp_timer_get_time();
        float dt_s = (now_us - last_us) * 1e-6f;
        last_us = now_us;

        qmi8658_data_t data = {0};
        if (qmi8658_read_sensor_data(&s_dev, &data) == ESP_OK) {
            accel[0] = data.accelX;
            accel[1] = data.accelY;
            accel[2] = data.accelZ;
            gyro[0] = data.gyroX;
            gyro[1] = data.gyroY;
            gyro[2] = data.gyroZ;

            att_update(accel, gyro, dt_s);

            portENTER_CRITICAL(&s_lock);
            s_snapshot.roll = s_att.roll;
            s_snapshot.pitch = s_att.pitch;
            s_snapshot.valid = true;
            s_snapshot.seq++;
            portEXIT_CRITICAL(&s_lock);
            ok_cnt++;
        } else {
            err_cnt++;
        }

        /* 每秒一条：M2 靠它确认"右倾 roll 增大、压平 pitch→90°" */
        if (now_us >= next_log_us) {
            next_log_us = now_us + 1000000;
            ESP_LOGI(TAG, "att pitch=%.1f roll=%.1f (ok=%lu err=%lu)",
                     s_att.pitch, s_att.roll,
                     (unsigned long)ok_cnt, (unsigned long)err_cnt);
        }

        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(PLANE_IMU_PERIOD_MS));
    }
}

/* -------------------------------------------------------------------------- */

esp_err_t plane_imu_start(void)
{
    esp_err_t err = sensor_init();
    if (err != ESP_OK) {
        return err;
    }

    BaseType_t ret = xTaskCreatePinnedToCore(imu_task, "plane_imu",
                                            PLANE_IMU_TASK_STACK, NULL, 5, NULL, 1);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "create imu task failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool plane_imu_read(plane_imu_sample_t *out)
{
    if (out == NULL) {
        return false;
    }
    taskENTER_CRITICAL(&s_lock);
    *out = s_snapshot;
    taskEXIT_CRITICAL(&s_lock);
    return out->valid;
}
