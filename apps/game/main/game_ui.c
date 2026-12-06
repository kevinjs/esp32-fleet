/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "game_ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "bsp/esp-bsp.h"
#include "lvgl.h"

#include "cjk_font.h"
#include "ui_bg.h"
#include "ui_trace.h"
#include "volume_overlay.h"

#include "music_dlna.h"
#include "music_player.h"
#include "wifi_config.h"

#include "game_config.h"
#include "game_imu.h"
#include "game_logic.h"

static const char *TAG = "game.ui";

#define PI_F        3.14159265358979f
#define DEG2RAD_F   (PI_F / 180.0f)

#define COL_TEXT    0xF2F2F2
#define COL_DIM     0x8A8A99
#define COL_ACCENT  0x35D0FF
#define COL_BALL    0xFFFFFF

/** 弧上 25 个采样点的角间距（与 game_logic 的 SEG_DEG 一致） */
#define SEG_DEG     ((GAME_ARC_HALF_DEG * 2.0f) / (float)(GAME_ARC_POINTS - 1))

/** 针宽（px）。41 根针的间距约 6.8 px，宽 3 才留得住缝隙、看得出是一根根针 */
#define NEEDLE_W    3

/**
 * 针长变化不足 2 px 就懒得标脏。
 * 41 根针 × 50 Hz = 2050 次/秒失效调用，LVGL 合并脏区的开销会顶上来；
 * 1 px 的变化在屏幕上根本看不出来。
 */
#define NEEDLE_DIRTY_PX 2

/** 弧的角度变化超过这个值才重画（0.05° 在 220 px 半径上约 0.2 px，看不出来） */
#define ARC_EPS_DEG 1.0f

/* 界面元素 */
static lv_obj_t *s_wave;        /* 自绘层：底座弧 + 25 根针（同一屏坐标） */
static lv_obj_t *s_ball;
static lv_obj_t *s_score;
static lv_obj_t *s_debug;
static lv_obj_t *s_over_panel;
static lv_obj_t *s_over_score;

/* 绘制状态（只在 LVGL 任务里读写） */
static lv_timer_t *s_tick_timer = NULL;                 /* 20ms 物理/刷新（页面不可见时暂停） */
static int64_t s_last_us = 0;                           /* 上一帧时间戳，用于真实 dt */
static float s_arc_deg = 0.0f;                          /* 当前画的弧中心角 */
static uint32_t s_debug_tick = 0;                       /* 调试行上次刷新的 tick（限速用） */
static int32_t s_ball_x = 0;                            /* 小球上一帧的 X 偏移（相对页中心） */
static int32_t s_ball_y = 0;                            /* 小球上一帧的 Y 偏移 */
static bool s_ball_moved = false;                       /* 是否已经摆过位置（首帧不标旧位置） */
static int   s_needle_len[GAME_ARC_POINTS];             /* 当前针长（px），用于差量失效 */
static lv_color_t s_needle_col[GAME_ARC_POINTS];        /* 当前针色 */
static lv_color_t s_needle_base_col[GAME_ARC_POINTS];   /* 位置色（红→蓝），只算一次 */
static float s_surf[GAME_ARC_POINTS];                   /* 逻辑层给的针尖半径 */

/* -------------------------------------------------------------------------- */

/** @brief 文本没变就不碰 label，避免每帧触发重绘 */
static void label_set(lv_obj_t *label, const char *text)
{
    if (label == NULL || text == NULL) {
        return;
    }
    const char *cur = lv_label_get_text(label);
    if (cur != NULL && strcmp(cur, text) == 0) {
        return;
    }
    lv_label_set_text(label, text);
}

static lv_obj_t *label_create(lv_obj_t *parent, const char *text,
                              const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_label_set_text(label, text);
    return label;
}

