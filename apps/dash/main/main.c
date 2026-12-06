/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * dash（车载 IMU 动态感知仪表）
 *
 * 0.1.8 起这台仪表不再"自己动"：动效由 dash_imu.c 的感知层驱动（真实六轴、
 * 重力补偿、安装标定）。IMU 起不来时退回内部合成信号，界面仍然可看
 * （台面演示 / 排查显示问题时不会因为一个传感器把整个画面拖死）。
 *
 * 早前几轮把几个未知量钉死了，改动时别踩回去：
 *   1) 这块屏（CO5300 + QSPI，无 TE）上，**定宽窗口**（300px 宽）写入会留
 *      残影/错位 —— 结论（0.1.5）：会。脏区一律整页宽 × 纵向窄带，
 *      与 plane 的结论一致（docs/zh/plane-game-design.md 6.2），B 模式已删除。
 *   2) 脏区的 y 端点必须落在 UI_FLUSH_LINES(48) 的网格上，否则 LVGL 切窗口的
 *      边界会随脏区 y1 平移 2 px（详见 dash_scene.c 的 BAND_Y_GRID）。
 *      **改 UI_FLUSH_LINES 必须同步改 BAND_Y_GRID。**
 *
 * 按键（GPIO0，由 boot_switch 配好上拉、不开中断，这里只读电平）：
 *   短按 60ms..1.5s = 重做安装标定；长按 3s 仍由 boot_switch 回 selector。
 *
 * 注意：不要用 `idf.py flash`，那会写 0x20000 把 selector 覆盖掉。
 */
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "esp_lv_adapter.h"
#include "esp_lv_adapter_display.h"
#include "lvgl.h"

#include "boot_switch.h"
#include "dash_imu.h"
#include "dash_scene.h"
#include "screen_dump.h"

static const char *TAG = "dash";

#define UI_SIZE        466
#define UI_FLUSH_LINES 48

/* 与 boot_switch 共用 BOOT 键：去抖下限 + 短按上限（超过就交给长按逻辑） */
#define BOOT_KEY_GPIO    0
#define KEY_DEBOUNCE_MS  60
#define KEY_RECAL_MAX_MS 1500

static int64_t s_last_us = 0;
static uint32_t s_frames = 0;
static uint32_t s_dt_max_us = 0;
static uint32_t s_next_ms = 0;
static bool s_imu_ok = false;
static bool s_recal_req = false;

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

    /*
     * draw buffer 高度 48：LVGL 按这个高度把一个脏区切成多次 flush，
     * 每次是一次独立窗口写入。48 行 ≈ 44.8 KB（内部 RAM，双缓冲约 90 KB），
     * 保证单个元素（≤45 行）的脏区一次写完。
     */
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

    bsp_display_brightness_init();
    ESP_ERROR_CHECK(esp_lv_adapter_start());
    return disp;
}

/**
 * @brief 轮询 BOOT 键，只在"松开"时判断按压时长。
 *
 * 长按 3 s 回 selector 由 boot_switch 组件自己在达到阈值时重启，走不到这里；
 * 这里只认 60ms..1.5s 的短按 = 请求一次安装标定。不用 GPIO 中断：BSP 的触摸
 * 已经占用了 ISR 服务，60 Hz 的 tick 轮询足够（与 gmeter 同样的做法）。
 */
static void button_poll(int64_t now_us)
{
    static int last_level = 1;
    static int64_t press_start_us = 0;

    const int level = gpio_get_level(BOOT_KEY_GPIO);
    if (level == 0 && last_level == 1) {
        press_start_us = now_us;
    } else if (level == 1 && last_level == 0) {
        const int64_t held_ms = (now_us - press_start_us) / 1000;
        if (held_ms >= KEY_DEBOUNCE_MS && held_ms <= KEY_RECAL_MAX_MS) {
            s_recal_req = true;
        }
    }
    last_level = level;
}

/** @brief 顶栏状态字：标定优先级最高，其次传感器质量 */
static void tag_update(dash_imu_quality_t q)
{
    const dash_imu_calib_t cs = dash_imu_calib_state();
    const char *tag;

    if (cs == DASH_IMU_CALIB_RUNNING) {
        tag = "CALIBRATING";
    } else if (cs == DASH_IMU_CALIB_FAILED) {
        /* 屏幕上看得到原因，车里重标定不用接串口 */
        switch (dash_imu_calib_fail()) {
        case DASH_IMU_FAIL_FLAT:
            tag = "CAL FAIL: FLAT";
            break;
        case DASH_IMU_FAIL_MOVING:
            tag = "CAL FAIL: MOVING";
            break;
        case DASH_IMU_FAIL_SENSOR:
            tag = "CAL FAIL: SENSOR";
            break;
        default:
            tag = "CAL FAILED";
            break;
        }
    } else if (!s_imu_ok) {
        tag = "IMU SIM";
    } else if (!dash_imu_mount_ready()) {
        tag = "IMU NO CAL";
    } else if (q == DASH_IMU_QUALITY_VALID) {
        tag = "IMU OK";
    } else {
        tag = "IMU DEGRADED";
    }
    dash_scene_set_tag(tag);
}

