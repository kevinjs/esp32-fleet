/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * loading_ring：同心圆环加载动画（selector 安装 app 时用，也留给各 app 复用）
 *
 * 形态：一圈细轨道 + 一段从 12 点顺时针闭合的进度弧；
 *       圆周内侧一圈短棒，随进度逐个点亮，弧头那根更亮更长（像追着跑的彗尾）；
 *       圆心放一个图标，WORKING 显示调用方给的符号，DONE/ERROR 自动换成对勾/警告。
 * 不显示文字和百分比：圆环闭合 = 完成。
 *
 * 纯 LVGL draw 事件自绘（lv_draw_arc / lv_draw_line），不依赖 lv_arc / lv_bar 控件，
 * 因此开关 LV_USE_ARC 也不受影响，flash 增量约 6 KB。
 */
#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 阶段色标上限：phase[] 最多这么多个停靠点，够表达"准备/写入/收尾"三段 */
#define LOADING_RING_PHASE_MAX  4

typedef enum {
    LOADING_RING_WORKING = 0,
    LOADING_RING_DONE,
    LOADING_RING_ERROR,
} loading_ring_state_t;

typedef struct {
    int32_t    diameter;    /* 控件边长，圆环与屏幕/父对象同心 */
    uint16_t   tick_count;  /* 圆周短棒数量，0 = 默认 60 根（每 6 度一根） */
    lv_color_t accent;      /* 进度弧 + 已点亮短棒（phase_count == 0 时的全程色） */
    lv_color_t track;       /* 底圈（暗） */
    lv_color_t error;       /* 失败态颜色 */

    /*
     * 阶段配色：phase[] 是沿进度均分的色标，弧色在相邻两色之间线性插值，
     * 所以进度走到哪里颜色就平滑过渡到哪里，不会在某个百分比上突然跳色。
     * phase_count = 0 时全程用 accent。
     *
     * 注意颜色只跟"已走的进度"有关，与状态无关（只有 ERROR 会立刻转红）：
     * 即便调用方一上来就 set_state(DONE) + set_progress(100)，弧也会从 0 扫到 100%，
     * 把紫→青→绿走完，对勾和加粗要等进度到位才出现。最后一色通常填 accent。
     */
    lv_color_t phase[LOADING_RING_PHASE_MAX];
    uint8_t    phase_count;

    const char *center_symbol;   /* 圆心图标（LV_SYMBOL_*），NULL = 不画 */
    const lv_font_t *center_font; /* 圆心图标字体，NULL = LV_FONT_DEFAULT */
} loading_ring_cfg_t;

/**
 * @brief 创建圆环。返回的 lv_obj_t 负责生命周期，调用方只需摆位置。
 * @param cfg 为 NULL 时用内置默认配色（绿 / 暗紫 / 红）
 */
lv_obj_t *loading_ring_create(lv_obj_t *parent, const loading_ring_cfg_t *cfg);

/** @brief 设置目标进度 0..100（内部做平滑插值，进度更新是 5% 一跳也不会顿） */
void loading_ring_set_progress(lv_obj_t *ring, int percent);

/** @brief 切换状态：WORKING / DONE（整圈变粗提亮）/ ERROR（变红） */
void loading_ring_set_state(lv_obj_t *ring, loading_ring_state_t state);

/** @brief 当前实际显示进度 0..1000（插值之后的值，用于等动画真正走完） */
int loading_ring_get_progress(lv_obj_t *ring);

#ifdef __cplusplus
}
#endif