/* -------------------------------------------------------------------------- */
/*  底座弧 + 律动针（一个自绘对象）                                              */
/*                                                                           */
/*  为什么不用 lv_line / lv_arc 对象：25 根针就是 25 个对象，每个都吃内部 RAM     */
/*  （这板子投屏时内部 RAM 只剩 ~90 KB），而且每个对象各自失效，刷新时算不过来。  */
/*  这里和 music 的圆周律动同一套做法：一个透明对象，DRAW_MAIN 里直接画线，       */
/*  失效只标"变化的那一段"，静止时一次重绘都不产生。                             */
/* -------------------------------------------------------------------------- */

/** @brief 我们的角度（0°=12 点）换算成 LVGL 弧角度（0°=3 点，顺时针） */
static float arc_angle_lv(float deg)
{
    float a = deg + 270.0f;
    while (a < 0.0f) {
        a += 360.0f;
    }
    while (a >= 360.0f) {
        a -= 360.0f;
    }
    return a;
}

/**
 * @brief 自绘层的绝对原点。
 *
 * 合并进分页容器后，整页会被横向平移（第 1 页在 x=+466），所有手算坐标
 * 必须基于对象当前的实际位置，不能再用"屏幕原点"这个假设。
 */
static void wave_origin(int32_t *ox, int32_t *oy)
{
    if (s_wave == NULL) {
        *ox = 0;
        *oy = 0;
        return;
    }
    lv_area_t c;
    lv_obj_get_coords(s_wave, &c);
    *ox = c.x1;
    *oy = c.y1;
}

static void wave_draw_cb(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    int32_t ox = 0;
    int32_t oy = 0;
    wave_origin(&ox, &oy);
    const int32_t cx = ox + GAME_SCREEN_SIZE / 2;
    const int32_t cy = oy + GAME_SCREEN_SIZE / 2;

    /* 底座弧：中心线 r=220、宽 4。这根线永远完整，律动不会把它撕成锯齿 */
    const float a0 = arc_angle_lv(s_arc_deg - GAME_ARC_HALF_DEG);

    lv_draw_arc_dsc_t adsc;
    lv_draw_arc_dsc_init(&adsc);
    adsc.center.x = cx;
    adsc.center.y = cy;
    adsc.radius = (uint16_t)GAME_FIELD_R;
    adsc.width = GAME_ARC_WIDTH;
    adsc.color = lv_color_hex(COL_ACCENT);
    adsc.opa = LV_OPA_COVER;
    adsc.rounded = 1;
    adsc.start_angle = a0;
    adsc.end_angle = a0 + GAME_ARC_HALF_DEG * 2.0f;
    lv_draw_arc(layer, &adsc);

    /* 每根针：从针根（悬空于底座内侧）指向圆心，长度由频谱决定 */
    const float root = game_needle_root();
    for (int i = 0; i < GAME_ARC_POINTS; i++) {
        if (s_needle_len[i] < 1) {
            continue;
        }
        const float deg = s_arc_deg - GAME_ARC_HALF_DEG + SEG_DEG * (float)i;
        const float rad = deg * DEG2RAD_F;
        const float sa = sinf(rad);
        const float ca = cosf(rad);
        const float r_out = root - (float)s_needle_len[i];

        lv_draw_line_dsc_t dsc;
        lv_draw_line_dsc_init(&dsc);
        dsc.color = s_needle_col[i];
        dsc.width = NEEDLE_W;
        dsc.opa = LV_OPA_COVER;
        dsc.round_start = 1;
        dsc.round_end = 1;
        dsc.p1.x = (lv_value_precise_t)((float)cx + root * sa);
        dsc.p1.y = (lv_value_precise_t)((float)cy - root * ca);
        dsc.p2.x = (lv_value_precise_t)((float)cx + r_out * sa);
        dsc.p2.y = (lv_value_precise_t)((float)cy - r_out * ca);
        lv_draw_line(layer, &dsc);
    }
}

