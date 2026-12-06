/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * volume_overlay.c —— 顶部下拉音量卡片
 *
 * 设计取舍：
 *   - 卡片贴在顶部（圆屏上方 24 px），不是全屏遮罩：圆屏边缘是弧的，
 *     整块半透明遮罩会把画面切得很难看，"从顶部下来一张卡片"更像控制中心；
 *   - 手势只在顶部 110 px 内认，避免和 music 的播放键、game 的其它交互抢；
 *   - 滑块是自绘的（lv_draw_rect + 触摸坐标换算），不依赖 LV_USE_SLIDER：
 *     music / game 的 sdkconfig 都没开这个控件，为了一个滑块去翻配置不划算，
 *     和 selector 的圆环自绘是同一套思路；
 *   - 滑块变化 60 ms 节流再投递命令：播放任务的命令队列只有几条深度，
 *     不节流会丢命令（听感是音量不跟手）；松手时补发一次保证终值准确。
 */
#include "volume_overlay.h"

#include "app_settings.h"
#include "music_player.h"

#include "esp_log.h"

#define CARD_W          320
#define CARD_H          132
#define CARD_TOP_Y      24
#define HIDE_OFFSET     (CARD_H + 60)

#define SLIDER_W        168
#define SLIDER_H        44      /* 触摸热区高度，轨道只画中间 10 px */
#define TRACK_H         10
#define KNOB_D          20

#define TOP_HOT_ZONE    110     /* 顶部这么多像素内按下才认下拉手势 */
#define SWIPE_TRIGGER   30      /* 下拖多少像素触发 */
#define AUTO_HIDE_MS    3000    /* 无操作多久自动收起 */
#define SHOW_GUARD_MS   600     /* 刚滑出来的这段时间内，松手产生的 CLICKED 不算"点外面" */
#define SEND_MIN_MS     60
#define ANIM_MS         180

#define COL_BG          0x000000
#define COL_TRACK       0x2A2A32
#define COL_INDICATOR   0xF2F2F7
#define COL_TEXT        0xF5F5FA

static const char *TAG = "vol.ovl";

static lv_obj_t *s_card = NULL;
static lv_obj_t *s_icon = NULL;
static lv_obj_t *s_slider = NULL;
static lv_obj_t *s_value = NULL;
static lv_timer_t *s_hide_timer = NULL;

static bool      s_open = false;
static int       s_volume = 0;
static lv_point_t s_press_pt;
static uint32_t  s_last_send_tick = 0;
static uint32_t  s_shown_tick = 0;
static int       s_last_sent = -1;

/* -------------------------------------------------------------------------- */
/*  自绘滑块                                                                   */
/* -------------------------------------------------------------------------- */

static void slider_draw_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_DRAW_MAIN) {
        return;
    }
    lv_layer_t *layer = lv_event_get_layer(event);
    lv_obj_t *obj = lv_event_get_target_obj(event);

    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    const int32_t w = lv_area_get_width(&coords);
    const int32_t h = lv_area_get_height(&coords);
    const int32_t track_y = coords.y1 + (h - TRACK_H) / 2;
    const int32_t x0 = coords.x1;
    const int32_t x1 = x0 + w - 1;

    lv_draw_rect_dsc_t dsc;
    lv_area_t area;

    /* 底轨 */
    lv_draw_rect_dsc_init(&dsc);
    dsc.radius = TRACK_H / 2;
    dsc.bg_opa = LV_OPA_COVER;
    dsc.bg_color = lv_color_hex(COL_TRACK);
    lv_area_set(&area, x0, track_y, x1, track_y + TRACK_H - 1);
    lv_draw_rect(layer, &dsc, &area);

    /* 已选部分：端点按 knob 半径内缩，视觉上 knob 不会把轨道戳出圆角 */
    const int32_t knob_x = x0 + KNOB_D / 2 + (w - KNOB_D) * s_volume / 100;
    if (s_volume > 0) {
        dsc.bg_color = lv_color_hex(COL_INDICATOR);
        lv_area_set(&area, x0, track_y, knob_x, track_y + TRACK_H - 1);
        lv_draw_rect(layer, &dsc, &area);
    }

    /* 圆球 */
    lv_draw_rect_dsc_init(&dsc);
    dsc.radius = LV_RADIUS_CIRCLE;
    dsc.bg_opa = LV_OPA_COVER;
    dsc.bg_color = lv_color_hex(COL_INDICATOR);
    const int32_t cy = coords.y1 + h / 2;
    lv_area_set(&area, knob_x - KNOB_D / 2, cy - KNOB_D / 2,
                knob_x + KNOB_D / 2 - 1, cy + KNOB_D / 2 - 1);
    lv_draw_rect(layer, &dsc, &area);
}

static void send_volume(int volume, bool force);
static void restart_auto_hide(void);

static void update_indicator(void)
{
    if (s_icon != NULL) {
        const char *symbol = (s_volume == 0) ? LV_SYMBOL_MUTE
                             : (s_volume < 45) ? LV_SYMBOL_VOLUME_MID
                                               : LV_SYMBOL_VOLUME_MAX;
        lv_label_set_text(s_icon, symbol);
    }
    if (s_value != NULL) {
        lv_label_set_text_fmt(s_value, "%d", s_volume);
    }
    if (s_slider != NULL) {
        lv_obj_invalidate(s_slider);
    }
}

