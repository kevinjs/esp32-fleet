/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "loading_ring.h"

#include <stdbool.h>
#include <stdint.h>

#define RING_PERMILLE        1000
#define RING_TICK_DEFAULT    60
#define RING_FRAME_MS        16      /* 平滑插值帧率，60 fps 左右 */
#define RING_STEP_MAX        28      /* 每帧最多推进的千分数（整圈 >= 0.6 s） */

/* 进度到多少才算"圈真的画完了"：DONE 状态也要等 shown 到位才换成对勾。
 * 995 与 selector 判圆环闭合的阈值一致，两边不会出现"已经重启但图标还没变"。 */
#define RING_DONE_ICON_AT    995

/* 短棒亮度分级：刚被弧头扫过的最亮，往后再衰减两档，形成拖尾 */
#define TICK_OPA_IDLE        LV_OPA_30
#define TICK_OPA_OLD         LV_OPA_50
#define TICK_OPA_RECENT      LV_OPA_80
#define TICK_OPA_HEAD        LV_OPA_COVER

typedef struct {
    loading_ring_cfg_t cfg;
    lv_obj_t   *obj;
    lv_obj_t   *icon;       /* 圆心图标 label */
    lv_timer_t *timer;
    int32_t     target;     /* 目标进度，0..1000 */
    int32_t     shown;      /* 当前显示进度，0..1000（插值后） */
    uint8_t     state;      /* loading_ring_state_t */

    /* 圆心图标的上次状态：每帧都 set_text/set_style 会不停重建文本，先比再改 */
    const char *icon_text;
    uint32_t    icon_rgb;
    uint8_t     icon_opa;
    bool        icon_painted;
} loading_ring_t;

static void ring_draw_cb(lv_event_t *e);
static void ring_delete_cb(lv_event_t *e);
static void ring_frame_cb(lv_timer_t *timer);
static void ring_update_center(loading_ring_t *ring);

/* LVGL 的三角函数按度取角，返回 sin/cos * LV_TRIGO_SIN_MAX */
static int32_t polar_x(int32_t cx, int32_t radius, int32_t angle_deg)
{
    return cx + (radius * lv_trigo_cos((int16_t)angle_deg)) / LV_TRIGO_SIN_MAX;
}

static int32_t polar_y(int32_t cy, int32_t radius, int32_t angle_deg)
{
    return cy + (radius * lv_trigo_sin((int16_t)angle_deg)) / LV_TRIGO_SIN_MAX;
}

/* LVGL 的弧渲染器会把负角度直接夹成 0（3 点方向），且把 >=360 的角夹成 359，
 * 所以所有角度都必须自己归一化到 [0, 360)，跨过 3 点（0/360 度）时拆成两段画。 */
#define RING_START_DEG  270     /* 12 点方向 */

static void draw_arc(lv_layer_t *layer, int32_t cx, int32_t cy, int32_t radius, int32_t width,
                     lv_color_t color, lv_opa_t opa, int32_t start_deg, int32_t end_deg, bool rounded)
{
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.center.x = cx;
    arc.center.y = cy;
    arc.radius = (uint16_t)radius;
    arc.width = width;
    arc.color = color;
    arc.opa = opa;
    arc.rounded = rounded ? 1 : 0;
    arc.start_angle = (lv_value_precise_t)start_deg;
    arc.end_angle = (lv_value_precise_t)end_deg;
    lv_draw_arc(layer, &arc);
}

/**
 * @brief 按当前进度取阶段色
 *
 * phase[] 是沿 0..1000 均分的色标，进度落在哪一段就在那一段里线性插值，
 * 这样"准备 → 写入 → 收尾"的换色是连续的，不会在某个百分比上突然跳变。
 */
