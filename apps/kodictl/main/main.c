/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * kodictl · 局域网 Kodi 遥控器
 *
 * 启动顺序：
 *   1) boot_switch_init：长按 BOOT 3 s 回 selector + 连续失败回退
 *   2) Wi-Fi 后台连接（凭证来自 selector 的设置页）
 *   3) Kodi JSON-RPC 客户端任务
 *   4) 显示 + 界面；从 NVS 恢复上次的 Kodi 地址并连接
 *   5) boot_switch_mark_boot_ok
 */
#include <stdio.h>

#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_settings.h"
#include "boot_switch.h"
#include "kodi_client.h"
#include "screen_dump.h"
#include "ui_kodi.h"
#include "wifi_config.h"

static const char *TAG = "kodictl";

void app_main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);

    ESP_LOGI(TAG, "=== kodictl: LAN Kodi remote ===");

    /* 守护尽早起：UI 初始化失败也还能长按 BOOT 回 selector */
    boot_switch_init(NULL);

    /* Wi-Fi 凭证由 selector 写入同一份 NVS；没配过网就等用户回 selector 配 */
    if (wifi_config_autoconnect() != ESP_OK) {
        ESP_LOGW(TAG, "no Wi-Fi credentials, run selector -> Settings to configure");
    }

    if (kodi_client_init() != ESP_OK) {
        ESP_LOGE(TAG, "kodi_client_init failed, running UI without control");
    }

    if (ui_kodi_start() != ESP_OK) {
        ESP_LOGE(TAG, "UI start failed (hold BOOT to return)");
        return;
    }

    /* 亮度跟随 selector 里存的值 */
    bsp_display_brightness_set(app_settings_get_brightness());

    /* 首帧已出，清零启动失败计数 */
    boot_switch_mark_boot_ok();

    /* 串口敲 's' 回一帧，tools/shot.py 用 */
    screen_dump_start();
    /* 合成触摸 indev 是上面这行才建的，补一次手感参数，注入手势才和真手指一样 */
    ui_kodi_indev_tuning();

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
