/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 长空（plane）· 体感避障飞机
 *
 * 圆屏内的 2D 躲避游戏：倾斜屏幕控制飞机，障碍只从机头方向的半圆落下、
 * 从机尾方向的半圆离开；躲过的障碍计分，撞上即结束。
 *
 * 启动顺序：
 *   1) NVS + boot_switch（长按 BOOT 3 s 回 selector、连续启动失败回退）
 *   2) IMU：拿到结果再建界面，界面才知道要不要走"校准"分支
 *   3) 显示（16 行双缓冲，内部 RAM）+ 字库 + 界面
 *   4) 首帧出来后才算启动成功；亮度跟随 selector 设置
 *
 * 注意：不要用 `idf.py flash`，那会写 0x20000 把 selector 覆盖掉。
 */
#include <stdio.h>

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "app_settings.h"
#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "esp_lv_adapter.h"
#include "esp_lv_adapter_display.h"
#include "esp_lv_adapter_input.h"
#include "cjk_font.h"
#include "lvgl.h"
#include "ui_bg.h"

#include "boot_switch.h"
#include "plane_config.h"
#include "plane_imu.h"
#include "plane_ui.h"
#include "screen_dump.h"

static const char *TAG = "plane";

#define UI_SIZE         PLANE_SCREEN_SIZE
#define UI_FLUSH_LINES  48

/*
 * 刷屏缓冲：draw buffer 直接放内部 RAM，交给 SPI 直接 DMA。
 *
 * BSP 默认把 draw buffer 放 PSRAM（466x50x2 ≈ 46 KB/片），每次 flush 都要临时
 * 申请一块同样大小的连续内部内存做中转；内部 RAM 一紧张就报
 * "Failed to allocate priv TX buffer"，画面出现行块交叉/残留。
 * 48 行 x 466 x 2 ≈ 44.8 KB，双缓冲 90 KB，开机一次分配好。
 *
 * 为什么是 48 而不是 16：LVGL 按 draw buffer 高度把一个脏区切成多次 flush，
 * 每次 flush 是一次独立的窗口写入，彼此相差几毫秒。16 行时飞机脏区（41 px
 * 高）被切成 3 次、石块（37 px）也被切成 3 次，于是面板上同时存在"旧位置"
 * 的下半截和"新位置"的上半截 —— 障碍看着是拖影，飞机看着是抽搐。
 * 48 行保证单个实体的脏区一次写完（对面板是一次原子窗口写入），
 * 代价只是缓冲变大。
 *
 * 不要再往上调：单个实体的脏区高度封顶在 45 px（飞机 r=22），
 * 再大只是白占内部 RAM，不会少一次写入。
 */
static lv_display_t *display_start(void)
{
    esp_lv_adapter_config_t acfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    acfg.stack_in_psram = true;
    acfg.task_core_id = 1;
    ESP_ERROR_CHECK(esp_lv_adapter_init(&acfg));

    const bsp_display_config_t dcfg = {
        .max_transfer_sz = BSP_LCD_H_RES * BSP_LCD_V_RES * BSP_LCD_BITS_PER_PIXEL / 8,
    };
    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_panel_io_handle_t io = NULL;
    if (bsp_display_new(&dcfg, &panel, &io) != ESP_OK) {
        ESP_LOGE(TAG, "panel init failed");
        return NULL;
    }

    const esp_lv_adapter_display_config_t dscfg = {
        .panel = panel,
        .panel_io = io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = BSP_LCD_H_RES,
            .ver_res = BSP_LCD_V_RES,
            .buffer_height = UI_FLUSH_LINES,
            .use_psram = false,
            .enable_ppa_accel = false,
            .require_double_buffer = true,
            .mono_layout = ESP_LV_ADAPTER_MONO_LAYOUT_NONE,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = esp_lv_adapter_register_display(&dscfg);
    if (disp == NULL) {
        ESP_LOGE(TAG, "display register failed");
        return NULL;
    }

    const bsp_display_cfg_t tcfg = {
        .touch_flags = {
            .swap_xy = 0,
            .mirror_x = 1,
            .mirror_y = 1,
        },
    };
    esp_lcd_touch_handle_t tp = NULL;
    if (bsp_touch_new(&tcfg, &tp) == ESP_OK && tp != NULL) {
        const esp_lv_adapter_touch_config_t touch_cfg =
            ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, tp);
        esp_lv_adapter_register_touch(&touch_cfg);
    } else {
        ESP_LOGE(TAG, "touch init failed");
    }

    bsp_display_brightness_init();
    ESP_ERROR_CHECK(esp_lv_adapter_start());
    return disp;
}

void app_main(void)
{
    /* stdout 在 USB-Serial-JTAG 控制台上可能是全缓冲，显式改行缓冲 */
    setvbuf(stdout, NULL, _IOLBF, 0);

    /* 日志里不放中文：USB-Serial-JTAG 控制台按当前代码页解码，UTF-8 汉字会变成 ?????? */
    ESP_LOGI(TAG, "=== plane %s: changkong / tilt dodger ===",
             esp_app_get_description()->version);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs init failed: %s", esp_err_to_name(err));
    }

    /* 启动守护尽早起：界面出错时也能长按 BOOT 回到 selector */
    boot_switch_config_t boot_cfg = BOOT_SWITCH_CONFIG_DEFAULT();
    boot_cfg.boot_key_hold_ms = 3000;
    boot_switch_init(&boot_cfg);

    app_settings_init();

    /* IMU 先起：界面要知道是"校准开局"还是"触摸兜底" */
    const esp_err_t imu_err = plane_imu_start();
    if (imu_err != ESP_OK) {
        ESP_LOGE(TAG, "IMU unavailable (%s): falling back to touch drag",
                 esp_err_to_name(imu_err));
    }

    lv_display_t *disp = display_start();
    if (disp == NULL) {
        ESP_LOGE(TAG, "display start failed");
        return;
    }

    /*
     * 48 行双缓冲要吃掉约 90 KB 内部 RAM，这里留个数字方便排查分配失败；
     * draw buf 的实际高度同时打出来——它是一个脏区能一次写完的最大行数
     * （见 main.c 顶部 UI_FLUSH_LINES 的说明），被夹小就等于拖影又回来了。
     */
    const lv_draw_buf_t *db = lv_display_get_buf_active(disp);
    ESP_LOGI(TAG, "internal heap free: %u B, draw buf %ux%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             db ? (unsigned)db->header.w : 0u, db ? (unsigned)db->header.h : 0u);

    if (bsp_display_lock(1000) != ESP_OK) {
        ESP_LOGE(TAG, "timeout taking LVGL lock");
        return;
    }

    /* 字库在 storage 分区，必须在 lv_init() 之后、创建 label 之前加载 */
    if (cjk_font_init() != ESP_OK) {
        ESP_LOGW(TAG, "CJK font unavailable, UI falls back to Montserrat");
    }

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_scroll_dir(scr, LV_DIR_NONE);
    ui_bg_apply(scr);

    if (plane_ui_start(imu_err == ESP_OK) != ESP_OK) {
        ESP_LOGE(TAG, "UI start failed");
    }

    bsp_display_unlock();

    /* 界面已经出来，本次启动算成功，清零失败计数 */
    boot_switch_mark_boot_ok();

    /* 截图服务：串口敲 's' 回一帧（tools/shot.py 用） */
    screen_dump_start();

    /* 亮度跟随 selector 设置页 */
    bsp_display_brightness_set(app_settings_get_brightness());

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