static void tick_cb(lv_timer_t *timer)
{
    (void)timer;

    const int64_t now = esp_timer_get_time();
    float dt = (float)((now - s_last_us) * 1e-6);
    s_last_us = now;

    const uint32_t dt_us = (uint32_t)(dt * 1e6f);
    if (dt_us > s_dt_max_us) {
        s_dt_max_us = dt_us;
    }

    button_poll(now);
    if (s_recal_req) {
        s_recal_req = false;
        dash_imu_request_calib();
    }

    /* 感知层快照：拿不到（IMU 起不来）就传 NULL，让场景退回合成信号 */
    dash_imu_frame_t imu;
    const dash_imu_frame_t *in = dash_imu_read(&imu) ? &imu : NULL;
    dash_scene_tick(dt, in);
    tag_update(in != NULL ? imu.quality : DASH_IMU_QUALITY_INVALID);
    s_frames++;

    const uint32_t now_ms = (uint32_t)(now / 1000);

    if (s_next_ms == 0) {
        s_next_ms = now_ms + 1000;
    } else if (now_ms >= s_next_ms) {
        uint32_t bytes = 0;
        uint32_t draw_us = 0;
        uint32_t rects = 0;
        uint32_t el[4] = { 0 };
        dash_scene_take_stats(&bytes, &draw_us, &rects, el);

        const uint32_t f = s_frames ? s_frames : 1;
        ESP_LOGI(TAG, "fps=%lu dt_max=%.1fms draw=%.1fms/frame %luKB/frame win=%.1f"
                 " | horizon=%.1f road=%.1f ring=%.1f gauge=%.1f ms | %s",
                 (unsigned long)s_frames,
                 s_dt_max_us / 1000.0f,
                 draw_us / 1000.0f / (float)f,
                 (unsigned long)(bytes / 1024u / f),
                 (float)rects / (float)f,
                 el[0] / 1000.0f / (float)f,
                 el[1] / 1000.0f / (float)f,
                 el[2] / 1000.0f / (float)f,
                 el[3] / 1000.0f / (float)f,
                 dash_scene_geom_str());

        s_frames = 0;
        s_dt_max_us = 0;
        s_next_ms = now_ms + 1000;
    }
}

void app_main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);

    ESP_LOGI(TAG, "=== dash %s: imu-driven dash ===", esp_app_get_description()->version);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs init failed: %s", esp_err_to_name(err));
    }

    /* 长按 BOOT 3 s 回 selector，界面出错也能退出 */
    boot_switch_config_t boot_cfg = BOOT_SWITCH_CONFIG_DEFAULT();
    boot_cfg.boot_key_hold_ms = 3000;
    boot_switch_init(&boot_cfg);

    /*
     * 感知层：200 Hz 采样任务 pin 在 core 0（LVGL 在 core 1）。
     * 起不来就退回合成信号 —— 一个传感器不该把整台仪表拖死。
     */
    err = dash_imu_start();
    s_imu_ok = (err == ESP_OK);
    if (!s_imu_ok) {
        ESP_LOGE(TAG, "sense layer failed (%s), running on synthetic signal", esp_err_to_name(err));
    }

    lv_display_t *disp = display_start();
    if (disp == NULL) {
        ESP_LOGE(TAG, "display start failed");
        return;
    }

    const lv_draw_buf_t *db = lv_display_get_buf_active(disp);
    ESP_LOGI(TAG, "internal free: %u B, psram free: %u B, draw buf %ux%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             db ? (unsigned)db->header.w : 0u, db ? (unsigned)db->header.h : 0u);

    if (bsp_display_lock(1000) != ESP_OK) {
        ESP_LOGE(TAG, "timeout taking LVGL lock");
        return;
    }

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_scroll_dir(scr, LV_DIR_NONE);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x030305), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    dash_scene_init(scr);
    dash_scene_set_tag(s_imu_ok ? "IMU INIT" : "IMU SIM");
    bsp_display_unlock();

    boot_switch_mark_boot_ok();

    /* 截图服务：串口敲 's' 回一帧（tools/shot.py 用） */
    screen_dump_start();

    s_last_us = esp_timer_get_time();
    if (lv_timer_create(tick_cb, 16, NULL) == NULL) {
        ESP_LOGE(TAG, "create tick timer failed");
    }
}
