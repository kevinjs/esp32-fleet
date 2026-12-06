/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * plane_ui：建界面、起 50 Hz 逻辑定时器
 *
 * 必须在 LVGL 锁内、ui_bg_apply() 之后调用；调用方负责 lock/unlock。
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 创建界面并启动主循环。
 *
 * @param imu_present IMU 是否可用；false 时跳过校准、降级为触摸拖动
 */
esp_err_t plane_ui_start(bool imu_present);

#ifdef __cplusplus
}
#endif