/** @brief 把触摸点换算成 0..100，超出范围就夹住 */
static void slider_set_from_point(lv_obj_t *obj, lv_point_t point, bool force_send)
{
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    const int32_t w = lv_area_get_width(&coords);
    if (w <= KNOB_D) {
        return;
    }
    int32_t x = point.x - coords.x1 - KNOB_D / 2;
    if (x < 0) {
        x = 0;
    }
    const int32_t span = w - KNOB_D;
    if (x > span) {
        x = span;
    }
    const int volume = (int)((x * 100 + span / 2) / span);
    if (volume == s_volume && !force_send) {
        return;
    }
    s_volume = volume;
    update_indicator();
    send_volume(volume, force_send);
    restart_auto_hide();
}

static void slider_press_cb(lv_event_t *event)
{
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) {
        return;
    }
    lv_point_t point;
    lv_indev_get_point(indev, &point);
    slider_set_from_point(lv_event_get_target_obj(event), point, false);
}

static void slider_released_cb(lv_event_t *event)
{
    /* 拖动快的时候中间几档会被 60 ms 节流丢掉，松手补发一次终值 */
    send_volume(s_volume, true);
    restart_auto_hide();
    LV_UNUSED(event);
}

/* -------------------------------------------------------------------------- */
/*  动画 / 自动收起                                                            */
/* -------------------------------------------------------------------------- */

static void anim_translate_y(void *obj, int32_t value)
{
    lv_obj_set_style_translate_y((lv_obj_t *)obj, value, 0);
}

static void animate_to(int32_t from, int32_t to, lv_anim_completed_cb_t done_cb)
{
    /* 同一属性上只留一个动画：快速 show/hide 时旧动画还在改 translate_y，
       会和新的打架（表现为卡片卡在半路或者闪一下） */
    lv_anim_delete(s_card, anim_translate_y);

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, s_card);
    lv_anim_set_exec_cb(&anim, anim_translate_y);
    lv_anim_set_values(&anim, from, to);
    lv_anim_set_time(&anim, ANIM_MS);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    if (done_cb != NULL) {
        lv_anim_set_completed_cb(&anim, done_cb);
    }
    lv_anim_start(&anim);
}

static void hide_anim_done(lv_anim_t *anim)
{
    LV_UNUSED(anim);
    if (s_card != NULL && !s_open) {
        lv_obj_add_flag(s_card, LV_OBJ_FLAG_HIDDEN);
    }
}

static void auto_hide_cb(lv_timer_t *timer)
{
    /*
     * 这里必须是"暂停"而不是 repeat_count(1)：
     * lv_timer_set_repeat_count(t, 1) 在计时器跑完一次后会让 LVGL 直接删除它，
     * 我们的 s_hide_timer 就变成悬空指针，下一次 lv_timer_reset() 写野指针 → 崩。
     * 计时器永久保留，靠 reset/resume/pause 控制生命周期。
     */
    lv_timer_pause(timer);
    volume_overlay_hide();
}

static void restart_auto_hide(void)
{
    if (s_hide_timer == NULL) {
        return;
    }
    lv_timer_reset(s_hide_timer);
    lv_timer_resume(s_hide_timer);
}

/* -------------------------------------------------------------------------- */
/*  音量下发                                                                   */
/* -------------------------------------------------------------------------- */

/** @brief 把音量送给播放器，节流 60 ms；force = 松手时的补发 */
static void send_volume(int volume, bool force)
{
    const uint32_t now = lv_tick_get();
    if (!force && s_last_sent == volume) {
        return;
    }
    if (!force && (now - s_last_send_tick) < SEND_MIN_MS) {
        return;
    }
    s_last_send_tick = now;
    s_last_sent = volume;
    (void)music_player_set_volume(volume);
}

/* -------------------------------------------------------------------------- */
/*  顶部下拉手势                                                               */
/* -------------------------------------------------------------------------- */

static void parent_pressed_cb(lv_event_t *event)
{
    lv_indev_t *indev = lv_indev_active();
    if (indev != NULL) {
        lv_indev_get_point(indev, &s_press_pt);
    }
    LV_UNUSED(event);
}

static void parent_pressing_cb(lv_event_t *event)
{
    LV_UNUSED(event);
    if (s_open || s_press_pt.y > TOP_HOT_ZONE) {
        return;     /* 只有从圆屏顶部往下拉才认 */
    }
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) {
        return;
    }
    lv_point_t now;
    lv_indev_get_point(indev, &now);
    if (now.y - s_press_pt.y >= SWIPE_TRIGGER) {
        volume_overlay_show();
    }
}

