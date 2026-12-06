/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * plane_ui：LVGL 界面与自绘（飞机 / 障碍 / 粒子 / HUD / 结束面板）
 *
 * 渲染方式沿用 game/main/game_ui.c 的结论（这块屏是 QSPI CO5300，LVGL 走
 * partial 模式，按 draw buffer 高度一批批写面板）：
 *   - 一个铺满屏幕的透明对象，所有实体在 LV_EVENT_DRAW_MAIN 里用 lv_draw_* 画；
 *   - 每帧只对"移动前 ∪ 移动后"的**整页宽窄带**调 lv_obj_invalidate_area()，
 *     绝不用贴着实体的小矩形：这块屏对窄块窗口写入清不干净，旧位置会留在
 *     原地，看起来就是拖影（game 里小球/频谱弧踩过同一个坑）；
 *   - 绝不对整屏 invalidate（合并成大块必撕裂）；
 *   - 一条带的高度尽量 <= UI_FLUSH_LINES(main.c，48)，即一次窗口写完。
 *
 * 分数标签故意建在自绘层**下面**：脏区重绘时先画分数再画实体，
 * 障碍经过顶部时压在数字上，而不是数字挡住障碍（否则看不见就等于暗雷）。
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#include "lvgl.h"
#include "cjk_font.h"
#include "ui_bg.h"

#include "plane_config.h"
#include "plane_game.h"
#include "plane_imu.h"
#include "plane_ui.h"

static const char *TAG = "plane.ui";

#define DEG2RAD_F       0.01745329251994f
#define TAP_MAX_MS      350         /* 按多久算"点击" */
#define PITCH_LABEL_MS  200         /* 校准页俯仰读数刷新间隔 */

/* 颜色 */
#define COL_PLANE_BODY  0xEAF4FF
#define COL_PLANE_WING  0x7FA8E8
#define COL_PLANE_FLAME 0xFF9A3C
#define COL_TEXT        0xE9F2FF
#define COL_TEXT_DIM    0x8FA6C8
#define COL_HINT        0xCFE0FF
#define COL_ACCENT      0x9CE3FF
#define COL_PANEL_BG    0x0B1020
#define COL_PANEL_EDGE  0x3A4A6B

static plane_game_t s_game;
static bool s_imu_present = false;
static float s_live_pitch = 0.0f;

static lv_obj_t *s_canvas = NULL;
static lv_obj_t *s_score = NULL;
static lv_obj_t *s_hint = NULL;
static lv_obj_t *s_pitch = NULL;
static lv_obj_t *s_big = NULL;
static lv_obj_t *s_panel = NULL;
static lv_obj_t *s_panel_score = NULL;
static lv_obj_t *s_panel_best = NULL;
static lv_timer_t *s_timer = NULL;

/* 触摸 */
static bool s_touch_down = false;
static int32_t s_touch_x = 0;
static int32_t s_touch_y = 0;
static uint32_t s_touch_ms = 0;
static bool s_tap = false;

/*
 * 脏区影子：记住上一次画在哪里。横向位置只用来判"要不要重绘"——带本身一律
 * 整页宽，原因见 ui_invalidate() 的注释（这块屏窄块写不干净）。
 *
 * x 必须参与判重：带是整页宽的，纯横向移动（压坡度稳住不变）时 y 和外形签名
 * 都不变，若只看纵向就会整帧跳过重绘，飞机在屏幕上停在原地、逻辑却已经飞走，
 * 下一帧再跳过去就成了拖影。
 */
typedef struct {
    bool valid;
    int32_t x;          /* 上次登记的横向中心像素 */
    int32_t y1, y2;
    uint32_t sig;       /* 外形签名（压坡度、透明度）：变了就必须重绘 */
} dirty_t;

static dirty_t s_dirty_obs[PLANE_OBS_MAX];
static dirty_t s_dirty_fx[PLANE_FX_MAX];
static dirty_t s_dirty_plane;

/* 本帧要重画的"带"：整页宽 × 纵向一段，同帧内相邻的带会合并 */
#define PLANE_BAND_MAX  12
static int32_t s_band_y1[PLANE_BAND_MAX];
static int32_t s_band_y2[PLANE_BAND_MAX];
static int s_band_n = 0;

