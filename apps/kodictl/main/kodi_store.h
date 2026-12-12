/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/* Kodi 连接参数的 NVS 存储（namespace "kodi_cfg"） */
#pragma once

#include "esp_err.h"
#include "kodi_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 读取上次保存的目标；没保存过返回 ESP_ERR_NOT_FOUND */
esp_err_t kodi_store_load(kodi_target_t *out);

/** @brief 保存目标（覆盖同名字段并 commit） */
esp_err_t kodi_store_save(const kodi_target_t *target);

/** @brief 清除保存的目标 */
esp_err_t kodi_store_clear(void);

#ifdef __cplusplus
}
#endif