/**
 * @brief 标脏整条环带（弧 + 针），用于弧角度变化时。
 *
 * 只标弧的外接矩形（几百 px 宽的窄块）时，这块在分块刷屏链路上清不干净，
 * 表现为旧弧留在原地（拖影）。这里把标脏范围横向拉满一整页：
 * 变成"整页宽 x 弧带高"的窄带，和滑屏整屏重绘走同一条可靠的 flush 路径。
 * 面积 466 x (弧带高) 约 60~100 KB，只在弧真正转动的那一帧发生。
 */
static void invalidate_band(float center_deg)
{
    const float a0 = arc_angle_lv(center_deg - GAME_ARC_HALF_DEG);
    /* 覆盖范围：底座外沿(222) 到 满幅针尖(212-45=167)，再留点余量 */
    const float r_outer = GAME_FIELD_R + (float)GAME_ARC_WIDTH * 0.5f;
    const float r_inner = game_needle_root() - GAME_WAVE_DEPTH;
    const float r_mid = (r_outer + r_inner) * 0.5f;
    const int w = (int)(r_outer - r_inner) + NEEDLE_W + 6;

    int32_t ox = 0;
    int32_t oy = 0;
    wave_origin(&ox, &oy);

    lv_area_t area;
    lv_draw_arc_get_area(ox + GAME_SCREEN_SIZE / 2, oy + GAME_SCREEN_SIZE / 2,
                         (uint16_t)r_mid, a0, a0 + GAME_ARC_HALF_DEG * 2.0f,
                         w, true, &area);

    /* 横向拉满整页：窄块的旧内容清不掉，整行宽的窄带才稳 */
    area.x1 = ox;
    area.x2 = ox + GAME_SCREEN_SIZE - 1;
    lv_obj_invalidate_area(s_wave, &area);
}

/** @brief 算某根针 lo..hi 这段的矩形（页面绝对坐标）；s_wave 没建好时返回 false */
static bool needle_area(int i, int lo, int hi, lv_area_t *area)
{
    if (s_wave == NULL || hi <= lo) {
        return false;
    }

    int32_t ox = 0;
    int32_t oy = 0;
    wave_origin(&ox, &oy);
    const int32_t cx = ox + GAME_SCREEN_SIZE / 2;
    const int32_t cy = oy + GAME_SCREEN_SIZE / 2;
    const float root = game_needle_root();
    const float deg = s_arc_deg - GAME_ARC_HALF_DEG + SEG_DEG * (float)i;
    const float rad = deg * DEG2RAD_F;

    const float r_mid = root - (float)(lo + hi) * 0.5f;
    const int bx = cx + (int32_t)lroundf(r_mid * sinf(rad));
    const int by = cy - (int32_t)lroundf(r_mid * cosf(rad));
    const int half = (hi - lo) / 2 + NEEDLE_W / 2 + 2;

    lv_area_set(area, bx - half, by - half, bx + half, by + half);
    return true;
}

/**
 * @brief 移动小球，并把"旧位置 -> 新位置"整条横带标脏。
 *
 * 只标小球自己那两块 18x18 的小矩形（lv_obj_align 的默认行为）时，旧位置
 * 在分块刷屏链路上清不干净，看起来就是小球拖影。这里改成标一条
 * **整页宽、只覆盖移动高度**的窄带：和滑屏整屏重绘是同一种形状的 flush 区域。
 * 面积 466 x (18 + |dy|) 约 20 KB/帧，远小于整屏 434 KB。
 */