/* 文本缓存：只在内容变化时 set_text（CJK 排版单次 10 ms 级） */
static uint32_t s_score_shown = 0xFFFFFFFFu;
static char s_hint_shown[64];
static char s_pitch_shown[24];
static char s_big_shown[8];
static bool s_panel_visible = false;
static uint32_t s_best_saved = 0;
static uint32_t s_last_pitch_ms = 0;
static int64_t s_last_us = 0;
static uint8_t s_last_state = 0xFF;   /* 状态切换时整屏刷一次，见 tick_cb */

#if PLANE_DEBUG_STATS
static uint32_t s_dbg_frames = 0;
static uint32_t s_dbg_dirty = 0;
static uint32_t s_dbg_max_us = 0;
static uint32_t s_dbg_next_ms = 0;
#endif

/* -------------------------------------------------------------------------- */
/*  NVS：最高分（namespace plane / key best）                                   */
/* -------------------------------------------------------------------------- */

static uint32_t best_load(void)
{
    nvs_handle_t h;
    uint32_t v = 0;
    if (nvs_open("plane", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u32(h, "best", &v) != ESP_OK) {
            v = 0;
        }
        nvs_close(h);
    }
    return v;
}

static void best_save(uint32_t v)
{
    nvs_handle_t h;
    if (nvs_open("plane", NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_u32(h, "best", v) == ESP_OK) {
            nvs_commit(h);
        }
        nvs_close(h);
    }
}

/* -------------------------------------------------------------------------- */
/*  绘制小工具                                                                  */
/* -------------------------------------------------------------------------- */

static uint32_t darken(uint32_t c, unsigned pct)
{
    const unsigned r = ((c >> 16) & 0xFFu) * pct / 100u;
    const unsigned g = ((c >> 8) & 0xFFu) * pct / 100u;
    const unsigned b = (c & 0xFFu) * pct / 100u;
    return ((r > 255u ? 255u : r) << 16) | ((g > 255u ? 255u : g) << 8) |
           (b > 255u ? 255u : b);
}

/**
 * @brief 绘图坐标统一取整（四舍五入）。
 *
 * 实体在逻辑层是浮点位置，但这里必须先把坐标取整再画、再用**同一个整数值**
 * 算脏区：否则"画在浮点、标脏按截断"会让慢速微调时实体在包围盒里来回挪，
 * 视觉上就是抽搐；而且脏区判重（位置没变就不重绘）也会判错。
 */
static float snapf(float v)
{
    return floorf(v + 0.5f);
}

/**
 * @brief 压坡度量化到 0.5°。
 *
 * 三角形只能按浮点顶点光栅化，角度每帧微变会让边缘像素在"盖上/没盖上"之间跳，
 * 慢速平飞时看起来就是机翼边缘在抖。中心取整 + 角度量化之后，同一个位置上
 * 画出的三角形是像素级一致的，只有跨过 0.5° 才换一次形状。
 */
static float bank_q(float bank)
{
    return floorf(bank * 2.0f + 0.5f) * 0.5f;
}

static void rot_pt(float x, float y, float deg, float *ox, float *oy)
{
    const float r = deg * DEG2RAD_F;
    const float c = cosf(r);
    const float s = sinf(r);
    *ox = x * c - y * s;
    *oy = x * s + y * c;
}

static void draw_tri(lv_layer_t *layer, const float px[3], const float py[3],
                     uint32_t color, lv_opa_t opa)
{
    lv_draw_triangle_dsc_t d;
    lv_draw_triangle_dsc_init(&d);
    d.color = lv_color_hex(color);
    d.opa = opa;
    for (int i = 0; i < 3; i++) {
        d.p[i].x = px[i];
        d.p[i].y = py[i];
    }
    lv_draw_triangle(layer, &d);
}

