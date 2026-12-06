/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "watch_ui.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#include "bsp/esp-bsp.h"
#include "lvgl.h"

#include "cjk_font.h"
#include "tap_gesture.h"
#include "ui_bg.h"
#include "watch_config.h"
#include "watch_countdown.h"
#include "watch_stopwatch.h"
#include "watch_time.h"

static const char *TAG = "watch.ui";

#define UI_SIZE     466
#define BTN_D       88          /* 秒表圆按钮直径 */
#define BTN_GAP_X   104         /* 三个按钮左右间距（间距 - 直径 = 16 px） */
#define BTN_Y       110         /* 按钮所在高度：底边 154，给页码点留空间 */
#define LAP_ROW_W   240         /* 圈速行宽度 */
#define LAP_ROW_H   20
#define LAP_TOP_Y   (-42)       /* 第一行圈速的顶边（相对中心），整块 -42~58 */

/*
 * 倒计时页：进度环贴着屏幕圆周（表盘外沿那种感觉），中间整片空间留给
 * 剩余时间、hh:mm:ss 滚轮和两个按钮，所以各元素的纵向位置都按 UI_SIZE 的比例分。
 * 纵向预算（中心为 0）：时间 -113~-73、状态 -59~-43、滚轮 -18~60、按钮 77~155。
 * 圆形屏下半部分的可视宽度收得很快，所以整块内容往上压，别贴着底边。
 */
#define CD_RING_D       (UI_SIZE - 18)      /* 环外径：几乎贴着屏幕边 */
#define CD_ARC_W        14                  /* 环线宽 */
#define CD_PTR_D        16                  /* 进度断点上的指针圆点 */

#define CD_REMAIN_Y     (-UI_SIZE / 5)      /* 剩余时间（环内偏上） */
#define CD_STATE_Y      (-UI_SIZE / 9)      /* 状态文字 */

#define CD_PICK_W       (UI_SIZE / 7)       /* 单个滚轮宽度 */
#define CD_PICK_GAP     (UI_SIZE / 6)       /* 相邻滚轮中心距，空隙留给冒号 */
#define CD_PICK_Y       (UI_SIZE / 22)      /* 滚轮中心高度 */

#define CD_BTN_D        (UI_SIZE / 6)       /* 控制按钮直径 */
#define CD_BTN_X        (UI_SIZE / 8)       /* 按钮相对中心的横向偏移 */
#define CD_BTN_Y        (UI_SIZE / 4)       /* 按钮中心高度 */

#define DEG2RAD     0.017453292519943295f

/* 指针 / 刻度的画布：边长 FACE_BOX，圆心在 (FACE_BOX/2, FACE_BOX/2)。
 * 必须 ≥ 2×最长刻度半径（205），否则超出部分会被控件裁剪。 */
#define FACE_BOX        420
#define TICK_R_OUT      205     /* 刻度外端 */
#define TICK_R_MAJOR_IN 182     /* 12/3/6/9 点刻度内端（长刻度） */
#define TICK_R_MINOR_IN 192     /* 其它小时刻度内端（短刻度） */
#define NUMERAL_R       166     /* 整点数字所在半径 */

#define HAND_HOUR_LEN   90
#define HAND_MIN_LEN    126
#define HAND_SEC_LEN    148
#define HAND_HOUR_TAIL  12      /* 尾端反向伸出，做配重 */
#define HAND_MIN_TAIL   16
#define HAND_SEC_TAIL   22

/* 机械表式日期窗：夹在圆心与 3 点钟数字之间，两行（日期 / 星期） */
#define WIN_X           108     /* 窗口中心相对表盘中心向右偏移 */
#define WIN_W           84
#define WIN_H           42

/* 页码点：放在整点数字（r=166）与 6 点钟长刻度之间，左右错开避开刻度线 */
#define PAGE_DOT_Y      192
#define PAGE_DOT_GAP    18

/* -------------------------------------------------------------------------- */
/*  对象句柄                                                                   */
/* -------------------------------------------------------------------------- */

static lv_obj_t *s_pager;               /* 横向滑动容器，三个页面并排 */
static lv_obj_t *s_dots[WATCH_PAGE_COUNT];

/* 表盘 */
static lv_obj_t *s_face_date;   /* 日期窗第一行：11月20日 */
static lv_obj_t *s_face_wday;   /* 日期窗第二行：周五 */

/* 表盘指针 / 刻度：lv_line 只保存传入的数组指针，点数组必须是静态的 */
static lv_obj_t *s_hand_hour;
static lv_obj_t *s_hand_min;
static lv_obj_t *s_hand_sec;
static lv_point_precise_t s_pts_hour[2];
static lv_point_precise_t s_pts_min[2];
static lv_point_precise_t s_pts_sec[2];
static lv_point_precise_t s_tick_pts[12][2];
static int s_last_sec = -1;     /* 上一次画指针时的秒；-1 = 还没画过 */

/* 秒表 */
static lv_obj_t *s_sw_elapsed;
static lv_obj_t *s_sw_state;
static lv_obj_t *s_sw_primary;
static lv_obj_t *s_sw_primary_label;
static lv_obj_t *s_sw_lap_rows[WATCH_MAX_LAPS];
static lv_obj_t *s_sw_lap_split[WATCH_MAX_LAPS];
static lv_obj_t *s_sw_lap_total[WATCH_MAX_LAPS];