static void ball_move_to(int32_t bx, int32_t by)
{
    if (s_ball == NULL) {
        return;
    }
    if (s_ball_moved && bx == s_ball_x && by == s_ball_y) {
        return;                     /* 位置没变：一次重绘都不产生 */
    }

    const int32_t r = (int32_t)GAME_BALL_R + 2;    /* 半径 + 余量 */
    int32_t y1 = by - r;
    int32_t y2 = by + r;
    if (s_ball_moved) {
        y1 = LV_MIN(y1, s_ball_y - r);             /* 旧位置一起盖住 */
        y2 = LV_MAX(y2, s_ball_y + r);
    }

    int32_t ox = 0;
    int32_t oy = 0;
    wave_origin(&ox, &oy);
    const int32_t cy = oy + GAME_SCREEN_SIZE / 2;

    lv_area_t band;
    lv_area_set(&band, ox, cy + y1, ox + GAME_SCREEN_SIZE - 1, cy + y2);
    lv_obj_invalidate_area(s_wave, &band);

    if (s_ball_moved) {
        /* 临时诊断：把旧/新球心的绝对坐标交给 flush 探针（定位完删除） */
        const int32_t ccx = ox + GAME_SCREEN_SIZE / 2;
        ui_trace_ball(ccx + s_ball_x, cy + s_ball_y,
                      ccx + bx, cy + by, (int32_t)GAME_BALL_R);
    }

    lv_obj_align(s_ball, LV_ALIGN_CENTER, bx, by);

    s_ball_x = bx;
    s_ball_y = by;
    s_ball_moved = true;
}

/* -------------------------------------------------------------------------- */

static void on_restart_clicked(lv_event_t *event)
{
    (void)event;

    float deg = 0.0f;
    (void)game_imu_get(&deg, NULL);

    /*
     * 这里不能用"哨兵角度"（比如 -1000）去触发重绘：自绘回调是直接拿 s_arc_deg
     * 画弧的，归一化之后会落在某个随机方向，于是屏幕上多出一条谁也不会再标脏的
     * 幽灵弧（表现为重开后旧弧残留）。
     * 正确做法：先把旧位置的整条带标脏，再切到新角度并标脏新位置。
     */
    invalidate_band(s_arc_deg);

    game_reset(deg);
    s_arc_deg = deg;
    for (int i = 0; i < GAME_ARC_POINTS; i++) {
        s_needle_len[i] = 0;
        s_needle_col[i] = s_needle_base_col[i];
    }
    invalidate_band(s_arc_deg);

    lv_obj_set_hidden(s_over_panel, true);
    ESP_LOGI(TAG, "restart at %.0f deg", (double)deg);
}

/* -------------------------------------------------------------------------- */

/*
 * 一句话音频状态（原 game_audio.c 里的实现）。
 *
 * 合并成单 app 后投屏只由 music_dlna 承担（它还要负责封面、SNTP 校时），
 * 这里直接读它的状态和播放器快照，不再需要 game_audio 那套并行的 renderer。
 */
static void game_state_text(char *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return;
    }

    music_status_t st;
    music_player_status(&st);
    switch (st.state) {
    case MUSIC_STATE_PLAYING:
        snprintf(buf, len, "播放中");
        return;
    case MUSIC_STATE_PAUSED:
        snprintf(buf, len, "暂停");
        return;
    case MUSIC_STATE_STOPPED:
        snprintf(buf, len, "投屏结束");
        return;
    case MUSIC_STATE_ERROR:
        snprintf(buf, len, "音频错误");
        return;
    default:
        break;
    }

    if (music_dlna_ready()) {
        snprintf(buf, len, "等投屏");
        return;
    }

    const wifi_config_state_t ws = wifi_config_get_state();
    if (ws == WIFI_CFG_STATE_FAILED) {
        snprintf(buf, len, "未配网");
    } else if (ws == WIFI_CFG_STATE_CONNECTED) {
        snprintf(buf, len, "启动投屏");
    } else {
        snprintf(buf, len, "联网中");
    }
}

