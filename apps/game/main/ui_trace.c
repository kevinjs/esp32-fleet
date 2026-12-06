/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/**
 * @file ui_trace.c
 * @brief 临时诊断：验证"元素旧位置到底有没有被画掉"（定位完请删除本文件）。
 *
 * 包一层 lv_display 的 flush_cb，对每次小球位移抓一次样本，采集：
 *   1) 旧矩形被 flush 覆盖的行（按行累积位图 —— 一次 flush 只有 16 行，
 *      19 行的球不可能被单次 flush 整块盖住，必须按行攒）；
 *   2) 两个点上的像素：
 *        pt_old  旧球上、背离运动方向 5px  -> 期望**不是**白色（球该走了）
 *        pt_new  新球心                    -> 期望**是**白色（自检，验证采样没跑偏）
 *
 * 每秒一行：
 *   trace: n=12 cov=12 pxold_white=0 pxnew_white=12 nosample=0 frames=22 flush=186
 *     n             结算的样本数
 *     cov           旧矩形所有行都被 flush 覆盖（正常应 = n）
 *     pxold_white   刷到旧位置上的像素仍是白球（= 画出来就已经是残留）
 *     pxnew_white   新球心是白球（自检，正常应 = n；若远小于 n 说明探针本身有问题）
 *     nosample      旧位置那个点一次都没被 flush 到
 */

#include "ui_trace.h"

#include <string.h>

#include "esp_log.h"

static const char *TAG = "trace";

#define TRACE_WINDOW_MS     300     /* 等一次覆盖的时间窗 */
#define TRACE_PERIOD_MS     50      /* 结算周期 */
#define TRACE_REPORT_MS     1000    /* 汇总输出周期 */
#define TRACE_WHITE         0xFFFFu /* COL_BALL = 0xFFFFFF 的 RGB565 */

static void (*s_orig_flush)(lv_display_t *, const lv_area_t *, uint8_t *) = NULL;
static lv_display_t *s_disp = NULL;

/* 一次在途的样本 */
static bool       s_armed = false;
static lv_area_t  s_old_rect;
static lv_point_t s_pt_old;
static lv_point_t s_pt_new;
static uint32_t   s_row_mask = 0;
static uint32_t   s_full_mask = 0;
static bool       s_covered = false;
static uint16_t   s_px_old = 0;
static uint16_t   s_px_new = 0;
static bool       s_px_old_ok = false;
static bool       s_px_new_ok = false;
static uint32_t   s_t0 = 0;
static uint32_t   s_window_flush = 0;

/* 统计 */
static uint32_t s_n = 0;
static uint32_t s_cov = 0;
static uint32_t s_pxold_white = 0;
static uint32_t s_pxnew_white = 0;
static uint32_t s_nosample = 0;
static uint32_t s_reject = 0;
static uint32_t s_frames = 0;
static uint32_t s_flush_cnt = 0;
static uint32_t s_report_t = 0;
static uint32_t s_last_frame_tick = 0;
static uint32_t s_dt_sum = 0;
static uint32_t s_dt_n = 0;
static uint32_t s_dt_max = 0;

/** @brief 从这次 flush 的像素里取一个点，返回是否取到 */
static bool sample_px(const lv_area_t *area, uint8_t *px_map, const lv_point_t *pt, uint16_t *out)
{
    if (pt->x < area->x1 || pt->x > area->x2 || pt->y < area->y1 || pt->y > area->y2) {
        return false;
    }
    const uint32_t w = (uint32_t)lv_area_get_width(area);
    const uint32_t stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB565);
    const size_t offset = (size_t)(pt->y - area->y1) * stride + (size_t)(pt->x - area->x1) * 2u;
    memcpy(out, px_map + offset, sizeof(*out));
    return true;
}

/**
 * @brief 替换后的 flush：先记录覆盖/像素，再交给原来的 flush。
 *
 * 这里读到的 px_map 还是 LVGL 的原始布局，适配器是在原 flush 里才做紧排和
 * 字节交换，所以行偏移按 lv_draw_buf_width_to_stride 算。
 */
static void trace_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    s_flush_cnt++;

    if (s_armed) {
        s_window_flush++;

        /* 旧矩形的横向被盖住时，把落在旧矩形里的那些行记上 */
        if (area->x1 <= s_old_rect.x1 && area->x2 >= s_old_rect.x2) {
            const int32_t ya = LV_MAX(area->y1, s_old_rect.y1);
            const int32_t yb = LV_MIN(area->y2, s_old_rect.y2);
            for (int32_t y = ya; y <= yb; y++) {
                const uint32_t bit = (uint32_t)(y - s_old_rect.y1);
                if (bit < 32u) {
                    s_row_mask |= (1u << bit);
                }
            }
            if (s_row_mask == s_full_mask) {
                s_covered = true;
            }
        }

        if (!s_px_old_ok && sample_px(area, px_map, &s_pt_old, &s_px_old)) {
            s_px_old_ok = true;
        }
        if (!s_px_new_ok && sample_px(area, px_map, &s_pt_new, &s_px_new)) {
            s_px_new_ok = true;
        }
    }

    if (lv_display_flush_is_last(disp)) {
        s_frames++;

        /* 帧间隔统计：判断"帧率低"到底是渲染慢还是刷屏事务太多 */
        const uint32_t now = lv_tick_get();
        if (s_last_frame_tick != 0) {
            const uint32_t dt = lv_tick_elaps(s_last_frame_tick);
            s_dt_sum += dt;
            s_dt_n++;
            if (dt > s_dt_max) {
                s_dt_max = dt;
            }
        }
        s_last_frame_tick = now;
    }

    if (s_orig_flush != NULL) {
        s_orig_flush(disp, area, px_map);
    }
}