static lv_color_t phase_color(const loading_ring_t *ring, int32_t permille)
{
    const uint8_t n = ring->cfg.phase_count;
    if (n == 0) {
        return ring->cfg.accent;
    }
    if (n == 1 || permille >= RING_PERMILLE) {
        return ring->cfg.phase[n - 1];
    }
    if (permille <= 0) {
        return ring->cfg.phase[0];
    }

    const int32_t scaled = permille * (int32_t)(n - 1);
    int32_t idx = scaled / RING_PERMILLE;      /* 落在线段 [idx, idx+1] 上 */
    int32_t frac = scaled % RING_PERMILLE;
    if (idx >= (int32_t)n - 1) {
        idx = (int32_t)n - 2;
        frac = RING_PERMILLE;
    }
    /* lv_color_mix：255 = 全取第一色 */
    return lv_color_mix(ring->cfg.phase[idx + 1], ring->cfg.phase[idx],
                        (uint8_t)((frac * 255) / RING_PERMILLE));
}

/**
 * @brief 当前该用的主色
 *
 * 只有失败才立刻切红（要让人马上看见）。DONE 不直接跳 accent：
 * 弧色始终跟 shown 走，这样"缓存命中"这种秒完成的安装也能把
 * 紫→青→绿完整走一遍，到 100% 时自然落在 phase[] 的最后一色上
 * （调用方把它设成和 accent 相同，最后不会闪一下）。
 */
static lv_color_t ring_accent(const loading_ring_t *ring)
{
    if (ring->state == (uint8_t)LOADING_RING_ERROR) {
        return ring->cfg.error;
    }
    return phase_color(ring, ring->shown);
}

/** @brief 刷新圆心图标：符号随状态换，颜色跟当前阶段色 */
static void ring_update_center(loading_ring_t *ring)
{
    if (ring->icon == NULL) {
        return;
    }

    /* DONE 也只是"该收尾了"，圈没扫完就还是安装中的样子：
     * 下箭头 + 阶段色，等进度真正到位（跟 selector 判闭合的阈值一致）才变对勾。
     * 否则缓存命中时会出现"0% 的弧配一个大绿勾"这种自相矛盾的画面。 */
    const bool finished = (ring->state == (uint8_t)LOADING_RING_DONE) &&
                          ring->shown >= RING_DONE_ICON_AT;

    const char *text;
    lv_opa_t opa = LV_OPA_80;    /* 安装中压暗一点，别跟进度弧抢注意力 */
    if (ring->state == (uint8_t)LOADING_RING_ERROR) {
        text = LV_SYMBOL_WARNING;
        opa = LV_OPA_COVER;
    }
    else if (finished) {
        text = LV_SYMBOL_OK;
        opa = LV_OPA_COVER;
    }
    else {
        text = ring->cfg.center_symbol;
    }
    if (text == NULL) {
        text = "";
    }

    const lv_color_t color = ring_accent(ring);
    const uint32_t rgb = ((uint32_t)color.red << 16) | ((uint32_t)color.green << 8) | color.blue;

    if (ring->icon_text != text) {
        ring->icon_text = text;
        lv_label_set_text(ring->icon, text);
    }
    if (!ring->icon_painted || ring->icon_rgb != rgb || ring->icon_opa != (uint8_t)opa) {
        ring->icon_rgb = rgb;
        ring->icon_opa = (uint8_t)opa;
        ring->icon_painted = true;
        lv_obj_set_style_text_color(ring->icon, color, 0);
        lv_obj_set_style_text_opa(ring->icon, opa, 0);
    }
}