static void tick_cb(lv_timer_t *timer)
{
    (void)timer;

    const int64_t now_us = esp_timer_get_time();
    float dt = (float)GAME_TICK_MS / 1000.0f;
    if (s_last_us != 0) {
        dt = (float)(now_us - s_last_us) * 1e-6f;
        /* 卡顿/页面切回来的保护：单步最多推进 100 ms，否则碰撞会穿模 */
        if (dt > 0.1f) {
            dt = 0.1f;
        }
    }
    s_last_us = now_us;

    float deg = 0.0f;
    float mag = 0.0f;
    const bool valid = game_imu_get(&deg, &mag);

    /* 1) 频谱 -> 弧面。没在播就灌 0，表面平滑退回圆弧（边界不会突然抖） */
    music_status_t mst;
    music_player_status(&mst);
    float bands[GAME_SPEC_BANDS];
    const bool playing = (mst.state == MUSIC_STATE_PLAYING) &&
                         music_player_spectrum(bands, GAME_SPEC_BANDS);
    game_set_wave(playing ? bands : NULL, playing ? GAME_SPEC_BANDS : 0);

    /* 2) 物理（波形已就位，这一帧的碰撞用的就是刚算出来的表面） */
    game_step(dt, deg, valid);

    game_view_t view;
    game_view(&view);

    const float root = game_needle_root();
    (void)game_surface(s_surf, GAME_ARC_POINTS);

    /* 3) 弧角度变了：整条带（弧 + 针）一起转，标脏新旧两个位置 */
    const bool arc_moved = (fabsf(view.arc_deg - s_arc_deg) > ARC_EPS_DEG);
    if (arc_moved) {
        if (s_arc_deg > -900.0f) {
            invalidate_band(s_arc_deg);
        }
        s_arc_deg = view.arc_deg;
        invalidate_band(s_arc_deg);
    }

    /*
     * 4) 针长/颜色：角度没变时只标脏"这一根针变化的那一段"。
     *
     * 两条硬约束，都是实测出来的：
     *   - 长度/颜色必须和标脏**一起**提交。以前是无条件 s_needle_len[i] = len /
     *     s_needle_col[i] = ...，但变化不足 NEEDLE_DIRTY_PX 时不标脏 —— 1 px 的
     *     收缩被吞掉：画出来的针短了、旧的那一截却从没被刷过，于是针尾留残影。
     *   - **不能把多根针的脏区合并成一个大矩形**。这块屏是 16 行一批往面板写，
     *     一次约 3.5 ms；合并后单块要 200 行 = 十几次写、30 ms 才画完，而面板
     *     已经在显示了，于是整片圆弧区被撕成旧帧/新帧交替（表现为"线条乱渲染、
     *     混乱区跟着弧跑"）。逐针标小框，每次只写几毫秒，视觉上反而是干净的。
     */
    for (int i = 0; i < GAME_ARC_POINTS; i++) {
        int len = (int)lroundf(root - s_surf[i]);
        if (len < 0) {
            len = 0;
        }

        /* 亮度按"超出静音基线的那部分"算，否则静音的小刻度也会亮着 */
        float energy = ((float)len - GAME_NEEDLE_MIN) / (GAME_WAVE_DEPTH - GAME_NEEDLE_MIN);
        if (energy < 0.0f) {
            energy = 0.0f;
        } else if (energy > 1.0f) {
            energy = 1.0f;
        }
        const uint8_t bright = (uint8_t)(110.0f + 145.0f * energy);
        const lv_color_t col = lv_color_mix(s_needle_base_col[i], lv_color_black(),
                                           (uint8_t)(255 - bright));

        const int delta = (len > s_needle_len[i]) ? (len - s_needle_len[i]) : (s_needle_len[i] - len);
        /* 弧转过整条带已标脏，这时可以直接提交；否则要攒到门限才一起提交 */
        if (!arc_moved && delta < NEEDLE_DIRTY_PX) {
            continue;
        }

        if (!arc_moved && delta > 0) {
            lv_area_t one;
            if (needle_area(i, LV_MIN(len, s_needle_len[i]), LV_MAX(len, s_needle_len[i]), &one)) {
                lv_obj_invalidate_area(s_wave, &one);
            }
        }
        s_needle_len[i] = len;
        s_needle_col[i] = col;
    }

    /* 5) 球与文字 */
    ball_move_to((int32_t)lroundf(view.bx), (int32_t)lroundf(view.by));

    char buf[64];
    snprintf(buf, sizeof(buf), "%d", view.score);
    label_set(s_score, buf);

    /*
     * 调试行里的 |g| 每帧都在抖，50 Hz 跟着刷新等于每帧重排一次中文标签
     * （FreeType + CJK 字形，单次 10 ms 级），实测把帧率压到 23 fps 上下。
     * 限到 4 Hz：调试信息够看就行，别拿它拖累整个页面。
     */
    if (lv_tick_elaps(s_debug_tick) >= 250) {
        s_debug_tick = lv_tick_get();
        char state[24];
        game_state_text(state, sizeof(state));
        if (valid) {
            snprintf(buf, sizeof(buf), "%d deg |g| %.1f %s", (int)lroundf(deg), (double)mag, state);
        } else {
            snprintf(buf, sizeof(buf), "-- |g| %.1f %s", (double)mag, state);
        }
        label_set(s_debug, buf);
    }

    if (view.over) {
        if (lv_obj_is_hidden(s_over_panel)) {
            snprintf(buf, sizeof(buf), "得分 %d", view.score);
            label_set(s_over_score, buf);
            lv_obj_set_hidden(s_over_panel, false);
            lv_obj_move_foreground(s_over_panel);
            ESP_LOGI(TAG, "game over, score %d", view.score);
        }
    }
}