/** @brief 结算一次样本 */
static void trace_settle(bool covered)
{
    s_armed = false;
    s_n++;
    if (covered) {
        s_cov++;
    }
    if (!s_px_old_ok) {
        s_nosample++;
    } else if (s_px_old == TRACE_WHITE) {
        s_pxold_white++;
    }
    if (s_px_new_ok && s_px_new == TRACE_WHITE) {
        s_pxnew_white++;
    }

    /* 只在"异常"时打明细，正常情况不占日志 */
    if (covered && s_px_old_ok && s_px_old != TRACE_WHITE && s_px_new_ok && s_px_new == TRACE_WHITE) {
        return;
    }
    ESP_LOGW(TAG, "样本 旧(%ld,%ld)-(%ld,%ld) cov=%d 旧点(%ld,%ld)=%s%04x 新心(%ld,%ld)=%s%04x flush=%lu",
             (long)s_old_rect.x1, (long)s_old_rect.y1, (long)s_old_rect.x2, (long)s_old_rect.y2,
             (int)covered,
             (long)s_pt_old.x, (long)s_pt_old.y, s_px_old_ok ? "" : "?", (unsigned)s_px_old,
             (long)s_pt_new.x, (long)s_pt_new.y, s_px_new_ok ? "" : "?", (unsigned)s_px_new,
             (unsigned long)s_window_flush);
}

/** @brief 结算在途样本 + 周期性汇总 */
static void trace_tick(lv_timer_t *timer)
{
    (void)timer;

    if (s_armed) {
        if (s_covered) {
            trace_settle(true);
        } else if (lv_tick_elaps(s_t0) > TRACE_WINDOW_MS) {
            trace_settle(false);
        }
    }

    if (lv_tick_elaps(s_report_t) >= TRACE_REPORT_MS) {
        s_report_t = lv_tick_get();
        ESP_LOGI(TAG, "n=%lu cov=%lu pxold_white=%lu pxnew_white=%lu nosample=%lu reject=%lu "
                 "frames=%lu flush=%lu dtavg=%lums dtmax=%lums",
                 (unsigned long)s_n, (unsigned long)s_cov,
                 (unsigned long)s_pxold_white, (unsigned long)s_pxnew_white,
                 (unsigned long)s_nosample, (unsigned long)s_reject,
                 (unsigned long)s_frames, (unsigned long)s_flush_cnt,
                 (unsigned long)(s_dt_n ? (s_dt_sum / s_dt_n) : 0),
                 (unsigned long)s_dt_max);
        s_frames = 0;
        s_flush_cnt = 0;
        s_dt_sum = 0;
        s_dt_n = 0;
        s_dt_max = 0;
    }
}

void ui_trace_begin(lv_display_t *disp)
{
    if (disp == NULL || s_disp != NULL) {
        return;
    }

    s_disp = disp;
    s_orig_flush = lv_display_get_flush_cb(disp);
    lv_display_set_flush_cb(disp, trace_flush);

    s_report_t = lv_tick_get();
    lv_timer_create(trace_tick, TRACE_PERIOD_MS, NULL);

    ESP_LOGW(TAG, "flush 探针已装（临时诊断，定位完删除 ui_trace.c）");
}

void ui_trace_ball(int32_t old_cx, int32_t old_cy, int32_t new_cx, int32_t new_cy, int32_t r)
{
    if (s_disp == NULL) {
        return;
    }
    if (s_armed) {
        return;                     /* 上一发还没结算，别覆盖样本 */
    }

    const int32_t dx = new_cx - old_cx;
    const int32_t dy = new_cy - old_cy;
    if (dx == 0 && dy == 0) {
        return;
    }

    /* 旧球内的探测点：沿运动反方向偏 5px（新球不该盖到它） */
    lv_point_t pt;
    pt.x = old_cx;
    pt.y = old_cy;
    if (LV_ABS(dx) >= LV_ABS(dy)) {
        pt.x = old_cx - (dx > 0 ? 5 : -5);
    } else {
        pt.y = old_cy - (dy > 0 ? 5 : -5);
    }

    /* 新球盖住了就作废（那个白像素可能只是新球） */
    const int32_t ddx = pt.x - new_cx;
    const int32_t ddy = pt.y - new_cy;
    if (ddx * ddx + ddy * ddy <= (r + 1) * (r + 1)) {
        s_reject++;
        return;
    }

    lv_area_set(&s_old_rect, old_cx - r, old_cy - r, old_cx + r, old_cy + r);
    s_pt_old = pt;
    s_pt_new.x = new_cx;
    s_pt_new.y = new_cy;

    const uint32_t rows = (uint32_t)(s_old_rect.y2 - s_old_rect.y1 + 1);
    s_full_mask = (rows >= 32u) ? 0xFFFFFFFFu : ((1u << rows) - 1u);
    s_row_mask = 0;
    s_covered = false;
    s_px_old = 0;
    s_px_new = 0;
    s_px_old_ok = false;
    s_px_new_ok = false;
    s_window_flush = 0;
    s_t0 = lv_tick_get();
    s_armed = true;
}