/** @brief 以 (cx,cy) 为中心、按 bank 旋转后画一个局部三角形 */
static void tri_local(lv_layer_t *layer, float cx, float cy, float bank,
                      const float lx[3], const float ly[3], uint32_t color)
{
    float px[3];
    float py[3];
    for (int i = 0; i < 3; i++) {
        rot_pt(lx[i], ly[i], bank, &px[i], &py[i]);
        px[i] += cx;
        py[i] += cy;
    }
    draw_tri(layer, px, py, color, LV_OPA_COVER);
}

static void draw_seg(lv_layer_t *layer, float x1, float y1, float x2, float y2,
                     uint32_t color, int32_t width, lv_opa_t opa)
{
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.color = lv_color_hex(color);
    d.opa = opa;
    d.width = width;
    d.round_start = 1;
    d.round_end = 1;
    d.p1.x = x1;
    d.p1.y = y1;
    d.p2.x = x2;
    d.p2.y = y2;
    lv_draw_line(layer, &d);
}

static void draw_disc(lv_layer_t *layer, float cx, float cy, float r,
                      uint32_t color, lv_opa_t opa)
{
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = lv_color_hex(color);
    d.bg_opa = opa;
    d.radius = LV_RADIUS_CIRCLE;
    lv_area_t a;
    a.x1 = (int32_t)(cx - r);
    a.y1 = (int32_t)(cy - r);
    a.x2 = (int32_t)(cx + r);
    a.y2 = (int32_t)(cy + r);
    lv_draw_rect(layer, &d, &a);
}

/* -------------------------------------------------------------------------- */
/*  自绘层                                                                      */
/* -------------------------------------------------------------------------- */

static void draw_plane(lv_layer_t *layer, float cx, float cy, float bank)
{
    /* 机身：机头永远朝屏幕 12 点 */
    static const float body_x[3] = { 0.0f, -6.5f, 6.5f };
    static const float body_y[3] = { -14.0f, 10.0f, 10.0f };
    tri_local(layer, cx, cy, bank, body_x, body_y, COL_PLANE_BODY);

    /* 两片后掠翼 */
    static const float wingl_x[3] = { -2.0f, -15.0f, -3.0f };
    static const float wingl_y[3] = { 6.0f, 10.5f, 1.0f };
    static const float wingr_x[3] = { 2.0f, 15.0f, 3.0f };
    static const float wingr_y[3] = { 6.0f, 10.5f, 1.0f };
    tri_local(layer, cx, cy, bank, wingl_x, wingl_y, COL_PLANE_WING);
    tri_local(layer, cx, cy, bank, wingr_x, wingr_y, COL_PLANE_WING);

    /* 尾焰：压坡度时跟着机身走 */
    float fx;
    float fy;
    rot_pt(0.0f, 12.0f, bank, &fx, &fy);
    float tx;
    float ty;
    rot_pt(0.0f, 18.0f, bank, &tx, &ty);
    draw_seg(layer, cx + fx, cy + fy, cx + tx, cy + ty, COL_PLANE_FLAME, 3, LV_OPA_COVER);
}

static void draw_obstacle(lv_layer_t *layer, const plane_obstacle_t *o)
{
    const uint32_t col = (o->kind == PLANE_OBJ_ROCK) ? 0xB8BCC6
                         : (o->kind == PLANE_OBJ_BALLOON) ? 0xFF8A5B
                         : 0x6BE3D6;
    const float x = snapf(o->x);
    const float y = snapf(o->y);

    /*
     * 不画拖尾线：障碍本来就只往下走，拖尾只会被看成"拖影"。
     * 用外圈暗环 + 内圈高光交代体积感就够了。
     */
    draw_disc(layer, x, y, o->vis_r + 1.5f, darken(col, 45), LV_OPA_COVER);
    draw_disc(layer, x, y, o->vis_r, col, LV_OPA_COVER);
    draw_disc(layer, x - o->vis_r * 0.32f, y - o->vis_r * 0.32f,
              o->vis_r * 0.34f, 0xFFFFFF, LV_OPA_60);
}

static void draw_particles(lv_layer_t *layer, const plane_particle_t *p)
{
    const float k = p->life / p->life_max;
    const lv_opa_t opa = (lv_opa_t)(k * 255.0f);
    const float x = snapf(p->x);
    const float y = snapf(p->y);
    draw_seg(layer, x, y, x - p->vx * 0.02f, y - p->vy * 0.02f, p->color, 2, opa);
}

