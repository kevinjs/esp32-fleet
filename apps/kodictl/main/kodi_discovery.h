/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * Kodi 的 mDNS 发现
 *
 * 只查 HTTP JSON-RPC 服务（_xbmc-jsonrpc-h._tcp），因为控制走 HTTP，
 * 需要 Basic Auth；TCP 服务（_xbmc-jsonrpc._tcp）没有认证，不作为默认通道。
 */
#pragma once

#include "esp_err.h"
#include "kodi_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 同步扫描局域网里的 Kodi（约 2~3 秒，调用方放在独立任务里）。
 *
 * @param out       结果数组，按 uuid（或 IP:端口）去重
 * @param max       最多写多少条
 * @param count     实际条数
 * @return ESP_OK；ESP_ERR_INVALID_STATE 表示 Wi-Fi 未连接或 mDNS 未启动
 */
esp_err_t kodi_discovery_scan(kodi_target_t *out, int max, int *count);

#ifdef __cplusplus
}
#endif