static void ring_draw_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target_obj(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    loading_ring_t *ring = lv_obj_get_user_data(obj);
    if (ring == NULL) {
        return;
    }

    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    const int32_t cx = (area.x1 + area.x2) / 2;
    const int32_t cy = (area.y1 + area.y2) / 2;
    const int32_t side = LV_MIN(lv_area_get_width(&area), lv_area_get_height(&area));
    const int32_t radius = side / 2 - 6;

    /*
     * "完成态"的视觉（加粗、短棒全亮）一律等进度真正走到头再上：
     * 缓存命中时状态一进来就是 DONE，但弧还在从 0 往外扫，
     * 这时候如果整圈短棒先亮起来、线也加粗，画面就自相矛盾了。
     */
    const bool finished = (ring->state == LOADING_RING_DONE) && (ring->shown >= RING_DONE_ICON_AT);
    /* 主色跟着阶段走：进度弧、已点亮短棒、圆心图标共用同一个色 */
    const lv_color_t accent = ring_accent(ring);
    const int32_t thickness = LV_MAX(4, side / 56) + (finished ? 2 : 0);

    /* ---- 底圈：一整圈暗轨道（start + 360 == end，渲染器会走"整圆"快路径） ---- */
    draw_arc(layer, cx, cy, radius, thickness, ring->cfg.track, LV_OPA_50, 0, 360, false);

    /* ---- 进度弧：12 点起顺时针，跨过 3 点时拆两段 ---- */
    const int32_t sweep = (ring->shown * 360) / RING_PERMILLE;
    if (sweep > 0) {
        if (sweep >= 360) {
            draw_arc(layer, cx, cy, radius, thickness, accent, LV_OPA_COVER, 0, 360, false);
        }
        else if (sweep <= 89) {
            /* 整段都在 (12 点 → 3 点] 里，头部圆角 */
            draw_arc(layer, cx, cy, radius, thickness, accent, LV_OPA_COVER,
                     RING_START_DEG, RING_START_DEG + sweep, true);
        }
        else {
            /* 跨过 3 点要拆两段（渲染器把 360 夹成 359）。两段都用圆头：
             * 各端的圆帽会向接缝两侧各探出半个线宽（≈1 度），正好把 1 度的缝盖住，
             * 且圆帽只沿切线方向外扩、不会凸出圆环外缘。 */
            draw_arc(layer, cx, cy, radius, thickness, accent, LV_OPA_COVER, RING_START_DEG, 359, true);
            draw_arc(layer, cx, cy, radius, thickness, accent, LV_OPA_COVER, 0, sweep - 90, true);
        }
    }

    /* ---- 圆周短棒：内侧朝外的一圈刻线，越过进度即点亮 ---- */
    const int32_t count = ring->cfg.tick_count > 0 ? ring->cfg.tick_count : RING_TICK_DEFAULT;
    const int32_t r_out_base = radius - thickness - 5;
    const int32_t r_in = r_out_base - LV_MAX(10, side / 18);
    const int32_t step_deg = 360 / count;       /* 弧头判定窗口 = 一根短棒的角距 */

    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.color = accent;
    line.round_start = 1;
    line.round_end = 1;

    for (int32_t i = 0; i < count; i++) {
        const int32_t tick_pos = (i * 360) / count;     /* 相对 12 点的角度 */
        const int32_t screen_deg = tick_pos - 90;       /* LVGL 里 0 度在 3 点方向 */
        const bool lit = (tick_pos <= sweep);
        const int32_t age = sweep - tick_pos;
        const bool head = lit && (age <= step_deg);

        /* 完成态：整圈短棒一起亮，给一个"齐了"的视觉停顿 */
        line.opa = finished ? TICK_OPA_HEAD
                  : !lit ? TICK_OPA_IDLE
                  : head ? TICK_OPA_HEAD
                  : (age < 30 ? TICK_OPA_RECENT : TICK_OPA_OLD);
        line.width = head ? 4 : 2;

        const int32_t r_out = r_out_base + (head ? 3 : 0);
        line.p1.x = polar_x(cx, r_in, screen_deg);
        line.p1.y = polar_y(cy, r_in, screen_deg);
        line.p2.x = polar_x(cx, r_out, screen_deg);
        line.p2.y = polar_y(cy, r_out, screen_deg);
        lv_draw_line(layer, &line);
    }
}