/* -------------------------------------------------------------------------- */

static void build_over_panel(lv_obj_t *scr)
{
    s_over_panel = lv_obj_create(scr);
    lv_obj_set_size(s_over_panel, GAME_SCREEN_SIZE, GAME_SCREEN_SIZE);
    lv_obj_center(s_over_panel);
    lv_obj_set_style_bg_color(s_over_panel, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_over_panel, LV_OPA_70, 0);
    lv_obj_set_style_border_width(s_over_panel, 0, 0);
    lv_obj_set_style_radius(s_over_panel, 0, 0);
    lv_obj_set_style_pad_all(s_over_panel, 0, 0);
    lv_obj_set_scrollable(s_over_panel, false);
    lv_obj_set_clickable(s_over_panel, true);
    lv_obj_add_event_cb(s_over_panel, on_restart_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_set_hidden(s_over_panel, true);

    lv_obj_t *title = label_create(s_over_panel, "GAME OVER", cjk_font_or(28, &lv_font_montserrat_28),
                                   COL_TEXT);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -46);

    s_over_score = label_create(s_over_panel, "得分 0", cjk_font_or(20, &lv_font_montserrat_20),
                                COL_ACCENT);
    lv_obj_align(s_over_score, LV_ALIGN_CENTER, 0, 6);

    lv_obj_t *hint = label_create(s_over_panel, "轻触屏幕重开", cjk_font_or(16, &lv_font_montserrat_16),
                                  COL_DIM);
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 60);
}

/** @brief 位置色：低频端红 -> 高频端蓝，4 个锚点线性插值 */
static void needle_colors_init(void)
{
    static const uint32_t anchor[4] = {
        GAME_WAVE_COL_0, GAME_WAVE_COL_1, GAME_WAVE_COL_2, GAME_WAVE_COL_3,
    };

    for (int i = 0; i < GAME_ARC_POINTS; i++) {
        const float t = (float)i / (float)(GAME_ARC_POINTS - 1) * 3.0f;   /* 0..3 */
        int seg = (int)t;
        if (seg > 2) {
            seg = 2;
        }
        const uint8_t frac = (uint8_t)((t - (float)seg) * 255.0f);
        s_needle_base_col[i] = lv_color_mix(lv_color_hex(anchor[seg + 1]),
                                            lv_color_hex(anchor[seg]), frac);
        s_needle_col[i] = s_needle_base_col[i];
        s_needle_len[i] = 0;
        s_surf[i] = game_needle_root() - GAME_NEEDLE_MIN;
    }
}

