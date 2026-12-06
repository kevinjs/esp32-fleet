/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * game · 音乐 + 律动弹球（合并 app）
 *
 * 原来 music / game 是两个独立镜像：来回切必须经 selector 写 ota 槽 + 重启，
 * 音乐必然中断（解码器、DLNA 连接、封面全重建），固件里还各带一套 LVGL /
 * lwIP / TLS / 解码器（实测重复机器码 1.5 MB）。
 *
 * 合并后是**一个进程、两页**：
 *   第 0 页  音乐播放器（等待投屏 / 播放中 / 封面 / 圆周律动）
 *   第 1 页  律动弹球（弧面跟着同一路音频的频谱跳）
 * 左右滑动切页，音频会话只有一个，切页不断音、也不掉投屏。
 *
 * 启动顺序（每一步都不阻塞后面的逻辑）：
 *   1) NVS + boot_switch：长按 BOOT 3 秒回 selector、连续启动失败兜底
 *   2) game_imu_start：QMI8658 采样任务（只有弹球页用，但先起着不阻塞）
 *   3) 显示 + 字库 + 两页界面（首帧出来即算启动成功）
 *   4) 播放器 + DLNA 投屏（合并后只有这一套，原来是两套各起一遍）
 *
 * 注意：不要用 `idf.py flash`，那会写 0x20000 把 selector 覆盖掉。
 */
#include <stdio.h>

#include "esp_app_desc.h"
#include "esp_err.h"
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
#include "volume_overlay.h"

#include "boot_switch.h"
#include "game_config.h"
#include "game_imu.h"
#include "game_ui.h"
#include "music_dlna.h"
#include "music_player.h"
#include "music_ui.h"
#include "screen_dump.h"

static const char *TAG = "game";

#define UI_SIZE      GAME_SCREEN_SIZE
#define PAGE_COUNT   2
#define PAGE_MUSIC   0
#define PAGE_BALL    1

/* 吸附过渡时长（ms）与滑动手感，取值与 watch 一致 */
#define PAGE_SNAP_MS          140
#define PAGE_SCROLL_LIMIT_PX  4     /* 手指挪几 px 就开始滚（默认 10 太钝） */
#define PAGE_SCROLL_THROW      9    /* 惯性强度（14 会一甩冲过两页） */

/*
 * 松手后挪过这个距离就翻页。
 * 以前按"过半个屏（233 px）"算，手指几乎要滑到屏幕边缘才切，松手就回弹，
 * 手感很钝；这里改成 90 px（约 1/5 屏），并配合下面的 throw/limit。
 */
#define PAGE_SNAP_THRESHOLD_PX 90

static lv_obj_t *s_pager;
static int s_page = -1;      /* -1 = 还没激活过任何页（首次必然走一遍启停） */
static bool s_paging = false;   /* 正在滑动：两页定时器都停着 */

/**
 * @brief 与视口等大的透明页；自身不滚动，水平手势交给 pager。
 *
 * 壁纸由屏幕统一铺一次（app_main 里 ui_bg_apply），页面保持全透明。
 * 屏幕不参与 pager 的滚动，所以背景天然"钉在原地、只有元素在动"；
 * 滑屏时每帧只需要 blit 一张 466x466 的图，而不是两页各来一遍。
 */