static void ring_frame_cb(lv_timer_t *timer)
{
    loading_ring_t *ring = lv_timer_get_user_data(timer);
    if (ring == NULL || ring->obj == NULL) {
        return;
    }

    if (ring->shown == ring->target) {
        lv_timer_pause(timer);
        return;
    }

    const int32_t diff = ring->target - ring->shown;
    /* 速度上限：每帧最多 28‰（约 10 度），整圈至少 0.6 s ——
     * 缓存命中这类"瞬间 100%"的安装也必须把圆周完整走一遍，不能一格跳到头。 */
    int32_t step = diff / 2;
    if (step > RING_STEP_MAX) {
        step = RING_STEP_MAX;
    }
    if (step < -RING_STEP_MAX) {
        step = -RING_STEP_MAX;
    }
    if (step == 0) {
        step = (diff > 0) ? 1 : -1;
    }
    ring->shown += step;
    if ((diff > 0 && ring->shown > ring->target) || (diff < 0 && ring->shown < ring->target)) {
        ring->shown = ring->target;
    }
    /* 阶段色是 shown 的函数，圆心图标要跟着一起换 */
    ring_update_center(ring);
    lv_obj_invalidate(ring->obj);
}

static void ring_delete_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target_obj(e);
    loading_ring_t *ring = lv_obj_get_user_data(obj);
    if (ring == NULL) {
        return;
    }
    if (ring->timer != NULL) {
        lv_timer_delete(ring->timer);
        ring->timer = NULL;
    }
    lv_free(ring);
    lv_obj_set_user_data(obj, NULL);
}

lv_obj_t *loading_ring_create(lv_obj_t *parent, const loading_ring_cfg_t *cfg)
{
    const int32_t side = (cfg != NULL && cfg->diameter > 0) ? cfg->diameter : 320;

    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, side, side);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE);

    loading_ring_t *ring = lv_malloc_zeroed(sizeof(*ring));
    if (ring == NULL) {
        return obj;
    }
    if (cfg != NULL) {
        ring->cfg = *cfg;
    }
    else {
        ring->cfg.diameter = side;
        ring->cfg.tick_count = RING_TICK_DEFAULT;
        ring->cfg.accent = lv_color_hex(0x35D07F);
        ring->cfg.track = lv_color_hex(0x232333);
        ring->cfg.error = lv_color_hex(0xE74C3C);
    }
    ring->cfg.diameter = side;
    ring->obj = obj;

    /* 圆心图标：用 label 摆中心，LVGL 自己算对齐，比在 draw 回调里手算文字尺寸省事 */
    ring->icon = lv_label_create(obj);
    lv_obj_clear_flag(ring->icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_text_font(ring->icon,
                               ring->cfg.center_font != NULL ? ring->cfg.center_font : LV_FONT_DEFAULT, 0);
    lv_obj_center(ring->icon);

    ring->timer = lv_timer_create(ring_frame_cb, RING_FRAME_MS, ring);
    if (ring->timer != NULL) {
        lv_timer_pause(ring->timer);
    }
    ring_update_center(ring);

    lv_obj_set_user_data(obj, ring);
    lv_obj_add_event_cb(obj, ring_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_event_cb(obj, ring_delete_cb, LV_EVENT_DELETE, NULL);
    return obj;
}

void loading_ring_set_progress(lv_obj_t *ring_obj, int percent)
{
    if (ring_obj == NULL) {
        return;
    }
    loading_ring_t *ring = lv_obj_get_user_data(ring_obj);
    if (ring == NULL) {
        return;
    }

    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }
    ring->target = percent * (RING_PERMILLE / 100);
    if (ring->timer != NULL && ring->shown != ring->target) {
        lv_timer_resume(ring->timer);
    }
    ring_update_center(ring);
    lv_obj_invalidate(ring_obj);
}

void loading_ring_set_state(lv_obj_t *ring_obj, loading_ring_state_t state)
{
    if (ring_obj == NULL) {
        return;
    }
    loading_ring_t *ring = lv_obj_get_user_data(ring_obj);
    if (ring == NULL) {
        return;
    }
    if (ring->state == (uint8_t)state) {
        return;
    }
    ring->state = (uint8_t)state;
    ring_update_center(ring);
    lv_obj_invalidate(ring_obj);
}

int loading_ring_get_progress(lv_obj_t *ring_obj)
{
    if (ring_obj == NULL) {
        return 0;
    }
    loading_ring_t *ring = lv_obj_get_user_data(ring_obj);
    if (ring == NULL) {
        return 0;
    }
    return (int)ring->shown;
}
