/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "game_imu.h"

#include <math.h>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* BSP 只用来拿 I2C 总线句柄（与触摸/PMIC 共用一条总线） */
#include "bsp/esp-bsp.h"

/*
 * qmi8658.h 无条件 #define M_PI，与 IDF v6 (picolibc) 的 math.h 冲突，
 * gmeter 里也是同样处理（官方示例同样绕开）。
 */
#ifdef M_PI
#undef M_PI
#endif
#include "qmi8658.h"

#include "game_config.h"

static const char *TAG = "game.imu";

#define PI_F  3.14159265358979f
#define RAD2DEG_F (180.0f / PI_F)

/* 板载 QMI8658 的 7 位地址：官方示例用 0x6B，部分板卡 SA0 接法不同，两个都探一下 */
static const uint8_t ADDR_CANDIDATES[] = { 0x6B, 0x6A };

static qmi8658_dev_t s_dev;
static bool s_inited = false;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static float s_deg = 0.0f;
static float s_mag = 0.0f;
static bool s_valid = false;

static esp_err_t imu_hw_init(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == NULL) {
        ESP_LOGE(TAG, "I2C bus unavailable");
        return ESP_FAIL;
    }

    esp_err_t err = ESP_FAIL;
    uint8_t addr_used = 0;
    for (size_t i = 0; i < sizeof(ADDR_CANDIDATES); i++) {
        err = qmi8658_init(&s_dev, bus, ADDR_CANDIDATES[i]);
        if (err == ESP_OK) {
            addr_used = ADDR_CANDIDATES[i];
            break;
        }
        ESP_LOGW(TAG, "no response at 0x%02X (%s)", ADDR_CANDIDATES[i], esp_err_to_name(err));
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "QMI8658 not found at 0x6B/0x6A, check I2C (SDA=15 SCL=14)");
        return err;
    }

    /* 只开加速度计：不需要角速度，少一路采样也省点电 */
    ESP_RETURN_ON_ERROR(qmi8658_set_accel_range(&s_dev, QMI8658_ACCEL_RANGE_8G), TAG,
                        "set accel range failed");
    ESP_RETURN_ON_ERROR(qmi8658_set_accel_odr(&s_dev, QMI8658_ACCEL_ODR_500HZ), TAG,
                        "set accel odr failed");
    qmi8658_set_accel_unit_mps2(&s_dev, true);
    ESP_RETURN_ON_ERROR(qmi8658_enable_sensors(&s_dev, QMI8658_ENABLE_ACCEL), TAG,
                        "enable accel failed");

    ESP_LOGI(TAG, "IMU ready @0x%02X: accel 8G/500Hz", addr_used);
    return ESP_OK;
}

/**
 * @brief 500Hz 采样在硬件内部完成，这里按 10ms 取一次就够。
 *
 * 重力方向用"向量低通"而不是"角度低通"：角度在 0°/360° 处会跳变，
 * 直接滤角度会在过零点抽风；对 (x, y) 两个分量分别滤、最后再 atan2 就没有这个问题。
 */
static void imu_task(void *arg)
{
    (void)arg;

    const float dt = (float)GAME_IMU_PERIOD_MS / 1000.0f;
    const float alpha = dt / (GAME_GRAVITY_TAU_S + dt);

    float lx = 0.0f;
    float ly = 0.0f;
    bool seeded = false;

    while (true) {
        qmi8658_data_t data = { 0 };
        if (qmi8658_read_sensor_data(&s_dev, &data) == ESP_OK) {
            /* 加速度计静止时输出的是"比力"，方向与重力相反；符号修正留给配置项 */
            const float gx = GAME_ACCEL_X_SIGN * data.accelX;
            const float gy = GAME_ACCEL_Y_SIGN * data.accelY;

            if (!seeded) {
                lx = gx;
                ly = gy;
                seeded = true;
            }
            lx += alpha * (gx - lx);
            ly += alpha * (gy - ly);

            const float mag = sqrtf(lx * lx + ly * ly);
            float deg = s_deg;
            const bool valid = (mag > GAME_GRAVITY_MIN_MPS2);
            if (valid) {
                /* 重力方向 = 比力取反；屏幕 y 向下，故用 atan2(-x, +y) 得到 0°=12 点、顺时针 */
                deg = atan2f(-lx, ly) * RAD2DEG_F;
                if (deg < 0.0f) {
                    deg += 360.0f;
                }
            }

            taskENTER_CRITICAL(&s_lock);
            s_deg = deg;
            s_mag = mag;
            s_valid = valid;
            taskEXIT_CRITICAL(&s_lock);
        }

        vTaskDelay(pdMS_TO_TICKS(GAME_IMU_PERIOD_MS));
    }
}

esp_err_t game_imu_start(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    const esp_err_t err = imu_hw_init();
    if (err != ESP_OK) {
        return err;
    }

    if (xTaskCreate(imu_task, "game.imu", 3072, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to create IMU task");
        return ESP_ERR_NO_MEM;
    }

    s_inited = true;
    return ESP_OK;
}

bool game_imu_get(float *deg_out, float *mag_out)
{
    taskENTER_CRITICAL(&s_lock);
    const float deg = s_deg;
    const float mag = s_mag;
    const bool valid = s_valid;
    taskEXIT_CRITICAL(&s_lock);

    if (deg_out != NULL) {
        *deg_out = deg;
    }
    if (mag_out != NULL) {
        *mag_out = mag;
    }
    return valid;
}