static void canvas_draw_cb(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);

    lv_area_t c;
    lv_obj_get_coords(s_canvas, &c);
    const float ox = (float)c.x1;
    const float oy = (float)c.y1;

    for (int i = 0; i < PLANE_FX_MAX; i++) {
        if (s_game.fx[i].active) {
            draw_particles(layer, &s_game.fx[i]);
        }
    }
    for (int i = 0; i < PLANE_OBS_MAX; i++) {
        if (s_game.obs[i].active) {
            draw_obstacle(layer, &s_game.obs[i]);
        }
    }
    draw_plane(layer, ox + snapf(s_game.x), oy + snapf(s_game.y),
               bank_q(s_game.bank_deg));
}

/* -------------------------------------------------------------------------- */
/*  脏区                                                                        */
/* -------------------------------------------------------------------------- */

static void band_reset(void)
{
    s_band_n = 0;
}

/**
 * @brief 加入一条纵向区间，和已有的带重叠/相邻就合并。
 *
 * 带满了（正常游戏不可能：同屏最多 5 障碍 + 16 粒子 + 飞机，且大量相邻）
 * 就并进"空隙最小"的那条，宁可多刷一块，也不能丢一块。
 */
static void band_add(int32_t y1, int32_t y2)
{
    if (y2 < y1) {
        const int32_t t = y1;
        y1 = y2;
        y2 = t;
    }
    if (y2 < 0 || y1 >= PLANE_SCREEN_SIZE) {
        return;
    }
    if (y1 < 0) {
        y1 = 0;
    }
    if (y2 > PLANE_SCREEN_SIZE - 1) {
        y2 = PLANE_SCREEN_SIZE - 1;
    }

    for (int i = 0; i < s_band_n; i++) {
        if (y1 <= s_band_y2[i] + 1 && y2 + 1 >= s_band_y1[i]) {
            if (y1 < s_band_y1[i]) {
                s_band_y1[i] = y1;
            }
            if (y2 > s_band_y2[i]) {
                s_band_y2[i] = y2;
            }
            return;
        }
    }

    if (s_band_n < PLANE_BAND_MAX) {
        s_band_y1[s_band_n] = y1;
        s_band_y2[s_band_n] = y2;
        s_band_n++;
        return;
    }

    int best = 0;
    int32_t best_gap = 0x7FFFFFFF;
    for (int i = 0; i < s_band_n; i++) {
        int32_t gap;
        if (y2 < s_band_y1[i]) {
            gap = s_band_y1[i] - y2;
        } else if (y1 > s_band_y2[i]) {
            gap = y1 - s_band_y2[i];
        } else {
            gap = 0;
        }
        if (gap < best_gap) {
            best_gap = gap;
            best = i;
        }
    }
    if (y1 < s_band_y1[best]) {
        s_band_y1[best] = y1;
    }
    if (y2 > s_band_y2[best]) {
        s_band_y2[best] = y2;
    }
}

/**
 * @brief 把一个实体的"旧位置 ∪ 新位置"纵向范围登记进本帧的脏区。
 *
 * x、纵向范围、外形签名都没变就整块跳过：静止画面（校准页、结束面板）
 * 因此一行都不刷。x 虽然不影响带的宽度，但必须参与判重，否则纯横向移动
 * 会被当成"没变"而漏掉重绘。
 */
static void band_entity(dirty_t *slot, bool now, int32_t x, int32_t y1, int32_t y2,
                        uint32_t sig)
{
    const bool same = slot->valid && now && slot->sig == sig && slot->x == x &&
                      slot->y1 == y1 && slot->y2 == y2;
    if (!same) {
        if (slot->valid) {
            band_add(slot->y1, slot->y2);   /* 擦掉旧位置 */
        }
        if (now) {
            band_add(y1, y2);
        }
    }
    slot->valid = now;
    slot->sig = now ? sig : 0;
    slot->x = now ? x : 0;
    slot->y1 = now ? y1 : 0;
    slot->y2 = now ? y2 : 0;
}