static lv_obj_t *page_create(lv_obj_t *parent)
{
    lv_obj_t *page = lv_obj_create(parent);
    lv_obj_set_size(page, UI_SIZE, UI_SIZE);
    lv_obj_set_style_bg_opa(page, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(page, 0, 0);
    lv_obj_set_style_radius(page, 0, 0);
    lv_obj_set_style_pad_all(page, 0, 0);
    /* flex 的项间距不清零，第 N 页会累积 N×间距 的位移 */
    lv_obj_set_style_pad_row(page, 0, 0);
    lv_obj_set_style_pad_column(page, 0, 0);
    lv_obj_set_scrollable(page, false);
    /* 透明页不抢触摸：否则下拉手势被它吃掉，音量卡片就出不来 */
    lv_obj_set_clickable(page, false);
    return page;
}

/**
 * @brief 切页后启停两页各自的定时器。
 *
 * 音乐页的两个 timer 只刷新文字/针长，弹球页的 timer 推进物理 —— 谁不可见就
 * 停谁。音频不受影响：`music_player` 是独立任务，切页只是不画了。
 */
static void pages_activate(int page, bool force)
{
    if (page == s_page && !force) {
        return;         /* 同页的重复事件（吸附回弹也会发 SCROLL_END），不用重复启停 */
    }
    s_page = page;
    music_ui_set_active(page == PAGE_MUSIC);
    game_ui_set_active(page == PAGE_BALL);
    ESP_LOGI(TAG, "page %d (%s)", page, page == PAGE_MUSIC ? "music" : "rhythm ball");
}

/**
 * @brief 手指一动就停掉两页的刷新定时器。
 *
 * 滑屏一帧本来就要重画整屏（466x466，SPI 分批写入已经是瓶颈），如果这时候
 * 音乐页的律动定时器（45 ms）和弹球页的物理定时器（20 ms）还在往里塞脏区，
 * 每帧就会被切得更碎、flush 次数更多，滑动明显发粘。滚完再按停在哪一页恢复。
 */
static void on_pager_scroll_begin(lv_event_t *event)
{
    (void)event;
    if (s_paging) {
        return;
    }
    s_paging = true;
    music_ui_set_active(false);
    game_ui_set_active(false);
}

static void on_pager_scroll_end(lv_event_t *event)
{
    (void)event;
    const int32_t x = lv_obj_get_scroll_x(s_pager);
    /* 挪过 PAGE_SNAP_THRESHOLD_PX 就翻到下一页，否则退回原页 */
    int page = (x + (UI_SIZE - PAGE_SNAP_THRESHOLD_PX)) / UI_SIZE;
    if (page < 0) {
        page = 0;
    } else if (page >= PAGE_COUNT) {
        page = PAGE_COUNT - 1;
    }
    const int32_t target = page * UI_SIZE;
    if (x != target) {
        lv_obj_scroll_to_x(s_pager, target, LV_ANIM_ON);
    }
    /* 滑动期间定时器是停的，即使停在原来那一页也必须强制恢复 */
    pages_activate(page, s_paging);
    s_paging = false;
}

/*
 * 刷屏缓冲：draw buffer 直接放内部 RAM，交给 SPI 直接 DMA。
 *
 * BSP 的做法是 draw buffer 放 PSRAM（466x50x2 ≈ 46.6 KB/片），每次 flush 都要
 * 临时申请一块同样大小的连续内部内存做中转。投屏播放时（WiFi + 解码 + 封面
 * HTTPS/JPEG）内部 RAM 的最大连续块会掉到 18~45 KB，于是这一片要么发不出去
 * （"Failed to allocate priv TX buffer" → 行块交叉/残留），要么反复重试
 * （整个界面变慢）。
 *
 * 这里把 draw buffer 直接放内部 RAM：16 行 x 466 x 2 ≈ 14.9 KB，双缓冲 30 KB，
 * 开机时一次分配好，之后每次 flush 都是直接从内部内存 DMA，不再临时申请，
 * 也就没有"能不能分到连续块"这回事了。
 *
 * 注意：别再往大调。32 行（双缓冲 60 KB）理论上批次减半、滑动更快，但投屏时
 * 内部 RAM 只剩 ~58 KB，实测播放会变卡、还出现成片的刷新残影 —— 分块大意味着
 * 单次窗口写入覆盖的行多，中间态一次暴露的面积也大，得不偿失。16 行是实测能
 * 稳定播放的配置。
 */
#define UI_FLUSH_LINES   16

/*
 * 自建显示初始化：与 BSP 的 bsp_display_start_with_config() 等价（适配器 init →
 * panel → 注册显示 → 触摸 → 亮度 → 启动），只是刷屏分块改用 UI_FLUSH_LINES。
 * 另外两点沿用合并版的要求：
 *   stack_in_psram：LVGL 任务栈 8 KB 挪到 PSRAM，把内部 RAM 留给刷屏的 DMA 块；
 *   task_core_id = 1：核 0 留给解码 / 拉流 / 喂 I2S（audio_player 固定绑核 0），
 *     LVGL 优先级 6 高于解码，同核会每帧把解码打断（听感是"咔"）。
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
            .use_psram = false,           /* draw buffer 放内部 RAM：SPI 直接 DMA，不用中转块 */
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

    /* 启动就打版本和频带数：现场排查"到底跑的哪一版"最省事 */
    ESP_LOGI(TAG, "=== game %s: music player + rhythm ball (merged app), spec bands=%d ===",
             esp_app_get_description()->version, MUSIC_SPEC_BANDS);

    /* Wi-Fi 凭证与音量都存在 NVS（app_settings / wifi_config 都依赖它） */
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
    boot_cfg.boot_key_hold_ms = GAME_BOOT_SELECTOR_MS;
    boot_switch_init(&boot_cfg);

    const esp_err_t imu_err = game_imu_start();
    if (imu_err != ESP_OK) {
        ESP_LOGE(TAG, "IMU unavailable (%s): arc stays at 12 o'clock", esp_err_to_name(imu_err));
    }

    if (display_start() == NULL) {
        ESP_LOGE(TAG, "display start failed");
        return;
    }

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

    /*
     * 整屏渐变壁纸只铺这一次，两页都保持透明。
     *
     * 屏幕不参与 pager 的滚动，所以背景天然"钉在原地、只有元素在动"；
     * 滑屏时每帧只需要 blit 这一张 466x466 的图，而不是原来两页各来一遍
     * （PSRAM 里同样 434 KB 的搬运做两次）。
     */
    ui_bg_apply(scr);

    /*
     * 触摸手感（与 watch 同一套参数）：默认 scroll_limit=10 太钝，
     * 手指挪 10 px 才开始滚，滑不到一半就被弹回；throw 放小一点，
     * 免得一甩就冲过两页。
     */
    for (lv_indev_t *indev = lv_indev_get_next(NULL); indev != NULL;
            indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            lv_indev_set_scroll_limit(indev, PAGE_SCROLL_LIMIT_PX);
            lv_indev_set_scroll_throw(indev, PAGE_SCROLL_THROW);
        }
    }

    /* ---- 分页容器：横向 flex，一页一屏，松手吸附 ---- */
    s_pager = lv_obj_create(scr);
    lv_obj_set_size(s_pager, UI_SIZE, UI_SIZE);
    lv_obj_center(s_pager);
    lv_obj_set_style_bg_opa(s_pager, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_pager, 0, 0);
    lv_obj_set_style_radius(s_pager, 0, 0);
    lv_obj_set_style_pad_all(s_pager, 0, 0);
    lv_obj_set_style_pad_row(s_pager, 0, 0);
    lv_obj_set_style_pad_column(s_pager, 0, 0);
    lv_obj_set_flex_flow(s_pager, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_pager, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(s_pager, LV_DIR_HOR);
    lv_obj_set_scrollbar_mode(s_pager, LV_SCROLLBAR_MODE_OFF);
    /*
     * 关掉 LVGL 内置吸附，松手后由 on_pager_scroll_end 自己收到整页：
     * 内置 SNAP 在松手瞬间就和惯性抢方向，页面经常停在两页中间
     * （屏幕上同时看到播放器和弹球页，就是那时候的样子）。
     */
    lv_obj_set_scroll_snap_x(s_pager, LV_SCROLL_SNAP_NONE);
    lv_obj_set_style_anim_duration(s_pager, PAGE_SNAP_MS, 0);
    lv_obj_add_event_cb(s_pager, on_pager_scroll_begin, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(s_pager, on_pager_scroll_end, LV_EVENT_SCROLL_END, NULL);
    /*
     * 触摸几乎总是落在 pager 上（它铺满整屏、还要负责滚动），而 LVGL 的事件
     * 默认不往父对象传。音量卡片的手势挂在 screen 上，不冒泡就永远收不到 ——
     * 表现就是"下拉音量卡片没了"。开 EVENT_BUBBLE 让它往上走一层到 screen。
     */
    lv_obj_add_flag(s_pager, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t *page_music = page_create(s_pager);
    lv_obj_t *page_ball = page_create(s_pager);

    const esp_err_t music_err = music_ui_create(page_music);
    const esp_err_t game_err = game_ui_create(page_ball);
    if (music_err != ESP_OK || game_err != ESP_OK) {
        ESP_LOGE(TAG, "page build failed (music %s, ball %s)",
                 esp_err_to_name(music_err), esp_err_to_name(game_err));
    }

    /* 起手固定在第 0 页：触摸控制器上电会甩一次假触摸，别让它把页面拖偏 */
    lv_obj_scroll_to_x(s_pager, 0, LV_ANIM_OFF);
    lv_obj_update_layout(s_pager);

    /* 默认停在音乐页（等待投屏）；弹球页的 timer 先停着 */
    pages_activate(PAGE_MUSIC, false);

    /* 顶部下拉出音量卡片：两页共用同一套，最后建保证在最上层 */
    volume_overlay_init(scr);

    bsp_display_unlock();

    /* 界面已经出来，本次启动算成功，清零失败计数 */
    boot_switch_mark_boot_ok();

    /* 截图服务：串口敲 's' 回一帧（tools/shot.py 用） */
    screen_dump_start();

    /*
     * 亮度跟随 selector 设置页（和原来两个 app 一致）。
     * 不设的话面板停在 BSP 默认的最高亮度，AMOLED 满亮电流大得多，
     * 功放上电那一下的电源跌落会被放大，听感上就是进 app 的一声爆音。
     */
    bsp_display_brightness_set(app_settings_get_brightness());

    /*
     * 音频：合并后只有这一套。
     * music_player 负责解码/I2S/频谱，music_dlna 负责 Wi-Fi + 投屏 + 封面，
     * 两页共享同一份状态 —— 切页时音乐照常往下走。
     */
    err = music_player_init();
    if (err == ESP_ERR_NOT_FOUND) {
        ESP_LOGI(TAG, "no local track, waiting for DLNA cast");
    } else if (err != ESP_OK) {
        ESP_LOGE(TAG, "player init failed: %s", esp_err_to_name(err));
    }
    music_dlna_start();

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