/* 倒计时 */
static lv_obj_t *s_cd_arc;          /* 进度环：指示段随剩余比例收缩 */
static lv_obj_t *s_cd_ptr;          /* 进度断点上的指针圆点 */
static lv_obj_t *s_cd_remain;       /* 环内剩余时间 00:00:00 */
static lv_obj_t *s_cd_state;        /* 环内状态：就绪 / 倒计时中 / 已暂停 / 时间到 */
static lv_obj_t *s_cd_pick[3];      /* hh / mm / ss 三个滚轮 */
static lv_obj_t *s_cd_primary;      /* 开始 / 继续 / 暂停 */
static lv_obj_t *s_cd_primary_label;
static int32_t s_cd_last_deg = -1;  /* 上一次画的角度，没变就不碰控件 */
static bool s_cd_picks_locked;

/* lv_roller 的选项串要活到控件销毁，所以放静态区：24 行 / 60 行 × "NN\n" */
static char s_cd_opt_h[24 * 3 + 1];
static char s_cd_opt_m[60 * 3 + 1];
static char s_cd_opt_s[60 * 3 + 1];

static const char *const WDAY_CN[7] = { "日", "一", "二", "三", "四", "五", "六" };

/* -------------------------------------------------------------------------- */
/*  小工具                                                                     */
/* -------------------------------------------------------------------------- */

/** @brief 文本没变就不碰 label，避免每帧都触发重绘 */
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