/**
 * @brief 标脏。返回本帧要刷的带数（统计用）。
 *
 * 只用"整页宽 × 纵向一段"的带，绝不用贴着实体的小矩形：
 * 这块屏（CO5300 + QSPI + partial 模式）对窄块的窗口写入清不干净，
 * 旧位置会留在原地，看起来就是拖影 —— game/main/game_ui.c 里的小球和
 * 频谱弧踩过同一个坑，改成整页宽窄带就好了。
 * 纵向高度仍受 UI_FLUSH_LINES 约束，一条带最好一次写完。
 */
static int ui_invalidate(void)
{
    lv_area_t c;
    lv_obj_get_coords(s_canvas, &c);
    const int32_t ox = c.x1;
    const int32_t oy = c.y1;

    band_reset();

    for (int i = 0; i < PLANE_OBS_MAX; i++) {
        const plane_obstacle_t *o = &s_game.obs[i];
        if (!o->active) {
            band_entity(&s_dirty_obs[i], false, 0, 0, 0, 0);
            continue;
        }
        /* 外沿是 vis_r+1.5 的暗环，留 1.5 px 余量即可（石块 37 px 高） */
        const int32_t r = (int32_t)(o->vis_r + 3.0f);
        const int32_t x = ox + (int32_t)snapf(o->x);
        const int32_t y = oy + (int32_t)snapf(o->y);
        band_entity(&s_dirty_obs[i], true, x, y - r, y + r, 0);
    }

    for (int i = 0; i < PLANE_FX_MAX; i++) {
        const plane_particle_t *p = &s_game.fx[i];
        if (!p->active) {
            band_entity(&s_dirty_fx[i], false, 0, 0, 0, 0);
            continue;
        }
        const int32_t r = 8;
        const int32_t x = ox + (int32_t)snapf(p->x);
        const int32_t y = oy + (int32_t)snapf(p->y);
        /* 粒子减速后位置可能几帧不动，但亮度还在衰减，把它编进签名 */
        const uint32_t sig = (uint32_t)(p->life / p->life_max * 16.0f);
        band_entity(&s_dirty_fx[i], true, x, y - r, y + r, sig);
    }

    {
        /*
         * 22 而不是 20：机头 -14、尾焰尖端 +19（含 3 px 线宽和圆头），
         * 小数点后还有 ±1 px 的截断误差，留 3 px 余量刚好 45 行，
         * 仍然 < UI_FLUSH_LINES(48)，一条带一次写完。
         */
        const int32_t r = 22;
        const int32_t x = ox + (int32_t)snapf(s_game.x);
        const int32_t y = oy + (int32_t)snapf(s_game.y);
        const uint32_t sig = (uint32_t)(int32_t)(bank_q(s_game.bank_deg) * 2.0f);
        band_entity(&s_dirty_plane, true, x, y - r, y + r, sig);
    }

    for (int i = 0; i < s_band_n; i++) {
        lv_area_t a;
        a.x1 = ox;
        a.x2 = ox + PLANE_SCREEN_SIZE - 1;
        a.y1 = s_band_y1[i];
        a.y2 = s_band_y2[i];
        lv_obj_invalidate_area(s_canvas, &a);
    }
    return s_band_n;
}

/* -------------------------------------------------------------------------- */
/*  文字                                                                        */
/* -------------------------------------------------------------------------- */

/**
 * @brief 把一条"整页宽 × 纵向 y1..y2"的带标脏。
 *
 * 文字（分数、倒计时数字、提示）默认只刷自己那个几十像素的窄框。这块屏对
 * 窄窗口写入不可靠：字形会被写成半新半旧，看着就是"数字被扯动/失真"，而且
 * 它会一直留到下一次有东西刷到那块为止（飞机飞过顶部才顺带修好）。
 *
 * 所以在改文本之前，先把它的纵向范围按整页宽标一条带。LVGL 保存脏区时会把
 * "已经完全包含在已有脏区里"的窄框直接丢掉（lv_refr.c: lv_area_is_in 判重），
 * 于是最后只剩一次整页宽写入，和飞机、障碍走同一条路。
 *
 * 必须先标带、后改文本：反过来窄框先进了脏区列表，它会独立成一次窄写入。
 */