esp_err_t game_ui_create(lv_obj_t *parent)
{
    if (parent == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (cjk_font_init() != ESP_OK) {
        ESP_LOGW(TAG, "CJK font unavailable, UI falls back to Montserrat");
    }

    lv_obj_t *scr = parent;
    lv_obj_set_scrollable(scr, false);
    /* 分页容器里的子页保持透明，背景由 app_main 统一铺在屏幕上 */
    if (lv_obj_get_parent(scr) == NULL) {
        ui_bg_apply(scr);
    }

    needle_colors_init();

    /* 律动层：先建，画在球和文字下面 */
    s_wave = lv_obj_create(scr);
    lv_obj_set_size(s_wave, GAME_SCREEN_SIZE, GAME_SCREEN_SIZE);
    lv_obj_set_pos(s_wave, 0, 0);
    lv_obj_set_style_bg_opa(s_wave, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_wave, 0, 0);
    lv_obj_set_style_radius(s_wave, 0, 0);
    lv_obj_set_style_pad_all(s_wave, 0, 0);
    lv_obj_set_scrollable(s_wave, false);
    lv_obj_set_clickable(s_wave, false);
    lv_obj_add_event_cb(s_wave, wave_draw_cb, LV_EVENT_DRAW_MAIN, NULL);

    /* 小球 */
    s_ball = lv_obj_create(scr);
    lv_obj_set_size(s_ball, (int32_t)(GAME_BALL_R * 2.0f), (int32_t)(GAME_BALL_R * 2.0f));
    lv_obj_set_style_radius(s_ball, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_ball, lv_color_hex(COL_BALL), 0);
    lv_obj_set_style_bg_opa(s_ball, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ball, 0, 0);
    lv_obj_set_style_pad_all(s_ball, 0, 0);
    lv_obj_set_scrollable(s_ball, false);
    lv_obj_set_clickable(s_ball, false);
    lv_obj_center(s_ball);

    /* 得分：半透明，尽量不挡球 */
    s_score = label_create(scr, "0", &lv_font_montserrat_20, COL_TEXT);
    lv_obj_align(s_score, LV_ALIGN_CENTER, 0, -170);
    lv_obj_set_style_text_opa(s_score, LV_OPA_70, 0);

    /* 调试行：重力分量与音频状态，验证 IMU / 投屏时看这一行 */
    s_debug = label_create(scr, "--", cjk_font_or(14, &lv_font_montserrat_14), COL_DIM);
    lv_obj_align(s_debug, LV_ALIGN_CENTER, 0, 176);
    lv_obj_set_style_text_opa(s_debug, LV_OPA_60, 0);

    build_over_panel(scr);

    /* 先用当前重力方向摆好圆弧，球朝它飞，开局必定接住一次 */
    float deg = 0.0f;
    (void)game_imu_get(&deg, NULL);
    game_reset(deg);
    s_arc_deg = deg;

    s_tick_timer = lv_timer_create(tick_cb, GAME_TICK_MS, NULL);

    /* 临时诊断：装上 flush 探针（定位拖影用，定位完删除这行 + ui_trace.c） */
    ui_trace_begin(lv_obj_get_display(scr));

    ESP_LOGI(TAG, "page ready (%dx%d), arc +-%.0f deg, base r=%.0f, wave depth %.0f",
             GAME_SCREEN_SIZE, GAME_SCREEN_SIZE, (double)GAME_ARC_HALF_DEG,
             (double)game_surface_base(), (double)GAME_WAVE_DEPTH);
    return ESP_OK;
}

void game_ui_set_active(bool active)
{
    if (s_tick_timer == NULL) {
        return;
    }
    if (active) {
        /* 暂停期间时间在走：把上一帧时间戳清掉，否则恢复瞬间 dt 是个大数，
           球会瞬移一大段（物理步进按真实时间算的） */
        s_last_us = 0;
        lv_timer_resume(s_tick_timer);
    } else {
        lv_timer_pause(s_tick_timer);
    }
}