static lv_obj_t *dot_create(lv_obj_t *parent, int32_t diameter, uint32_t color)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_clickable(obj, false);
    lv_obj_set_size(obj, diameter, diameter);
    lv_obj_set_style_radius(obj, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    return obj;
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

/** @brief 与视口等大的透明页，关掉自身滚动，手势交给 pager */
static lv_obj_t *page_create(lv_obj_t *parent)
{
    lv_obj_t *page = lv_obj_create(parent);
    lv_obj_set_size(page, UI_SIZE, UI_SIZE);
    lv_obj_set_style_bg_opa(page, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(page, 0, 0);
    lv_obj_set_style_radius(page, 0, 0);
    lv_obj_set_style_pad_all(page, 0, 0);
    /* pad_row / pad_column 是 flex 的间距，pad_all 管不到它们；
     * 留一点点都会让后面每一页整体右移，翻到第三页就明显偏了 */
    lv_obj_set_style_pad_row(page, 0, 0);
    lv_obj_set_style_pad_column(page, 0, 0);
    lv_obj_set_scrollable(page, false);
    return page;
}

/** @brief 计时值 → "MM:SS.CC"；超过 1 小时自动换成 "H:MM:SS" */
static void fmt_duration(int64_t us, char *buf, size_t len)
{
    int64_t cs = us / 10000;            /* 百分秒 */
    if (cs < 0) {
        cs = 0;
    }

    const int64_t hours = cs / 360000;
    cs %= 360000;
    const int minutes = (int)(cs / 6000);
    cs %= 6000;
    const int seconds = (int)(cs / 100);
    const int centis = (int)(cs % 100);

    if (hours > 0) {
        snprintf(buf, len, "%lld:%02d:%02d", (long long)hours, minutes, seconds);
    } else {
        snprintf(buf, len, "%02d:%02d.%02d", minutes, seconds, centis);
    }
}

static void dots_update(int page)
{
    for (int i = 0; i < WATCH_PAGE_COUNT; i++) {
        lv_obj_set_style_bg_color(s_dots[i],
                                  lv_color_hex(i == page ? WATCH_COL_ACCENT : WATCH_COL_IDLE), 0);
    }
}

/* -------------------------------------------------------------------------- */
/*  按钮回调（全部转成 watch_stopwatch_* 调用）                                 */
/* -------------------------------------------------------------------------- */

static void on_toggle_released(lv_event_t *event)
{
    (void)event;
    if (!tap_gesture_was_tap()) {
        return;     /* 拖动翻页时误触，忽略 */
    }
    watch_stopwatch_toggle();
}

static void on_lap_released(lv_event_t *event)
{
    (void)event;
    if (!tap_gesture_was_tap()) {
        return;
    }
    watch_stopwatch_lap();
}

static void on_reset_released(lv_event_t *event)
{
    (void)event;
    if (!tap_gesture_was_tap()) {
        return;
    }
    watch_stopwatch_reset();
}

/* -------------------------------------------------------------------------- */
/*  表盘页                                                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief 把指针摆到指定角度（0° = 12 点，顺时针）
 *
 * 点坐标相对 lv_line 自身的左上角，所以画布按 FACE_BOX 建、圆心固定在正中。
 */
static void hand_set(lv_obj_t *line, lv_point_precise_t *pts,
                     float deg, int32_t len, int32_t tail)
{
    const float rad = deg * DEG2RAD;
    const float s = sinf(rad);
    const float c = cosf(rad);
    const int32_t cx = FACE_BOX / 2;
    const int32_t cy = FACE_BOX / 2;

    pts[0].x = cx - (int32_t)lroundf(s * (float)tail);   /* 尾端（反向一小段） */
    pts[0].y = cy + (int32_t)lroundf(c * (float)tail);
    pts[1].x = cx + (int32_t)lroundf(s * (float)len);    /* 针尖 */
    pts[1].y = cy - (int32_t)lroundf(c * (float)len);

    lv_line_set_points(line, pts, 2);
}

static lv_obj_t *hand_create(lv_obj_t *page, lv_point_precise_t *pts,
                             int32_t width, uint32_t color, int32_t len, int32_t tail)
{
    lv_obj_t *line = lv_line_create(page);
    lv_obj_set_size(line, FACE_BOX, FACE_BOX);
    lv_obj_align(line, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_scrollable(line, false);
    lv_obj_set_clickable(line, false);
    lv_obj_set_style_bg_opa(line, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_set_style_line_width(line, width, 0);
    lv_obj_set_style_line_color(line, lv_color_hex(color), 0);
    lv_obj_set_style_line_rounded(line, true, 0);

    hand_set(line, pts, 0.0f, len, tail);   /* 先摆到 12 点，避免首帧空指针 */
    return line;
}

/** @brief 画一条从 r_in 到 r_out 的小时刻度线（lv_line，点数组静态保存） */
static void tick_create(lv_obj_t *page, int idx, int32_t r_in, int32_t width, uint32_t color)
{
    lv_obj_t *line = lv_line_create(page);
    lv_obj_set_size(line, FACE_BOX, FACE_BOX);
    lv_obj_align(line, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_scrollable(line, false);
    lv_obj_set_clickable(line, false);
    lv_obj_set_style_bg_opa(line, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_set_style_line_width(line, width, 0);
    lv_obj_set_style_line_color(line, lv_color_hex(color), 0);
    lv_obj_set_style_line_rounded(line, true, 0);

    const float rad = (float)idx * 30.0f * DEG2RAD;
    const float s = sinf(rad);
    const float c = cosf(rad);
    const int32_t cx = FACE_BOX / 2;
    const int32_t cy = FACE_BOX / 2;

    s_tick_pts[idx][0].x = cx + (int32_t)lroundf(s * (float)r_in);
    s_tick_pts[idx][0].y = cy - (int32_t)lroundf(c * (float)r_in);
    s_tick_pts[idx][1].x = cx + (int32_t)lroundf(s * (float)TICK_R_OUT);
    s_tick_pts[idx][1].y = cy - (int32_t)lroundf(c * (float)TICK_R_OUT);

    lv_line_set_points(line, s_tick_pts[idx], 2);
}

static void face_create(lv_obj_t *page)
{
    /* 表圈：只留一圈细边，底色透明——里面要透出整屏的斜向渐变 */
    lv_obj_t *bezel = lv_obj_create(page);
    lv_obj_set_scrollable(bezel, false);
    lv_obj_set_clickable(bezel, false);
    lv_obj_set_size(bezel, UI_SIZE - 14, UI_SIZE - 14);
    lv_obj_set_style_radius(bezel, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(bezel, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bezel, 2, 0);
    lv_obj_set_style_border_color(bezel, lv_color_hex(0x2A2A3A), 0);
    lv_obj_set_style_pad_all(bezel, 0, 0);
    lv_obj_center(bezel);

    /* 12 条放射状刻度：3/6/9/12 点更长更粗（白），其余短而暗 */
    for (int i = 0; i < 12; i++) {
        const bool major = (i % 3) == 0;
        tick_create(page, i,
                    major ? TICK_R_MAJOR_IN : TICK_R_MINOR_IN,
                    major ? 4 : 2,
                    major ? WATCH_COL_TEXT : 0x4A4A55);
    }

    /* 整点数字 12/3/6/9/…，压在刻度圈内侧 */
    for (int i = 0; i < 12; i++) {
        const int hour = (i == 0) ? 12 : i;
        const bool major = (i % 3) == 0;
        char num[4];
        snprintf(num, sizeof(num), "%d", hour);

        const float rad = (float)i * 30.0f * DEG2RAD;
        lv_obj_t *label = label_create(page, num,
                                       major ? &lv_font_montserrat_20 : &lv_font_montserrat_16,
                                       major ? WATCH_COL_TEXT : WATCH_COL_DIM);
        lv_obj_align(label, LV_ALIGN_CENTER,
                     (int32_t)lroundf(sinf(rad) * (float)NUMERAL_R),
                     (int32_t)lroundf(-cosf(rad) * (float)NUMERAL_R));
    }

    /*
     * 机械表式日期窗：夹在圆心与 3 点钟数字之间，两行显示
     * 「11月20日」+「周五」；时间不可信时第一行变成「等待校时」。
     */
    lv_obj_t *win = lv_obj_create(page);
    lv_obj_set_scrollable(win, false);
    lv_obj_set_clickable(win, false);
    lv_obj_set_size(win, WIN_W, WIN_H);
    lv_obj_set_style_radius(win, 12, 0);
    lv_obj_set_style_bg_color(win, lv_color_hex(0x0A0A14), 0);
    lv_obj_set_style_bg_opa(win, 220, 0);
    lv_obj_set_style_border_width(win, 1, 0);
    lv_obj_set_style_border_color(win, lv_color_hex(WATCH_COL_ACCENT), 0);
    lv_obj_set_style_border_opa(win, 140, 0);
    lv_obj_set_style_pad_all(win, 0, 0);
    lv_obj_align(win, LV_ALIGN_CENTER, WIN_X, 0);

    s_face_date = label_create(win, "----月--日", cjk_font_or(16, &lv_font_montserrat_16),
                               WATCH_COL_TEXT);
    lv_obj_align(s_face_date, LV_ALIGN_CENTER, 0, -10);

    s_face_wday = label_create(win, "--", cjk_font_or(14, &lv_font_montserrat_14),
                               WATCH_COL_ACCENT);
    lv_obj_align(s_face_wday, LV_ALIGN_CENTER, 0, 10);

    /* 指针：时针最粗最短，分针次之，秒针细且用强调色 */
    s_hand_hour = hand_create(page, s_pts_hour, 8, WATCH_COL_TEXT, HAND_HOUR_LEN, HAND_HOUR_TAIL);
    s_hand_min = hand_create(page, s_pts_min, 6, WATCH_COL_TEXT, HAND_MIN_LEN, HAND_MIN_TAIL);
    s_hand_sec = hand_create(page, s_pts_sec, 2, WATCH_COL_ACCENT, HAND_SEC_LEN, HAND_SEC_TAIL);

    /* 中心轴帽画在指针之后，盖住三根针的交点 */
    lv_obj_t *hub = dot_create(page, 14, WATCH_COL_TEXT);
    lv_obj_align(hub, LV_ALIGN_CENTER, 0, 0);
    lv_obj_t *hub_dot = dot_create(page, 6, WATCH_COL_ACCENT);
    lv_obj_align(hub_dot, LV_ALIGN_CENTER, 0, 0);
}

/* -------------------------------------------------------------------------- */
/*  秒表页                                                                     */
/* -------------------------------------------------------------------------- */

static lv_obj_t *button_create_ex(lv_obj_t *parent, const char *text, int32_t x, int32_t y,
                                  int32_t diameter, const lv_font_t *font,
                                  uint32_t color, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_scrollable(btn, false);
    lv_obj_set_size(btn, diameter, diameter);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x141414), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 2, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(color), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_CENTER, x, y);

    lv_obj_t *label = label_create(btn, text, font, color);
    lv_obj_center(label);

    /* 从按钮按下、拖到别处松手不算点击 */
    tap_gesture_attach(btn);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_RELEASED, NULL);

    return btn;
}

static lv_obj_t *button_create(lv_obj_t *parent, const char *text, int32_t x, int32_t y,
                               uint32_t color, lv_event_cb_t cb)
{
    return button_create_ex(parent, text, x, y, BTN_D,
                            cjk_font_or(20, &lv_font_montserrat_20), color, cb);
}

static void stopwatch_create(lv_obj_t *page)
{
    lv_obj_t *caption = label_create(page, "秒  表", cjk_font_or(14, &lv_font_montserrat_14),
                                     WATCH_COL_DIM);
    lv_obj_align(caption, LV_ALIGN_CENTER, 0, -176);

    s_sw_elapsed = label_create(page, "00:00.00", &lv_font_montserrat_40, WATCH_COL_TEXT);
    lv_obj_align(s_sw_elapsed, LV_ALIGN_CENTER, 0, -118);

    s_sw_state = label_create(page, "就绪", cjk_font_or(14, &lv_font_montserrat_14), WATCH_COL_DIM);
    lv_obj_align(s_sw_state, LV_ALIGN_CENTER, 0, -66);

    /* 圈速列表：左边分段、右边累计，最多 WATCH_MAX_LAPS 行 */
    for (int i = 0; i < WATCH_MAX_LAPS; i++) {
        lv_obj_t *row = lv_obj_create(page);
        lv_obj_set_scrollable(row, false);
        lv_obj_set_clickable(row, false);
        lv_obj_set_size(row, LAP_ROW_W, LAP_ROW_H);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_align(row, LV_ALIGN_CENTER, 0, LAP_TOP_Y + LAP_ROW_H / 2 + i * LAP_ROW_H);
        lv_obj_set_hidden(row, true);

        char idx[8];
        snprintf(idx, sizeof(idx), "%d", i + 1);
        lv_obj_t *num = label_create(row, idx, &lv_font_montserrat_14, WATCH_COL_DIM);
        lv_obj_align(num, LV_ALIGN_LEFT_MID, 6, 0);

        s_sw_lap_split[i] = label_create(row, "--:--.--", &lv_font_montserrat_14, WATCH_COL_TEXT);
        lv_obj_align(s_sw_lap_split[i], LV_ALIGN_LEFT_MID, 26, 0);

        s_sw_lap_total[i] = label_create(row, "--:--.--", &lv_font_montserrat_14, WATCH_COL_DIM);
        lv_obj_align(s_sw_lap_total[i], LV_ALIGN_RIGHT_MID, -6, 0);

        s_sw_lap_rows[i] = row;
    }

    s_sw_primary = button_create(page, "开始", -BTN_GAP_X, BTN_Y, WATCH_COL_OK, on_toggle_released);
    s_sw_primary_label = lv_obj_get_child(s_sw_primary, 0);
    button_create(page, "记圈", 0, BTN_Y, WATCH_COL_ACCENT, on_lap_released);
    button_create(page, "复位", BTN_GAP_X, BTN_Y, WATCH_COL_DIM, on_reset_released);
}

/* -------------------------------------------------------------------------- */
/*  倒计时页                                                                   */
/* -------------------------------------------------------------------------- */

static void countdown_refresh(void);

/** @brief 一个按钮兼做开始/继续/暂停，省掉一个按钮的位置 */
static void on_cd_toggle_released(lv_event_t *event)
{
    (void)event;
    if (!tap_gesture_was_tap()) {
        return;
    }

    watch_countdown_snapshot_t snap;
    watch_countdown_snapshot(&snap);
    if (snap.running) {
        watch_countdown_pause();
    } else {
        watch_countdown_start();
    }
    countdown_refresh();
}

static void on_cd_stop_released(lv_event_t *event)
{
    (void)event;
    if (!tap_gesture_was_tap()) {
        return;
    }
    watch_countdown_stop();
    countdown_refresh();
}

/** @brief 生成滚轮选项串："00\n01\n…\nNN"（末尾不留换行） */
static void pick_options_fill(char *buf, size_t len, int count)
{
    size_t off = 0;
    for (int i = 0; i < count && off + 4 <= len; i++) {
        const int n = snprintf(buf + off, len - off, "%02d%s", i,
                               (i + 1 < count) ? "\n" : "");
        if (n <= 0) {
            break;
        }
        off += (size_t)n;
    }
}

static void on_pick_changed(lv_event_t *event)
{
    (void)event;
    if (s_cd_pick[0] == NULL || s_cd_pick[1] == NULL || s_cd_pick[2] == NULL) {
        return;
    }
    watch_countdown_set_total((int)lv_roller_get_selected(s_cd_pick[0]),
                              (int)lv_roller_get_selected(s_cd_pick[1]),
                              (int)lv_roller_get_selected(s_cd_pick[2]));
    countdown_refresh();
}

/** @brief hh / mm / ss 滚轮：只允许竖向滚动，横向手势留给 pager */
static lv_obj_t *pick_create(lv_obj_t *page, char *options, int32_t x)
{
    lv_obj_t *roller = lv_roller_create(page);
    lv_roller_set_options(roller, options, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(roller, 3);
    lv_obj_set_width(roller, CD_PICK_W);
    lv_obj_align(roller, LV_ALIGN_CENTER, x, CD_PICK_Y);
    lv_obj_set_scroll_dir(roller, LV_DIR_VER);

    lv_obj_set_style_bg_opa(roller, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(roller, 0, 0);
    lv_obj_set_style_pad_all(roller, 0, 0);
    lv_obj_set_style_text_font(roller, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(roller, lv_color_hex(WATCH_COL_DIM), 0);
    lv_obj_set_style_text_align(roller, LV_TEXT_ALIGN_CENTER, 0);

    /* 选中行做成青色胶囊：一眼看出当前改的是哪一位 */
    lv_obj_set_style_bg_opa(roller, LV_OPA_COVER, LV_PART_SELECTED);
    lv_obj_set_style_bg_color(roller, lv_color_hex(0x16222E), LV_PART_SELECTED);
    lv_obj_set_style_radius(roller, 10, LV_PART_SELECTED);
    lv_obj_set_style_text_color(roller, lv_color_hex(WATCH_COL_ACCENT), LV_PART_SELECTED);
    lv_obj_set_style_text_align(roller, LV_TEXT_ALIGN_CENTER, LV_PART_SELECTED);

    lv_obj_add_event_cb(roller, on_pick_changed, LV_EVENT_VALUE_CHANGED, NULL);
    return roller;
}

/** @brief 滚轮之间的冒号，与滚轮选中行同高 */
static void colon_create(lv_obj_t *page, int32_t x)
{
    lv_obj_t *colon = label_create(page, ":", &lv_font_montserrat_20, WATCH_COL_IDLE);
    lv_obj_align(colon, LV_ALIGN_CENTER, x, CD_PICK_Y);
}

static void countdown_set_picks_enabled(bool enabled)
{
    for (int i = 0; i < 3; i++) {
        if (s_cd_pick[i] == NULL) {
            continue;
        }
        if (enabled) {
            lv_obj_remove_state(s_cd_pick[i], LV_STATE_DISABLED);
        } else {
            lv_obj_add_state(s_cd_pick[i], LV_STATE_DISABLED);
        }
    }
}

/** @brief 把指针摆到环上 deg 角度（0° = 12 点，顺时针），贴在弧线中线上 */
static void cd_pointer_set(int32_t deg)
{
    if (s_cd_ptr == NULL) {
        return;
    }
    const float rad = (float)deg * DEG2RAD;
    const int32_t radius = (CD_RING_D - CD_ARC_W) / 2;
    lv_obj_align(s_cd_ptr, LV_ALIGN_CENTER,
                 (int32_t)lroundf(sinf(rad) * (float)radius),
                 (int32_t)lroundf(-cosf(rad) * (float)radius));
}

static void countdown_create(lv_obj_t *page)
{
    /*
     * 进度环：贴着屏幕圆周走一圈，只画背景弧（暗）与指示弧（青），
     * 中间填充关掉，让环里的时间和滚轮浮在背景上。
     */
    s_cd_arc = lv_arc_create(page);
    lv_obj_set_size(s_cd_arc, CD_RING_D, CD_RING_D);
    lv_obj_center(s_cd_arc);
    lv_obj_set_scrollable(s_cd_arc, false);
    lv_obj_set_clickable(s_cd_arc, false);
    lv_obj_remove_style(s_cd_arc, NULL, LV_PART_KNOB);
    lv_arc_set_rotation(s_cd_arc, 270);          /* 0° 在 12 点，顺时针收缩 */
    lv_arc_set_bg_angles(s_cd_arc, 0, 360);
    lv_arc_set_angles(s_cd_arc, 0, 360);         /* 未开始时是满环 */

    lv_obj_set_style_bg_opa(s_cd_arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_cd_arc, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_cd_arc, 0, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_cd_arc, CD_ARC_W, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_cd_arc, lv_color_hex(0x22222C), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(s_cd_arc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_cd_arc, CD_ARC_W, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_cd_arc, lv_color_hex(WATCH_COL_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_cd_arc, true, LV_PART_INDICATOR);

    /* 指针：跟着指示弧的断点走，带一圈光晕，位置由 cd_pointer_set 计算 */
    s_cd_ptr = dot_create(page, CD_PTR_D, WATCH_COL_ACCENT);
    lv_obj_set_style_shadow_width(s_cd_ptr, 18, 0);
    lv_obj_set_style_shadow_color(s_cd_ptr, lv_color_hex(WATCH_COL_ACCENT), 0);
    lv_obj_set_style_shadow_opa(s_cd_ptr, 140, 0);
    cd_pointer_set(0);      /* 未开始时指针在 12 点，环是空的 */

    s_cd_remain = label_create(page, "00:01:00", &lv_font_montserrat_40, WATCH_COL_TEXT);
    lv_obj_align(s_cd_remain, LV_ALIGN_CENTER, 0, CD_REMAIN_Y);

    s_cd_state = label_create(page, "就绪", cjk_font_or(16, &lv_font_montserrat_16),
                              WATCH_COL_DIM);
    lv_obj_align(s_cd_state, LV_ALIGN_CENTER, 0, CD_STATE_Y);

    /* hh : mm : ss 滚轮 */
    pick_options_fill(s_cd_opt_h, sizeof(s_cd_opt_h), 24);
    pick_options_fill(s_cd_opt_m, sizeof(s_cd_opt_m), 60);
    pick_options_fill(s_cd_opt_s, sizeof(s_cd_opt_s), 60);

    s_cd_pick[0] = pick_create(page, s_cd_opt_h, -CD_PICK_GAP);
    s_cd_pick[1] = pick_create(page, s_cd_opt_m, 0);
    s_cd_pick[2] = pick_create(page, s_cd_opt_s, CD_PICK_GAP);

    colon_create(page, -CD_PICK_GAP / 2);
    colon_create(page, CD_PICK_GAP / 2);

    /* 三个滚轮都建好再落初值，回调里能安全读到另外两个 */
    const int def_sec = (int)(WATCH_CD_DEFAULT_MS / 1000);
    lv_roller_set_selected(s_cd_pick[0], (uint32_t)((def_sec / 3600) % 24), LV_ANIM_OFF);
    lv_roller_set_selected(s_cd_pick[1], (uint32_t)((def_sec / 60) % 60), LV_ANIM_OFF);
    lv_roller_set_selected(s_cd_pick[2], (uint32_t)(def_sec % 60), LV_ANIM_OFF);

    /* 两个按钮：左边一个兼做开始/继续/暂停，右边停止 */
    s_cd_primary = button_create_ex(page, "开始", -CD_BTN_X, CD_BTN_Y, CD_BTN_D,
                                    cjk_font_or(20, &lv_font_montserrat_20), WATCH_COL_OK,
                                    on_cd_toggle_released);
    s_cd_primary_label = lv_obj_get_child(s_cd_primary, 0);
    button_create_ex(page, "停止", CD_BTN_X, CD_BTN_Y, CD_BTN_D,
                     cjk_font_or(20, &lv_font_montserrat_20), WATCH_COL_DIM,
                     on_cd_stop_released);
}

/** @brief 把倒计时快照画到进度环与状态文字上（每 100ms 由 tick_cb 调用） */
static void countdown_refresh(void)
{
    if (s_cd_arc == NULL) {
        return;
    }

    watch_countdown_snapshot_t snap;
    watch_countdown_snapshot(&snap);

    /* 剩余秒数向上取整：还剩 1 ms 时仍显示 00:00:01，真正归零才变 00:00:00 */
    const int64_t secs = (snap.remaining_ms + 999) / 1000;
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d",
             (int)(secs / 3600), (int)((secs / 60) % 60), (int)(secs % 60));
    label_set(s_cd_remain, buf);

    /*
     * 环长按"已走比例"算：指针从 12 点顺时针前进，归零时刚好绕满一圈。
     * 不用 lv_arc_set_value 是因为它的取值范围只到 100。
     */
    int32_t deg = 0;
    if (snap.total_ms > 0) {
        const int64_t used_ms = snap.total_ms - snap.remaining_ms;
        deg = (int32_t)((used_ms * 360 + snap.total_ms / 2) / snap.total_ms);
        if (deg < 0) {
            deg = 0;
        } else if (deg > 360) {
            deg = 360;
        }
    }
    if (deg != s_cd_last_deg) {
        s_cd_last_deg = deg;
        lv_arc_set_angles(s_cd_arc, 0, deg);
        cd_pointer_set(deg);
    }

    const char *state = "就绪";
    uint32_t ring_col = WATCH_COL_ACCENT;
    uint32_t time_col = WATCH_COL_TEXT;
    uint32_t state_col = WATCH_COL_DIM;

    if (snap.finished) {
        state = "时间到";
        ring_col = WATCH_COL_WARN;
        time_col = WATCH_COL_WARN;
        state_col = WATCH_COL_WARN;
    } else if (snap.running) {
        state = "倒计时中";
        state_col = WATCH_COL_OK;
    } else if (snap.remaining_ms < snap.total_ms) {
        state = "已暂停";
        ring_col = WATCH_COL_WARN;
        time_col = WATCH_COL_WARN;
        state_col = WATCH_COL_WARN;
    }

    label_set(s_cd_state, state);
    lv_obj_set_style_text_color(s_cd_state, lv_color_hex(state_col), 0);
    lv_obj_set_style_text_color(s_cd_remain, lv_color_hex(time_col), 0);
    lv_obj_set_style_arc_color(s_cd_arc, lv_color_hex(ring_col), LV_PART_INDICATOR);

    /*
     * 一旦开始过（运行中或暂停中）就锁住滚轮：watch_countdown_set_total 在这些
     * 状态下会拒绝修改，若不锁，滚轮位置会与实际时长对不上。想改时间先按"停止"。
     * 已归零（finished）允许重新设置下一轮时长。
     */
    const bool started = snap.running || snap.remaining_ms < snap.total_ms;
    const bool lock = started && !snap.finished;
    if (lock != s_cd_picks_locked) {
        s_cd_picks_locked = lock;
        countdown_set_picks_enabled(!lock);
    }

    /* 主按钮跟着当前动作变：能"开始/继续"是绿色，能"暂停"是黄色 */
    const bool paused = started && !snap.running && !snap.finished;
    label_set(s_cd_primary_label, snap.running ? "暂停" : (paused ? "继续" : "开始"));
    const uint32_t btn_col = snap.running ? WATCH_COL_WARN : WATCH_COL_OK;
    lv_obj_set_style_border_color(s_cd_primary, lv_color_hex(btn_col), 0);
    lv_obj_set_style_text_color(s_cd_primary_label, lv_color_hex(btn_col), 0);
    lv_obj_set_style_bg_color(s_cd_ptr, lv_color_hex(ring_col), 0);
    lv_obj_set_style_shadow_color(s_cd_ptr, lv_color_hex(ring_col), 0);
}

/* -------------------------------------------------------------------------- */
/*  页面切换                                                                   */
/* -------------------------------------------------------------------------- */

static void on_pager_scroll_end(lv_event_t *event)
{
    (void)event;

    /*
     * 惯性滚完停稳后取最近的整页：过半页就翻，不到半页就退回去。
     * 收尾用 ANIM_ON（220ms）而不是 ANIM_OFF 硬跳——硬跳会把手指带来的
     * 惯性一刀切断，看起来就是"滑了一下又弹回原处"。
     */
    const int32_t x = lv_obj_get_scroll_x(s_pager);
    int page = (x + UI_SIZE / 2) / UI_SIZE;
    if (page < 0) {
        page = 0;
    } else if (page >= WATCH_PAGE_COUNT) {
        page = WATCH_PAGE_COUNT - 1;
    }

    const int32_t target = page * UI_SIZE;
    if (x != target) {
        lv_obj_scroll_to_x(s_pager, target, LV_ANIM_ON);
    }

    dots_update(page);
}

void watch_ui_show_page(int page)
{
    if (s_pager == NULL) {
        return;
    }
    if (page < 0) {
        page = 0;
    } else if (page >= WATCH_PAGE_COUNT) {
        page = WATCH_PAGE_COUNT - 1;
    }

    if (bsp_display_lock(200) != ESP_OK) {
        ESP_LOGW(TAG, "lock timeout, page switch skipped");
        return;
    }

    const int32_t target = page * UI_SIZE;
    if (lv_obj_get_scroll_x(s_pager) == target) {
        /* 已经在目标页：绝不能再触发一次滚动动画，
         * 否则 BOOT 键每按一次，吸附动画就会把内容拖偏几像素 */
        dots_update(page);
        bsp_display_unlock();
        return;
    }

    lv_obj_scroll_to_x(s_pager, target, LV_ANIM_ON);
    dots_update(page);
    bsp_display_unlock();
}

void watch_ui_show_stopwatch(void)
{
    watch_ui_show_page(WATCH_PAGE_STOPWATCH);
}

void watch_ui_show_countdown(void)
{
    watch_ui_show_page(WATCH_PAGE_COUNTDOWN);
}

/* -------------------------------------------------------------------------- */
/*  100ms 刷新                                                                 */
/* -------------------------------------------------------------------------- */

static void tick_cb(lv_timer_t *timer)
{
    (void)timer;

    char buf[32];

    /* ------------------------------ 表盘 ------------------------------ */
    struct tm now = { 0 };
    const bool valid = watch_time_get(&now);

    if (valid) {
        snprintf(buf, sizeof(buf), "%d月%d日", now.tm_mon + 1, now.tm_mday);
        label_set(s_face_date, buf);
        lv_obj_set_style_text_color(s_face_date, lv_color_hex(WATCH_COL_TEXT), 0);

        snprintf(buf, sizeof(buf), "周%s", WDAY_CN[now.tm_wday % 7]);
        label_set(s_face_wday, buf);

        /* 指针只在秒变化时重算（石英表式跳秒），100ms 轮询也不做无谓重绘 */
        if (now.tm_sec != s_last_sec) {
            s_last_sec = now.tm_sec;

            const float hour_deg = (float)(now.tm_hour % 12) * 30.0f + (float)now.tm_min * 0.5f;
            const float min_deg = (float)now.tm_min * 6.0f + (float)now.tm_sec * 0.1f;
            const float sec_deg = (float)now.tm_sec * 6.0f;

            hand_set(s_hand_hour, s_pts_hour, hour_deg, HAND_HOUR_LEN, HAND_HOUR_TAIL);
            hand_set(s_hand_min, s_pts_min, min_deg, HAND_MIN_LEN, HAND_MIN_TAIL);
            hand_set(s_hand_sec, s_pts_sec, sec_deg, HAND_SEC_LEN, HAND_SEC_TAIL);
        }

        lv_obj_set_hidden(s_hand_hour, false);
        lv_obj_set_hidden(s_hand_min, false);
        lv_obj_set_hidden(s_hand_sec, false);
    } else {
        /* 时间不可信：日期窗改说「等待校时」，并把指针藏起来
         * （摆在 12 点会让人误以为是零点） */
        s_last_sec = -1;
        label_set(s_face_date, "等待校时");
        lv_obj_set_style_text_color(s_face_date, lv_color_hex(WATCH_COL_WARN), 0);
        label_set(s_face_wday, "--");
        lv_obj_set_hidden(s_hand_hour, true);
        lv_obj_set_hidden(s_hand_min, true);
        lv_obj_set_hidden(s_hand_sec, true);
    }

    /* ------------------------------ 秒表 ------------------------------ */
    watch_stopwatch_snapshot_t snap;
    watch_stopwatch_snapshot(&snap);

    fmt_duration(snap.elapsed_us, buf, sizeof(buf));
    label_set(s_sw_elapsed, buf);

    const bool started = snap.running || snap.elapsed_us > 0;

    label_set(s_sw_state, snap.running ? "计时中" : (started ? "已暂停" : "就绪"));
    lv_obj_set_style_text_color(s_sw_state,
                               lv_color_hex(snap.running ? WATCH_COL_OK : WATCH_COL_DIM), 0);

    /* 主按钮跟着当前动作变色：能"开始/继续"是绿色，能"暂停"是黄色 */
    const uint32_t primary_col = snap.running ? WATCH_COL_WARN : WATCH_COL_OK;
    label_set(s_sw_primary_label, snap.running ? "暂停" : (started ? "继续" : "开始"));
    lv_obj_set_style_border_color(s_sw_primary, lv_color_hex(primary_col), 0);
    lv_obj_set_style_text_color(s_sw_primary_label, lv_color_hex(primary_col), 0);

    /* 圈速：没有的段直接藏起来，界面不跟着数据重排 */
    for (int i = 0; i < WATCH_MAX_LAPS; i++) {
        if (i < snap.lap_count) {
            lv_obj_set_hidden(s_sw_lap_rows[i], false);

            fmt_duration(snap.lap_split_us[i], buf, sizeof(buf));
            label_set(s_sw_lap_split[i], buf);

            fmt_duration(snap.lap_total_us[i], buf, sizeof(buf));
            label_set(s_sw_lap_total[i], buf);
        } else {
            lv_obj_set_hidden(s_sw_lap_rows[i], true);
        }
    }

    /* ------------------------------ 倒计时 ------------------------------ */
    countdown_refresh();
}

/* -------------------------------------------------------------------------- */
/*  入口                                                                       */
/* -------------------------------------------------------------------------- */

esp_err_t watch_ui_start(void)
{
    if (bsp_display_start() == NULL) {
        ESP_LOGE(TAG, "bsp_display_start failed");
        return ESP_FAIL;
    }

    /* 字库在 storage 分区，必须在 lv_init() 之后、创建 label 之前加载 */
    if (cjk_font_init() != ESP_OK) {
        ESP_LOGW(TAG, "CJK font unavailable, UI falls back to Montserrat");
    }

    if (bsp_display_lock(1000) != ESP_OK) {
        ESP_LOGE(TAG, "timeout taking LVGL lock");
        return ESP_FAIL;
    }

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_scrollable(scr, false);

    /* 背景与 selector 一致：同一张 30° 斜向渐变图（components/ui_bg） */
    ui_bg_apply(scr);

    /*
     * 触摸手感：默认 scroll_limit=10（手指挪 10px 才滚）、throw=10（惯性弱），
     * 分页常常滑不到一半就被弹回。limit 收到 4 让页面立刻跟手，
     * throw 提到 14 补一点惯性；再大滚轮会一滑跳好几个数。
     */
    for (lv_indev_t *indev = lv_indev_get_next(NULL); indev != NULL;
         indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            lv_indev_set_scroll_limit(indev, WATCH_SCROLL_LIMIT_PX);
            lv_indev_set_scroll_throw(indev, WATCH_SCROLL_THROW);
        }
    }

    /*
     * 横向分页：三页并排放在一个只能左右滚的容器里，
     * 靠 SCROLL_SNAP 让松手后自动对齐到整页，比自己做手势识别稳。
     * 页序按页序号常量：表盘 → 倒计时 → 秒表。
     */
    s_pager = lv_obj_create(scr);
    lv_obj_set_size(s_pager, UI_SIZE, UI_SIZE);
    lv_obj_center(s_pager);
    lv_obj_set_style_bg_opa(s_pager, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_pager, 0, 0);
    lv_obj_set_style_radius(s_pager, 0, 0);
    lv_obj_set_style_pad_all(s_pager, 0, 0);
    /* flex 的项间距同样要清零，否则第 N 页会累积 N×间距 的右移 */
    lv_obj_set_style_pad_row(s_pager, 0, 0);
    lv_obj_set_style_pad_column(s_pager, 0, 0);
    lv_obj_set_scroll_dir(s_pager, LV_DIR_HOR);
    /*
     * 关掉 LVGL 内置吸附，改成松手后由 on_pager_scroll_end 自己收到整页：
     * 内置 SNAP 在松手瞬间就和惯性抢方向，页面经常滑到一半被拉回去。
     * 现在让惯性先自由滑完，再平滑吸附，手感更像手机分页。
     */
    lv_obj_set_scroll_snap_x(s_pager, LV_SCROLL_SNAP_NONE);
    lv_obj_set_style_anim_duration(s_pager, WATCH_PAGE_SNAP_MS, 0);   /* 吸附过渡时长 */
    lv_obj_set_scrollbar_mode(s_pager, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(s_pager, LV_FLEX_FLOW_ROW);
    lv_obj_add_event_cb(s_pager, on_pager_scroll_end, LV_EVENT_SCROLL_END, NULL);

    /* 建页顺序必须与 WATCH_PAGE_* 一致，页码点靠索引对位 */
    face_create(page_create(s_pager));
    countdown_create(page_create(s_pager));
    stopwatch_create(page_create(s_pager));

    /* 页码点：画在 pager 之后，保证盖在上面且不跟着滑动；
     * y 收到 186 并左右错开，避开 6 点钟方向的刻度点（y=200） */
    for (int i = 0; i < WATCH_PAGE_COUNT; i++) {
        s_dots[i] = dot_create(scr, 6, WATCH_COL_IDLE);
        lv_obj_align(s_dots[i], LV_ALIGN_CENTER,
                     (i - (WATCH_PAGE_COUNT - 1) / 2) * PAGE_DOT_GAP, PAGE_DOT_Y);
    }
    dots_update(WATCH_PAGE_FACE);

    lv_timer_create(tick_cb, WATCH_TICK_MS, NULL);

    bsp_display_unlock();

    ESP_LOGI(TAG, "UI ready (%dx%d)", UI_SIZE, UI_SIZE);
    return ESP_OK;
}