static void invalidate_band(int32_t y1, int32_t y2)
{
    lv_area_t c;
    lv_obj_get_coords(s_canvas, &c);
    lv_area_t a;
    a.x1 = c.x1;
    a.x2 = c.x2;
    a.y1 = y1;
    a.y2 = y2;
    lv_obj_invalidate_area(s_canvas, &a);
}

/** @brief 换文本：先按整页宽标带（上下各留 6 px 余量），再改文本 */
static void label_set_str(lv_obj_t *label, const char *text)
{
    lv_area_t before;
    lv_obj_get_coords(label, &before);
    invalidate_band(before.y1 - 6, before.y2 + 6);
    lv_label_set_text(label, text);
}

static void set_text_if_changed(lv_obj_t *label, char *cache, size_t cache_len,
                                const char *text)
{
    if (strcmp(cache, text) == 0) {
        return;
    }
    snprintf(cache, cache_len, "%s", text);
    label_set_str(label, text);
}

static void ui_sync(const plane_input_t *in)
{
    (void)in;

    /* 分数 */
    if (s_game.score != s_score_shown) {
        s_score_shown = s_game.score;
        char buf[12];
        snprintf(buf, sizeof(buf), "%lu", (unsigned long)s_score_shown);
        label_set_str(s_score, buf);
    }

    /* 结束面板 */
    const bool over = (s_game.state == PLANE_STATE_OVER);
    if (over && !s_panel_visible) {
        lv_label_set_text_fmt(s_panel_score, "得分 %lu", (unsigned long)s_game.score);
        lv_label_set_text_fmt(s_panel_best, "最高 %lu", (unsigned long)s_game.best);
        lv_obj_set_hidden(s_panel, false);
        s_panel_visible = true;
        if (s_game.best > s_best_saved) {
            s_best_saved = s_game.best;
            best_save(s_best_saved);
        }
    } else if (!over && s_panel_visible) {
        lv_obj_set_hidden(s_panel, true);
        s_panel_visible = false;
    }

    /* 校准 / 倒计时提示 */
    const char *hint = "";
    const char *big = "";
    const char *pitch = "";

    if (s_game.state == PLANE_STATE_CALIB) {
        if (s_game.cal_pose_bad) {
            hint = (s_live_pitch > PLANE_POSE_MAX_DEG) ? "把屏幕立起来一点"
                                                       : "屏幕上沿往外放一点";
        } else {
            hint = "保持不动，正在校准";
        }
        char buf[24];
        snprintf(buf, sizeof(buf), "pitch %d", (int)lroundf(s_live_pitch));
        pitch = buf;
        if (lv_tick_get() - s_last_pitch_ms >= PITCH_LABEL_MS) {
            s_last_pitch_ms = lv_tick_get();
            set_text_if_changed(s_pitch, s_pitch_shown, sizeof(s_pitch_shown), pitch);
        }
    } else if (s_game.state == PLANE_STATE_READY) {
        int sec = (int)((PLANE_READY_MS - s_game.state_ms + 999u) / 1000u);
        if (sec < 1) {
            sec = 1;
        }
        static const char *DIGITS[] = { "1", "2", "3" };
        big = DIGITS[(sec > 3 ? 3 : sec) - 1];
        if (!s_imu_present) {
            hint = "按住屏幕拖动飞机";
        }
    } else if (s_game.state == PLANE_STATE_RUN && !s_imu_present) {
        hint = "";
    }

    set_text_if_changed(s_hint, s_hint_shown, sizeof(s_hint_shown), hint);
    set_text_if_changed(s_big, s_big_shown, sizeof(s_big_shown), big);
    if (s_game.state != PLANE_STATE_CALIB && s_pitch_shown[0] != '\0') {
        set_text_if_changed(s_pitch, s_pitch_shown, sizeof(s_pitch_shown), "");
    }
}

/* -------------------------------------------------------------------------- */
/*  触摸                                                                        */
/* -------------------------------------------------------------------------- */

static void on_pressed(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (indev != NULL) {
        lv_point_t p;
        lv_indev_get_point(indev, &p);
        s_touch_x = p.x;
        s_touch_y = p.y;
    }
    s_touch_down = true;
    s_touch_ms = lv_tick_get();
}