static void parent_clicked_cb(lv_event_t *event)
{
    LV_UNUSED(event);
    if (!s_open || s_card == NULL) {
        return;
    }
    /* 刚滑出来那一下的松手也会冒一个 CLICKED，不能当成"点卡片外收起" */
    if (lv_tick_get() - s_shown_tick < SHOW_GUARD_MS) {
        return;
    }
    /* 点在卡片内部（含滑块）不算收起 */
    lv_indev_t *indev = lv_indev_active();
    if (indev != NULL) {
        lv_point_t point;
        lv_area_t area;
        lv_indev_get_point(indev, &point);
        lv_obj_get_coords(s_card, &area);
        if (point.x >= area.x1 && point.x <= area.x2 &&
                point.y >= area.y1 && point.y <= area.y2) {
            return;
        }
    }
    volume_overlay_hide();
}

/* -------------------------------------------------------------------------- */
/*  对外接口                                                                   */
/* -------------------------------------------------------------------------- */

void volume_overlay_show(void)
{
    if (s_card == NULL || s_open) {
        return;
    }
    s_open = true;
    s_shown_tick = lv_tick_get();
    lv_obj_remove_flag(s_card, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_card);
    animate_to(-HIDE_OFFSET, 0, NULL);
    restart_auto_hide();

    /* 每次展开都以 NVS 里的值为准：可能在 selector 设置页刚改过 */
    s_volume = app_settings_get_speaker_volume();
    update_indicator();
    ESP_LOGD(TAG, "show (volume %d)", s_volume);
}

void volume_overlay_hide(void)
{
    if (s_card == NULL || !s_open) {
        return;
    }
    s_open = false;
    if (s_hide_timer != NULL) {
        lv_timer_pause(s_hide_timer);
    }
    animate_to(0, -HIDE_OFFSET, hide_anim_done);
}

bool volume_overlay_is_open(void)
{
    return s_open;
}

void volume_overlay_init(lv_obj_t *parent)
{
    if (parent == NULL) {
        parent = lv_screen_active();
    }
    if (parent == NULL) {
        return;
    }

    if (s_card != NULL) {
        lv_obj_delete(s_card);
        s_card = NULL;
    }
    if (s_hide_timer != NULL) {
        lv_timer_delete(s_hide_timer);
        s_hide_timer = NULL;
    }
    s_open = false;
    s_last_sent = -1;
    s_volume = app_settings_get_speaker_volume();

    /* ---- 卡片 ---- */
    s_card = lv_obj_create(parent);
    lv_obj_remove_style_all(s_card);
    lv_obj_set_size(s_card, CARD_W, CARD_H);
    lv_obj_align(s_card, LV_ALIGN_TOP_MID, 0, CARD_TOP_Y);
    lv_obj_set_style_radius(s_card, 28, 0);
    lv_obj_set_style_bg_color(s_card, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_card, LV_OPA_80, 0);
    lv_obj_set_style_pad_all(s_card, 0, 0);
    lv_obj_set_style_border_width(s_card, 0, 0);
    lv_obj_clear_flag(s_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_translate_y(s_card, -HIDE_OFFSET, 0);
    lv_obj_add_flag(s_card, LV_OBJ_FLAG_HIDDEN);

    /* ---- 喇叭图标 ---- */
    s_icon = lv_label_create(s_card);
    /* 20 号是 music / game 两边配置里都启用的字号，别再往上挑，否则一边编不过 */
    lv_obj_set_style_text_font(s_icon, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_icon, lv_color_hex(COL_TEXT), 0);
    lv_obj_align(s_icon, LV_ALIGN_LEFT_MID, 26, 0);
    lv_label_set_text(s_icon, LV_SYMBOL_VOLUME_MID);

    /* ---- 滑块（自绘 + 触摸热区） ---- */
    s_slider = lv_obj_create(s_card);
    lv_obj_remove_style_all(s_slider);
    lv_obj_set_size(s_slider, SLIDER_W, SLIDER_H);
    lv_obj_align(s_slider, LV_ALIGN_CENTER, 16, 0);
    lv_obj_clear_flag(s_slider, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_slider, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_slider, slider_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_event_cb(s_slider, slider_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_slider, slider_press_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_slider, slider_released_cb, LV_EVENT_RELEASED, NULL);

    /* ---- 百分比 ---- */
    s_value = lv_label_create(s_card);
    lv_obj_set_style_text_font(s_value, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_value, lv_color_hex(COL_TEXT), 0);
    lv_obj_align(s_value, LV_ALIGN_RIGHT_MID, -22, 0);

    /* ---- 自动收起 ---- */
    /* 不设 repeat_count：默认 -1（无限），生命周期完全由 pause/resume 管。
       设成 1 会让 LVGL 用完一次就删计时器，句柄悬空后一 reset 就崩 */
    s_hide_timer = lv_timer_create(auto_hide_cb, AUTO_HIDE_MS, NULL);
    lv_timer_pause(s_hide_timer);

    /* ---- 顶部下拉手势 ---- */
    lv_obj_add_event_cb(parent, parent_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(parent, parent_pressing_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(parent, parent_clicked_cb, LV_EVENT_CLICKED, NULL);

    update_indicator();
    ESP_LOGI(TAG, "ready (swipe down from top %d px, volume %d)", TOP_HOT_ZONE, s_volume);
}
