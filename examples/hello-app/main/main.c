/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * hello-app · 最小可安装 app
 *
 * 启动顺序（照抄这个顺序，别调）：
 *   1) boot_switch_init：长按 BOOT 3 s 回 selector + 连续启动失败自动回退
 *   2) bsp_display_start：显示 + 触摸（内部起 LVGL 任务）
 *   3) 建界面
 *   4) boot_switch_mark_boot_ok：告诉守护"这次启动是好的"
 *
 * 少了第 1 步，进了 app 就回不到 selector；
 * 少了第 4 步，连续 3 次冷启动后会被自动踢回 selector。
 */
#include "bsp/esp-bsp.h"
#include "boot_switch.h"
#include "esp_log.h"
#include "lvgl.h"
#include "ui_bg.h"

static const char *TAG = "hello";

void app_main(void)
{
    /* 守护尽早起：放在显示之前，UI 初始化失败也还能长按回 selector */
    boot_switch_init(NULL);

    if (bsp_display_start() == NULL) {
        ESP_LOGE(TAG, "bsp_display_start failed, running headless");
        return;
    }

    if (bsp_display_lock(1000) != ESP_OK) {
        ESP_LOGE(TAG, "timeout taking LVGL lock");
        return;
    }

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_scrollable(scr, false);

    /* 背景与 selector 一致：30° 斜向渐变（components/ui_bg 生成一次复用） */
    ui_bg_apply(scr);

    lv_obj_t *label = lv_label_create(scr);
    lv_label_set_text(label, "Hello, fleet");
    lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(label);

    bsp_display_unlock();

    /* 首帧已出，清零失败计数 */
    boot_switch_mark_boot_ok();
    ESP_LOGI(TAG, "hello-app up");
}