static void on_released(lv_event_t *e)
{
    (void)e;
    if (s_touch_down && lv_tick_elaps(s_touch_ms) <= TAP_MAX_MS) {
        s_tap = true;
    }
    s_touch_down = false;
}

/* -------------------------------------------------------------------------- */
/*  主循环                                                                      */
/* -------------------------------------------------------------------------- */

static void tick_cb(lv_timer_t *timer)
{
    (void)timer;

    const int64_t now = esp_timer_get_time();
    const float dt = (float)((now - s_last_us) * 1e-6);
    s_last_us = now;

    plane_input_t in = {0};
    plane_imu_sample_t smp;
    if (s_imu_present && plane_imu_read(&smp)) {
        in.imu_ok = smp.valid;
        in.roll = smp.roll;
        in.pitch = smp.pitch;
        if (smp.valid) {
            s_live_pitch = smp.pitch;
        }
    }
    in.touching = s_touch_down;
    in.touch_x = s_touch_x;
    in.touch_y = s_touch_y;
    in.tap = s_tap;
    s_tap = false;

    plane_game_tick(&s_game, &in, dt);

    /*
     * 状态切换时整屏重画一次。
     *
     * 校准页的"保持不动"/"pitch 42"两块文字每 200~700 ms 只刷自己那一小块，
     * 飞机正好停在它们下面：被它们盖住的那几行会跟着重画，但整屏从来没有
     * 一次"从头画一遍"的机会。读秒阶段又是一帧都不刷（飞机静止、带全跳过），
     * 于是一旦哪次局部重画留下半截旧像素，就会一路留到开局 —— 这就是
     * "读秒时飞机总是变形"的来源。一次整屏刷约 20 ms，一局只发生 3 次。
     */
    if (s_game.state != s_last_state) {
        s_last_state = s_game.state;
        lv_obj_invalidate(s_canvas);
    }

    ui_sync(&in);
    const int dirty = ui_invalidate();

#if PLANE_DEBUG_STATS
    /* 每秒一行：fps 掉到 40 以下、或 dt_max 出现几十毫秒，就是卡顿/抽搐的根源 */
    s_dbg_frames++;
    s_dbg_dirty += (uint32_t)dirty;
    const uint32_t dt_us = (uint32_t)(dt * 1e6f);
    if (dt_us > s_dbg_max_us) {
        s_dbg_max_us = dt_us;
    }
    const uint32_t now_ms = (uint32_t)(now / 1000);
    if (s_dbg_next_ms == 0) {
        s_dbg_next_ms = now_ms + 1000;
    } else if (now_ms >= s_dbg_next_ms) {
        ESP_LOGI(TAG, "fps=%lu dt_max=%.1fms bands/frame=%.1f",
                 (unsigned long)s_dbg_frames, s_dbg_max_us / 1000.0f,
                 (float)s_dbg_dirty / (float)(s_dbg_frames ? s_dbg_frames : 1));
        s_dbg_frames = 0;
        s_dbg_dirty = 0;
        s_dbg_max_us = 0;
        s_dbg_next_ms = now_ms + 1000;
    }
#endif
}

/* -------------------------------------------------------------------------- */

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                            uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    return l;
}

esp_err_t plane_ui_start(bool imu_present)
{
    s_imu_present = imu_present;

    const uint32_t best = best_load();
    plane_game_init(&s_game, best, imu_present);
    s_best_saved = best;
    s_score_shown = 0xFFFFFFFFu;
    s_hint_shown[0] = '\0';
    s_pitch_shown[0] = '\0';
    s_big_shown[0] = '\0';
    s_panel_visible = false;
    memset(s_dirty_obs, 0, sizeof(s_dirty_obs));
    memset(s_dirty_fx, 0, sizeof(s_dirty_fx));
    memset(&s_dirty_plane, 0, sizeof(s_dirty_plane));

    lv_obj_t *scr = lv_screen_active();

    /* 1) 分数在最底层：实体画在它上面，障碍经过顶部时不会看不见 */
    s_score = make_label(scr, "0", &lv_font_montserrat_28, COL_TEXT);
    lv_obj_align(s_score, LV_ALIGN_TOP_MID, 0, 4);

    /* 2) 自绘层 */
    s_canvas = lv_obj_create(scr);
    lv_obj_set_size(s_canvas, PLANE_SCREEN_SIZE, PLANE_SCREEN_SIZE);
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_obj_set_style_bg_opa(s_canvas, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_canvas, 0, 0);
    lv_obj_set_style_radius(s_canvas, 0, 0);
    lv_obj_set_style_pad_all(s_canvas, 0, 0);
    lv_obj_set_scrollable(s_canvas, false);
    lv_obj_set_clickable(s_canvas, false);
    lv_obj_add_event_cb(s_canvas, canvas_draw_cb, LV_EVENT_DRAW_MAIN, NULL);

    /* 3) 提示与倒计时 */
    s_hint = make_label(scr, "", cjk_font_or(16, &lv_font_montserrat_16), COL_HINT);
    lv_obj_align(s_hint, LV_ALIGN_CENTER, 0, -12);

    s_pitch = make_label(scr, "", &lv_font_montserrat_20, COL_TEXT_DIM);
    lv_obj_align(s_pitch, LV_ALIGN_CENTER, 0, 18);

    s_big = make_label(scr, "", &lv_font_montserrat_28, COL_ACCENT);
    lv_obj_align(s_big, LV_ALIGN_CENTER, 0, -52);

    /* 4) 结束面板 */
    s_panel = lv_obj_create(scr);
    lv_obj_set_size(s_panel, 240, LV_SIZE_CONTENT);
    lv_obj_align(s_panel, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_panel, lv_color_hex(COL_PANEL_BG), 0);
    lv_obj_set_style_bg_opa(s_panel, LV_OPA_90, 0);
    lv_obj_set_style_border_color(s_panel, lv_color_hex(COL_PANEL_EDGE), 0);
    lv_obj_set_style_border_width(s_panel, 1, 0);
    lv_obj_set_style_radius(s_panel, 26, 0);
    lv_obj_set_style_pad_all(s_panel, 20, 0);
    lv_obj_set_style_pad_row(s_panel, 10, 0);
    lv_obj_set_flex_flow(s_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_panel, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(s_panel, false);
    lv_obj_set_clickable(s_panel, false);

    s_panel_score = make_label(s_panel, "得分 0", cjk_font_or(20, &lv_font_montserrat_20), 0xFFE59A);
    s_panel_best = make_label(s_panel, "最高 0", cjk_font_or(16, &lv_font_montserrat_16), COL_TEXT_DIM);
    make_label(s_panel, "点击屏幕重开", cjk_font_or(16, &lv_font_montserrat_16), COL_ACCENT);
    make_label(s_panel, "长按 BOOT 返回", cjk_font_or(14, &lv_font_montserrat_14), 0x6C7A94);
    lv_obj_set_hidden(s_panel, true);

    /* 5) 触摸层：盖在最上面，保证倒计时/结束面板上按下也能收到 */
    lv_obj_t *input = lv_obj_create(scr);
    lv_obj_set_size(input, PLANE_SCREEN_SIZE, PLANE_SCREEN_SIZE);
    lv_obj_set_pos(input, 0, 0);
    lv_obj_set_style_bg_opa(input, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(input, 0, 0);
    lv_obj_set_style_radius(input, 0, 0);
    lv_obj_set_style_pad_all(input, 0, 0);
    lv_obj_set_scrollable(input, false);
    lv_obj_set_clickable(input, true);
    lv_obj_add_event_cb(input, on_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(input, on_released, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(input, on_released, LV_EVENT_PRESS_LOST, NULL);

    s_last_us = esp_timer_get_time();
    s_last_pitch_ms = lv_tick_get();
    s_timer = lv_timer_create(tick_cb, PLANE_TICK_MS, NULL);
    if (s_timer == NULL) {
        ESP_LOGE(TAG, "create tick timer failed");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "UI ready: imu=%d best=%lu", (int)imu_present, (unsigned long)best);
    return ESP_OK;
}
