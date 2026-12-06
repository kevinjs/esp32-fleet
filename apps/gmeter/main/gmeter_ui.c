/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "lvgl.h"
#include "bsp/esp-bsp.h"

#include "gmeter_config.h"
#include "gmeter_ui.h"

static const char *TAG = "gmeter.ui";

/* 屏幕与布局 */
#define UI_SIZE         466
#define UI_HALF         (UI_SIZE / 2)
#define BUBBLE_R        13
#define MOVE_R          140     /* 气泡最大偏移（对应满量程） */

/* 底部圆弧条：以屏幕中心为圆心，下半圆左右各 90° 为满量程 */
#define ARC_SIZE        410
#define ARC_W           12
#define ARC_BOTTOM_DEG  90      /* 6 点钟方向 */
#define ARC_HALF_SPAN   90      /* 单侧满量程跨过的角度 */

/* 颜色 */
#define COL_BG          0x000000
#define COL_RING        0x1E1E1E
#define COL_CROSS       0x2A2A2A
#define COL_IDLE        0x555555
#define COL_OK          0x2ECC71
#define COL_WARN        0xF1C40F
#define COL_DANGER      0xE74C3C

/* 地平仪配色 */
#define COL_SKY         0x1E5FA8
#define COL_GROUND      0x6B4423
#define COL_HORIZON     0xFFFFFF
#define COL_AIRCRAFT    0xFF8A3D
#define COL_LADDER      0xFFFFFF

/*
 * 固定外框（面板）配色：上蓝下棕、固定不转。
 * 比卡片的天/地各暗一档，模拟"外框在卡片前面、卡片照不到直射光"，
 * 两者有色差时才有内外两层的层次。
 */
#define COL_BEZEL_SKY    0x17497F
#define COL_BEZEL_GROUND 0x4E321A
#define COL_BEZEL_LINE   0xD8D8D8   /* 面板上固定的那条水平线 */

/* 分页：0 = 地平仪，1 = 气泡 G 值（与原界面一致） */
#define UI_PAGE_COUNT   2
#define UI_PAGE_ADI     0
#define UI_PAGE_BUBBLE  1
#define UI_PAGE_DOT_Y   202     /* 指示点相对屏幕中心的 y 偏移（正值向下） */
#define UI_PAGE_DOT_GAP 18

static lv_obj_t *s_hint;
static lv_obj_t *s_bubble;
static lv_obj_t *s_val;
static lv_obj_t *s_unit;
static lv_obj_t *s_peak;
static lv_obj_t *s_state;
static lv_obj_t *s_arc_bg;
static lv_obj_t *s_arc_accel;
static lv_obj_t *s_arc_brake;
static lv_obj_t *s_road;
static lv_obj_t *s_turn;

/* 分页与地平仪 */
static lv_obj_t *s_pager;
static lv_obj_t *s_page_adi;
static lv_obj_t *s_page_bubble;
static lv_obj_t *s_adi;        /* 自绘地平仪（天地 + 梯子 + 刻度 + 飞机符号） */
#if GMETER_ADI_SHOW_PR
static lv_obj_t *s_adi_pr;     /* "P +12  R -8"，默认关闭 */
#endif
static lv_obj_t *s_dots[UI_PAGE_COUNT];

/* 平滑后的姿态（绘制回调与定时器同在 LVGL 任务里，无需加锁） */
static float s_adi_roll;
static float s_adi_pitch;
static float s_adi_slip;

/* 地平仪单帧绘制耗时统计（每约 5 秒打一条日志，用来看 30fps 还有多少余量） */
static uint32_t s_adi_draw_cnt;
static int64_t s_adi_draw_us;

/* 临时分段计时：0 天地 1 外框弧 2 滚转刻度 3 俯仰梯 4 阴影贴图 5 高光弧 6 其余 */
#define ADI_PROFILE 1
#define ADI_PROF_SEG 7
static int64_t s_prof_t0;
static int64_t s_prof_acc[ADI_PROFILE ? ADI_PROF_SEG : 1];
static int64_t s_adi_rep_t0;
static inline void adi_prof_mark(int i)
{
    if (!ADI_PROFILE) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    s_prof_acc[i] += now - s_prof_t0;
    s_prof_t0 = now;
}

static float s_peak_mag;
static float s_bx, s_by;      /* 平滑后的气泡偏移（px） */
static float s_vert_avg;      /* 垂直方向加速度的平滑值（路面强度） */
static int32_t s_red_ms;      /* 高加速度已持续的时间（ms） */

static gmeter_ui_data_t s_snap;
static portMUX_TYPE s_snap_mux = portMUX_INITIALIZER_UNLOCKED;

/* -------------------------------------------------------------------------- */

void gmeter_ui_post(const gmeter_ui_data_t *data)
{
    if (data == NULL) {
        return;
    }
    taskENTER_CRITICAL(&s_snap_mux);
    s_snap = *data;
    taskEXIT_CRITICAL(&s_snap_mux);
}

void gmeter_ui_set_hint(const char *text)
{
    if (s_hint == NULL || text == NULL) {
        return;
    }
    if (bsp_display_lock(200) != ESP_OK) {
        return;
    }
    lv_label_set_text(s_hint, text);
    bsp_display_unlock();
}

static lv_obj_t *make_obj(lv_obj_t *parent, int w, int h, uint32_t color, int radius)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_set_scroll_dir(obj, LV_DIR_NONE);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    return obj;
}

/** @brief 创建一个只画指示段的圆弧（背景弧透明、不响应点击、无旋钮）。 */
static lv_obj_t *make_indicator_arc(lv_obj_t *parent, uint32_t color)
{
    lv_obj_t *arc = lv_arc_create(parent);
    lv_obj_set_size(arc, ARC_SIZE, ARC_SIZE);
    lv_obj_center(arc);
    lv_obj_set_clickable(arc, false);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_obj_set_style_arc_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, ARC_W, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, lv_color_hex(color), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_arc_set_angles(arc, ARC_BOTTOM_DEG, ARC_BOTTOM_DEG);
    return arc;
}

/* -------------------------------------------------------------------------- */
/*  地平仪                                                                     */
/* -------------------------------------------------------------------------- */

#define ADI_DEG2RAD   0.017453292519943295f
#define ADI_PI        3.14159265358979323846f
#define ADI_FILL_L    700.0f    /* 天地填充使用的半长，足够盖住整块屏幕 */

/*
 * 俯仰梯的刻度半长（px，视窗半径 186）。
 * 标准姿态仪是"固定规格长度"，只在靠近圆边时才被圆切掉，
 * 不能按弦长等比缩短（那样轮廓会变成椭圆）。
 *   每 20° → 长；每 10° → 中长（带数字）；其余 5° → 短；
 *   0° 地平线最长，按圆弦长取比例。
 *
 * 当前尺寸 = 上一版 × 2/3（累计约为原始规格的 1/3），数字间距同比缩放。
 */
#define ADI_LADDER_LONG    49.0f   /* 74 → 49 */
#define ADI_LADDER_MID     31.0f   /* 46 → 31 */
#define ADI_LADDER_SHORT   15.0f   /* 23 → 15 */
#define ADI_LADDER_NUM_GAP 11.0f   /* 16 → 11（数字与刻度线端点的间距） */
/* 数字中心距内圆边缘的最小留白：小于它就会画到固定外框上（穿模） */
#define ADI_LADDER_NUM_MARGIN 18.0f

/** 浮点 → 精确坐标（本工程没开 LV_USE_FLOAT，坐标是整型） */
static inline lv_value_precise_t adi_px(float v)
{
    return (lv_value_precise_t)v;
}

static void adi_tri(lv_layer_t *layer, float x0, float y0, float x1, float y1,
                    float x2, float y2, uint32_t color)
{
    lv_draw_triangle_dsc_t dsc;
    lv_draw_triangle_dsc_init(&dsc);
    dsc.color = lv_color_hex(color);
    dsc.opa = LV_OPA_COVER;
    dsc.p[0].x = adi_px(x0);
    dsc.p[0].y = adi_px(y0);
    dsc.p[1].x = adi_px(x1);
    dsc.p[1].y = adi_px(y1);
    dsc.p[2].x = adi_px(x2);
    dsc.p[2].y = adi_px(y2);
    lv_draw_triangle(layer, &dsc);
}

static void adi_line(lv_layer_t *layer, float x0, float y0, float x1, float y1,
                     uint32_t color, int32_t width, lv_opa_t opa)
{
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color = lv_color_hex(color);
    dsc.width = width;
    dsc.opa = opa;
    dsc.round_start = 1;
    dsc.round_end = 1;
    dsc.p1.x = adi_px(x0);
    dsc.p1.y = adi_px(y0);
    dsc.p2.x = adi_px(x1);
    dsc.p2.y = adi_px(y1);
    lv_draw_line(layer, &dsc);
}

/**
 * @brief 画一条圆环（或圆弧段）；a0/a1 为 0~360，整圈传 0/360。
 *
 * LVGL 的 arc 只有实心圆环，没有径向渐变，所以"柔和阴影"由多条
 * 不同半径、不同不透明度的细环叠出来。
 */
static void adi_arc(lv_layer_t *layer, float cx, float cy, float r_out, float w,
                    float a0, float a1, uint32_t color, lv_opa_t opa)
{
    lv_draw_arc_dsc_t dsc;
    lv_draw_arc_dsc_init(&dsc);
    dsc.color = lv_color_hex(color);
    dsc.opa = opa;
    dsc.width = (int32_t)(w + 0.5f);
    dsc.center.x = adi_px(cx);
    dsc.center.y = adi_px(cy);
    dsc.radius = (uint16_t)(r_out + 0.5f);
    dsc.start_angle = (lv_value_precise_t)a0;
    dsc.end_angle = (lv_value_precise_t)a1;
    lv_draw_arc(layer, &dsc);
}

/*
 * 内圈投影的贴图（A8：只有 alpha，颜色由 recolor 决定）。
 *
 * 为什么不用 arc 叠渐变：LVGL 的软件 arc 开销与**包围盒面积**成正比
 * （半径 R 的 arc ≈ 4R² 次逐像素半径判定 + 抗锯齿），
 * 9 条半径 186 的 arc ≈ 125 万次像素运算/帧，30fps 直接被拖垮。
 * 这张贴图启动时算一次，每帧只做一次纯色 alpha 填充（372×372 = 13.8 万
 * 像素，没有开方、没有角度判定），比 1 条 arc 还便宜，而且渐变更细腻。
 *
 * LVGL 内置内存池只有 64KB（LV_MEM_SIZE），装不下 138KB，所以直接从
 * ESP 堆按 PSRAM 申请。
 */
static lv_image_dsc_t s_adi_shadow;    /* .data == NULL → 申请失败，本帧跳过阴影 */

static void adi_shadow_build(void)
{
    const int32_t size = GMETER_ADI_R * 2;
    const size_t bytes = (size_t)size * (size_t)size;

    uint8_t *buf = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        ESP_LOGW(TAG, "ADI 阴影贴图申请失败，本版不画内圈投影");
        return;
    }

    const float r_edge = (float)GMETER_ADI_R;
    const float band = (float)GMETER_ADI_SHADOW_BAND;
    const float r_in = r_edge - band;

    for (int32_t y = 0; y < size; y++) {
        for (int32_t x = 0; x < size; x++) {
            const float dx = (float)x + 0.5f - r_edge;
            const float dy = (float)y + 0.5f - r_edge;
            const float r = sqrtf(dx * dx + dy * dy);
            float a = 0.0f;

            if (r >= r_in && r <= r_edge) {
                const float t = (r - r_in) / band;      /* 0 = 内沿，1 = 贴外框 */
                a = t * t;                              /* 平方衰减，更接近投影 */
                const float up = (r > 1.0f) ? (-dy / r) : 0.0f;  /* 12 点为 +1 */
                if (up > 0.0f) {
                    a *= 1.0f + GMETER_ADI_SHADOW_TOP_GAIN * up;
                }
                a *= (float)GMETER_ADI_SHADOW_OPA;
                if (a > 255.0f) {
                    a = 255.0f;
                }
            }
            buf[(size_t)y * (size_t)size + (size_t)x] = (uint8_t)a;
        }
    }

    s_adi_shadow.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_adi_shadow.header.cf = LV_COLOR_FORMAT_A8;
    s_adi_shadow.header.w = (uint16_t)size;
    s_adi_shadow.header.h = (uint16_t)size;
    s_adi_shadow.header.stride = (uint16_t)size;
    s_adi_shadow.data_size = (uint32_t)bytes;
    s_adi_shadow.data = buf;

    ESP_LOGI(TAG, "ADI 阴影贴图 %ldx%ld, %u B", (long)size, (long)size, (unsigned)bytes);
}

/**
 * @brief 地平仪整帧自绘
 *
 * 坐标全部以视窗圆心为原点手算：地平线方向 u=(cos roll, sin roll)，
 * 天空法线 n=(sin roll, -cos roll)（屏幕 y 向下，所以 n 的 y 取负才是"上"）。
 * 天地用两个超大三角形拼半平面（矩形没法旋转），超出视窗圆的部分由随后的
 * 黑环遮罩盖掉——LVGL 的裁剪只有矩形，圆裁剪只能这么做。
 */
static void adi_draw_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_DRAW_MAIN) {
        return;
    }
    lv_layer_t *layer = lv_event_get_layer(event);
    lv_obj_t *obj = lv_event_get_target_obj(event);
    const int64_t t_draw0 = esp_timer_get_time();
    s_prof_t0 = t_draw0;

    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    const float cx = (float)coords.x1 + (float)UI_HALF;
    const float cy = (float)coords.y1 + (float)UI_HALF;

    const float rad = s_adi_roll * ADI_DEG2RAD;
    const float sr = sinf(rad);
    const float cr = cosf(rad);

    /*
     * IMU 轴向：+X = 屏幕上方，+Y = 屏幕**左方**（右手系 X×Y=Z，+Z 朝屏幕外）。
     * gmeter_attitude 的 roll = atan2(ny, nx)。屏幕坐标 y 向下，于是：
     *   指向天空的单位向量 n = (-sin r, -cos r)    r = 0 → (0,-1) 正上方
     *   地平线方向       u = ( cos r, -sin r)    与 n 垂直，r = 0 → (1,0) 水平
     * 左滚（屏幕内逆时针，r < 0）→ n 偏右上 → 天空在右、分界线左端上翘；
     * 右滚（r > 0）→ 天空在左上、右端上翘。与真地平仪一致。
     */
    const float ux = cr;            /* 地平线方向 */
    const float uy = -sr;
    const float nx = -sr;           /* 指向天空，与 u 垂直 */
    const float ny = -cr;

    /*
     * 座舱模型：屏幕法线指向人脸，所以"屏幕朝上"= 脸朝下 = **机头下俯**。
     * s_adi_pitch 的约定是"屏幕朝上为正"，跟抬头角反号，这里换成抬头角：
     *   up > 0 → 机头上仰 → 地平线沿 -n（屏幕向下）平移 → 天空变大。
     */
    const float up_deg = -s_adi_pitch;
    const float pitch_off = up_deg * GMETER_ADI_PX_PER_DEG;
    const float px0 = cx - nx * pitch_off;
    const float py0 = cy - ny * pitch_off;

    const float l = ADI_FILL_L;
    const float ax = px0 - ux * l, ay = py0 - uy * l;
    const float bx = px0 + ux * l, by = py0 + uy * l;

    /* 天空：地平线两侧各沿法线抬 2L，两个三角形拼成一个大四边形 */
    adi_tri(layer, ax, ay, bx, by, ax + nx * 2.0f * l, ay + ny * 2.0f * l, COL_SKY);
    adi_tri(layer, bx, by, bx + nx * 2.0f * l, by + ny * 2.0f * l,
            ax + nx * 2.0f * l, ay + ny * 2.0f * l, COL_SKY);

    /* 地面 */
    adi_tri(layer, ax, ay, bx, by, ax - nx * 2.0f * l, ay - ny * 2.0f * l, COL_GROUND);
    adi_tri(layer, bx, by, bx - nx * 2.0f * l, by - ny * 2.0f * l,
            ax - nx * 2.0f * l, ay - ny * 2.0f * l, COL_GROUND);

    /*
     * 固定外框（面板）：内沿 GMETER_ADI_R，外沿要盖到屏幕四角之外
     * （角点到圆心的距离是 233×1.414≈330，所以外半径取 1.5×UI_HALF），
     * 否则四个角会露出天/地颜色。
     *
     * 面板本身涂成"上蓝下棕"，这是**固定不动**的：它属于仪表外壳，
     * 色彩以屏幕为基准分成上下两半，不随姿态旋转 —— 卡片转起来以后，
     * 窗外那块蓝/棕和窗内卡片的蓝/棕对不上，正好被内圈阴影（见下）吃掉，
     * 飞机滚转时才有"球面卡在外框后面转"的观感。
     * 亮度比卡片低一档，读起来就是"在后面、照不到光"的那一层。
     */
    adi_prof_mark(0);

    const float bez_out = (float)UI_HALF * 1.5f;
    const float bez_w = bez_out - (float)GMETER_ADI_R;
    adi_arc(layer, cx, cy, bez_out, bez_w, 180.0f, 360.0f, COL_BEZEL_SKY, LV_OPA_COVER);
    adi_arc(layer, cx, cy, bez_out, bez_w, 0.0f, 180.0f, COL_BEZEL_GROUND, LV_OPA_COVER);

    /*
     * 面板上固定的地平线：只画在窗外的环带上（窗口本身有卡片自己的地平线）。
     * 这是"外框"唯一的姿态提示，而且永远水平，与卡片转不转无关。
     */
    adi_line(layer, 0.0f, cy, cx - (float)GMETER_ADI_R, cy, COL_BEZEL_LINE, 2, LV_OPA_60);
    adi_line(layer, cx + (float)GMETER_ADI_R, cy, (float)UI_SIZE, cy,
             COL_BEZEL_LINE, 2, LV_OPA_60);
    adi_prof_mark(1);

    /*
     * 滚转刻度：视窗外侧的环带，±60°，每 10° 一格，30/60 长格。
     * 传统仪表是"刻度盘随姿态转、指针固定不动"，所以刻度整体反向旋转 roll：
     *   ang = (bank − roll) × deg2rad − 90°
     * roll = +30 时，bank = +30 的那一格正好转到 12 点，被固定指针指着。
     * 这样刻度盘和天地盘是同向转的（真实仪表里它们本就是同一个盘）。
     */
    for (int bank = -GMETER_ADI_BANK_MAX; bank <= GMETER_ADI_BANK_MAX;
            bank += GMETER_ADI_BANK_TICK) {
        const float ang = ((float)bank - s_adi_roll) * ADI_DEG2RAD - ADI_PI / 2.0f;
        const float ca = cosf(ang);
        const float sa = sinf(ang);
        const int32_t outer = GMETER_ADI_R + 13;
        const int32_t inner = outer - ((bank % 30 == 0) ? 15 : 7);
        adi_line(layer, cx + ca * (float)outer, cy + sa * (float)outer,
                 cx + ca * (float)inner, cy + sa * (float)inner,
                 COL_HORIZON, (bank % 30 == 0) ? 3 : 2, (bank % 30 == 0) ? LV_OPA_COVER : LV_OPA_50);
    }

    adi_prof_mark(2);

    /* 俯仰梯 + 地平线 */
    const bool over = (fabsf(s_adi_roll) > (float)GMETER_ADI_BANK_MAX) ||
                      (fabsf(up_deg) > 30.0f);
    const uint32_t horizon_col = over ? COL_DANGER : COL_HORIZON;

    for (int deg = -GMETER_ADI_LADDER_MAX; deg <= GMETER_ADI_LADDER_MAX; deg += 5) {
        /* 世界角 deg 的刻度线，在屏幕上的偏移 = (deg - 抬头角) * 像素每度 */
        const float d = ((float)deg - up_deg) * GMETER_ADI_PX_PER_DEG;
        const float chord = (float)(GMETER_ADI_R * GMETER_ADI_R) - d * d;
        if (chord <= 4.0f) {
            continue;       /* 已经滚出视窗 */
        }
        const float half_chord = sqrtf(chord);

        /* 规格：长 / 中长 / 短；只有 10° 的整数倍才带数字 */
        float spec;
        int32_t width = 1;
        uint32_t col = COL_LADDER;
        lv_opa_t opa = LV_OPA_50;
        bool with_num = false;

        if (deg == 0) {
            spec = half_chord * 0.333f;     /* 地平线：最长，但只占圆宽的 1/6 */
            width = 2;
            col = horizon_col;
            opa = LV_OPA_COVER;
        } else if (deg % 20 == 0) {
            spec = ADI_LADDER_LONG;
            width = 2;
            opa = LV_OPA_70;
            with_num = true;
        } else if (deg % 10 == 0) {
            spec = ADI_LADDER_MID;
            width = 2;
            opa = LV_OPA_70;
            with_num = true;
        } else {
            spec = ADI_LADDER_SHORT;
        }

        /* 固定规格长度，只有贴到圆边时才被截断 */
        const float half_len = (spec < half_chord) ? spec : half_chord;
        const float lx = cx + nx * d;
        const float ly = cy + ny * d;
        adi_line(layer, lx - ux * half_len, ly - uy * half_len,
                 lx + ux * half_len, ly + uy * half_len, col, width, opa);

        if (with_num) {
            char num[4];
            snprintf(num, sizeof(num), "%d", (deg > 0) ? deg : -deg);

            lv_draw_label_dsc_t ldsc;
            lv_draw_label_dsc_init(&ldsc);
            ldsc.color = lv_color_hex(COL_LADDER);
            ldsc.opa = LV_OPA_70;
            ldsc.font = &lv_font_montserrat_14;
            ldsc.align = LV_TEXT_ALIGN_CENTER;
            ldsc.text = num;

            /*
             * 数字标在刻度线两端外侧（左右各一个，跟真实仪表一样不带正负号），
             * 但**不许越过内圆的安全半径**：刻度贴到圆边时数字会落到固定外框上，
             * 看起来像穿模。数字中心到圆心的距离是 sqrt(d² + off²)，
             * 令它 ≤ R - NUM_MARGIN 反解出允许的最大 off；
             * 若这个 off 已经压到刻度线端点（不够留白），干脆这个数字不画。
             */
            const float r_max = (float)GMETER_ADI_R - ADI_LADDER_NUM_MARGIN;
            const float room = r_max * r_max - d * d;
            float num_off = 0.0f;
            if (room > 0.0f) {
                num_off = half_len + ADI_LADDER_NUM_GAP;
                const float lim = sqrtf(room);
                if (num_off > lim) {
                    num_off = lim;
                }
            }

            if (num_off >= half_len + 4.0f) {
                for (int side = -1; side <= 1; side += 2) {
                    const float tx = lx + ux * ((float)side * num_off);
                    const float ty = ly + uy * ((float)side * num_off);
                    lv_area_t area = {
                        (lv_coord_t)(tx - 14.0f), (lv_coord_t)(ty - 9.0f),
                        (lv_coord_t)(tx + 14.0f), (lv_coord_t)(ty + 9.0f),
                    };
                    lv_draw_label(layer, &ldsc, &area);
                }
            }
        }
    }

    adi_prof_mark(3);

    /*
     * 高度差阴影（关键的一层）：真实姿态仪里，可动的球面卡沉在固定外框之下，
     * 外框内沿在卡片表面投出一圈投影，卡片越靠近边缘越暗 —— 这圈阴影同时
     * 把"旋转卡"和"固定框"的接缝藏掉，是立体感的来源。
     * 画在俯仰梯之后、飞机符号之前：梯子是印在卡片上的，同样要落进阴影里。
     */
    if (s_adi_shadow.data != NULL) {
        lv_draw_image_dsc_t idsc;
        lv_draw_image_dsc_init(&idsc);
        idsc.src = &s_adi_shadow;
        idsc.recolor = lv_color_hex(COL_BG);
        idsc.recolor_opa = LV_OPA_COVER;
        idsc.opa = LV_OPA_COVER;

        lv_area_t area = {
            (lv_coord_t)(cx - (float)GMETER_ADI_R), (lv_coord_t)(cy - (float)GMETER_ADI_R),
            (lv_coord_t)(cx + (float)GMETER_ADI_R - 1.0f),
            (lv_coord_t)(cy + (float)GMETER_ADI_R - 1.0f),
        };
        lv_draw_image(layer, &idsc, &area);
    }
    adi_prof_mark(4);

    /*
     * 外框内沿的倒角高光：只在上半圈（光从上方来）。
     * "上亮边 + 紧贴其内的暗影"这一对反差，就是外框比卡片高的视觉证据。
     * 只留这一条 arc（包围盒半个圆），开销约等于阴影贴图的两倍，可以接受。
     */
    adi_arc(layer, cx, cy, (float)GMETER_ADI_R + 1.5f, 3.0f,
            205.0f, 335.0f, 0xFFFFFF, (lv_opa_t)GMETER_ADI_LIP_TOP_OPA);
    adi_prof_mark(5);

    /* 固定飞机符号：中心 W 形，永远不随姿态转动 */
    const float wing = 62.0f;
    const float gap = 22.0f;
    const float drop = 12.0f;
    adi_line(layer, cx - wing, cy, cx - gap, cy, COL_AIRCRAFT, 5, LV_OPA_COVER);
    adi_line(layer, cx - gap, cy, cx, cy + drop, COL_AIRCRAFT, 5, LV_OPA_COVER);
    adi_line(layer, cx, cy + drop, cx + gap, cy, COL_AIRCRAFT, 5, LV_OPA_COVER);
    adi_line(layer, cx + gap, cy, cx + wing, cy, COL_AIRCRAFT, 5, LV_OPA_COVER);

    /*
     * 横滚指针：传统仪表里它固定在 12 点、永远与机翼垂直，跟着机身走动而不转动，
     * 由刻度盘反向转过来"喂"给它读数 —— 所以指针和中间的飞机符号之间不会有夹角。
     * 尖端朝外（向上）指向刻度内沿，外面套一层黑三角保证压在天地盘上也看得清。
     */
    const float ptr_tip = cy - ((float)GMETER_ADI_R + 4.0f);
    const float ptr_base = cy - ((float)GMETER_ADI_R - 14.0f);
    const float ptr_half = 9.0f;

    adi_tri(layer,   /* 描边 */
            cx, ptr_tip - 2.0f,
            cx - ptr_half - 2.0f, ptr_base + 2.0f,
            cx + ptr_half + 2.0f, ptr_base + 2.0f,
            COL_BG);

    adi_tri(layer,   /* 指针本体 */
            cx, ptr_tip,
            cx - ptr_half, ptr_base,
            cx + ptr_half, ptr_base,
            COL_HORIZON);

    /* 侧滑指示：视窗底部一条短轨 + 一个小球（球偏在哪边，就是往哪边被甩） */
    const float slip_y = cy + 150.0f;
    adi_line(layer, cx - (float)GMETER_ADI_SLIP_PX - 8.0f, slip_y,
             cx + (float)GMETER_ADI_SLIP_PX + 8.0f, slip_y, COL_IDLE, 3, LV_OPA_60);

    lv_draw_rect_dsc_t ball;
    lv_draw_rect_dsc_init(&ball);
    ball.radius = LV_RADIUS_CIRCLE;
    ball.bg_color = lv_color_hex(COL_HORIZON);
    ball.bg_opa = LV_OPA_COVER;
    const float sbx = cx + s_adi_slip * (float)GMETER_ADI_SLIP_PX;
    lv_area_t ball_area = {
        (lv_coord_t)(sbx - 5.0f), (lv_coord_t)(slip_y - 5.0f),
        (lv_coord_t)(sbx + 5.0f), (lv_coord_t)(slip_y + 5.0f),
    };
    lv_draw_rect(layer, &ball, &ball_area);
    adi_prof_mark(6);

    s_adi_draw_us += esp_timer_get_time() - t_draw0;
    s_adi_draw_cnt++;
}

/* -------------------------------------------------------------------------- */
/*  分页                                                                       */
/* -------------------------------------------------------------------------- */

/** @brief 与视口等大的透明页，自身不滚动，手势交给 pager */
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
    return page;
}

static void dots_update(int page)
{
    if (s_dots[0] == NULL) {
        return;         /* 指示点还没创建（初始化过程中收到滚动事件） */
    }
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        lv_obj_set_style_bg_color(s_dots[i],
                                  lv_color_hex(i == page ? 0xFFFFFF : COL_IDLE), 0);
    }
}

static void on_pager_scroll_end(lv_event_t *event)
{
    (void)event;
    const int32_t x = lv_obj_get_scroll_x(s_pager);
    int page = (x + UI_SIZE / 2) / UI_SIZE;
    if (page < 0) {
        page = 0;
    } else if (page >= UI_PAGE_COUNT) {
        page = UI_PAGE_COUNT - 1;
    }
    const int32_t target = page * UI_SIZE;
    if (x != target) {
        lv_obj_scroll_to_x(s_pager, target, LV_ANIM_ON);
    }
    dots_update(page);
}

/* -------------------------------------------------------------------------- */

static void ui_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    gmeter_ui_data_t d;
    taskENTER_CRITICAL(&s_snap_mux);
    d = s_snap;
    taskEXIT_CRITICAL(&s_snap_mux);

    /* 坐标映射：纵向(前后) → 屏幕上下，横向 → 屏幕左右 */
    const float long_a = d.lin[GMETER_UI_AXIS_LONG] * GMETER_UI_LONG_SIGN;
    const float lat_a = d.lin[GMETER_UI_AXIS_LAT] * GMETER_UI_LAT_SIGN;

    float tx = lat_a * GMETER_UI_SCALE_PX_PER_MPS2;
    float ty = -long_a * GMETER_UI_SCALE_PX_PER_MPS2;

    /* 限幅到圆内，避免超量程时气泡飞出屏幕 */
    const float len = sqrtf(tx * tx + ty * ty);
    if (len > (float)MOVE_R) {
        tx *= (float)MOVE_R / len;
        ty *= (float)MOVE_R / len;
    }

    /* 轻量平滑，让气泡移动不抖 */
    s_bx += 0.40f * (tx - s_bx);
    s_by += 0.40f * (ty - s_by);

    /*
     * 注意：气泡在创建时用的是 lv_obj_align(LV_ALIGN_CENTER)，此后
     * lv_obj_set_x/y 的取值是「相对中心」的偏移，不能用屏幕绝对坐标（会跑到屏幕外）。
     * 这里统一用 lv_obj_align 的中心相对定位。
     */
    lv_obj_align(s_bubble, LV_ALIGN_CENTER, (int32_t)s_bx, (int32_t)s_by);

    /*
     * 气泡颜色：红色需要"持续 200ms 超过 5 m/s²"，避免过坑的单次脉冲就闪红；
     * 低于阈值后按 2 倍速度回落。
     */
    if (d.mag >= GMETER_UI_RED_MPS2) {
        s_red_ms += 33;
    } else {
        s_red_ms -= 66;
        if (s_red_ms < 0) {
            s_red_ms = 0;
        }
    }

    uint32_t bubble_col = COL_OK;
    if (s_red_ms >= GMETER_UI_RED_HOLD_MS) {
        bubble_col = COL_DANGER;
    } else if (d.mag >= GMETER_UI_YELLOW_MPS2) {
        bubble_col = COL_WARN;
    }
    lv_obj_set_style_bg_color(s_bubble, lv_color_hex(bubble_col), 0);
    lv_obj_set_style_shadow_color(s_bubble, lv_color_hex(bubble_col), 0);

    /*
     * 地平仪：roll/pitch 直接来自姿态解算（右倾 / 抬头为正）；
     * 侧滑用横向比力归一化，打满对应 GMETER_ADI_SLIP_SCALE_G 个 g。
     */
    s_adi_roll = d.roll;
    s_adi_pitch = d.pitch;

    float slip_target = lat_a / 9.80665f / GMETER_ADI_SLIP_SCALE_G;
    if (slip_target > 1.0f) {
        slip_target = 1.0f;
    } else if (slip_target < -1.0f) {
        slip_target = -1.0f;
    }
    s_adi_slip += 0.25f * (slip_target - s_adi_slip);

#if GMETER_ADI_SHOW_PR
    char abuf[32];
    /* 显示抬头角（负 pitch）与滚转角，跟地平仪画面同号 */
    snprintf(abuf, sizeof(abuf), "P %+.0f  R %+.0f", (double)(-d.pitch), (double)d.roll);
    lv_label_set_text(s_adi_pr, abuf);
#endif
    lv_obj_invalidate(s_adi);

    /* 数值 */
    char buf[24];
    snprintf(buf, sizeof(buf), "%.1f", (double)d.mag);
    lv_label_set_text(s_val, buf);

    /* 峰值 */
    if (d.mag > s_peak_mag) {
        s_peak_mag = d.mag;
    }
    snprintf(buf, sizeof(buf), "MAX %.1f", (double)s_peak_mag);
    lv_label_set_text(s_peak, buf);

    /*
     * 底部圆弧条：从 6 点钟方向（90°）向两侧生长，
     * 加速 → 绿色向右（角度递减），刹车 → 红色向左（角度递增），
     * 单侧满量程扫过 90°，即左右各占半个下半圆。
     */
    float span = 0.0f;
    const char *state = "IDLE";

    if (long_a > GMETER_UI_STATE_MPS2) {
        state = "ACCEL";
        span = long_a / GMETER_UI_FULL_SCALE_MPS2 * (float)ARC_HALF_SPAN;
    } else if (long_a < -GMETER_UI_STATE_MPS2) {
        state = "BRAKE";
        span = -long_a / GMETER_UI_FULL_SCALE_MPS2 * (float)ARC_HALF_SPAN;
    }
    if (span > (float)ARC_HALF_SPAN) {
        span = (float)ARC_HALF_SPAN;
    }

    /* 加速弧：90-span → 90（顺时针方向即右半边） */
    lv_arc_set_angles(s_arc_accel,
                      (lv_value_precise_t)(ARC_BOTTOM_DEG - (long_a > 0 ? span : 0)),
                      (lv_value_precise_t)ARC_BOTTOM_DEG);
    /* 刹车弧：90 → 90+span（左半边） */
    lv_arc_set_angles(s_arc_brake,
                      (lv_value_precise_t)ARC_BOTTOM_DEG,
                      (lv_value_precise_t)(ARC_BOTTOM_DEG + (long_a < 0 ? span : 0)));

    lv_label_set_text(s_state, state);

    /* 垂直/路面通道：平滑后的垂直加速度幅值（非负，所以用普通进度条） */
    const float vert = fabsf(d.lin[GMETER_UI_AXIS_VERT]);
    s_vert_avg += 0.10f * (vert - s_vert_avg);

    int32_t road_pct = (int32_t)(s_vert_avg / GMETER_UI_ROAD_FULL_MPS2 * 100.0f);
    if (road_pct > 100) {
        road_pct = 100;
    }
    lv_bar_set_value(s_road, road_pct, LV_ANIM_OFF);

    uint32_t road_col = 0x00BCD4; /* 青色：路面平稳 */
    if (road_pct > 70) {
        road_col = COL_DANGER;
    } else if (road_pct > 40) {
        road_col = COL_WARN;
    }
    lv_obj_set_style_bg_color(s_road, lv_color_hex(road_col), LV_PART_INDICATOR);

    /* 转向角速度（绕 Z） */
    snprintf(buf, sizeof(buf), "TURN %+.0f dps", (double)d.gyro[2]);
    lv_label_set_text(s_turn, buf);

    /* 每 150 帧（约 5 秒）汇报一次地平仪绘制耗时，30fps 的单帧预算只有 33 ms */
    if (s_adi_draw_cnt >= 150) {
        const double n = (double)s_adi_draw_cnt * 1000.0;
        const int64_t now = esp_timer_get_time();
        if (s_adi_rep_t0 == 0) {
            s_adi_rep_t0 = now - 1000000;
        }
        const double rate = (double)s_adi_draw_cnt * 1000000.0 /
                            (double)(now - s_adi_rep_t0 + 1);
        s_adi_rep_t0 = now;
        ESP_LOGI(TAG, "ADI %.2f ms/次, %.0f 次/s | 天地 %.2f 外框 %.2f 刻度 %.2f "
                 "梯子 %.2f 阴影 %.2f 高光 %.2f 其它 %.2f",
                 (double)s_adi_draw_us / n, rate,
                 (double)s_prof_acc[0] / n, (double)s_prof_acc[1] / n,
                 (double)s_prof_acc[2] / n, (double)s_prof_acc[3] / n,
                 (double)s_prof_acc[4] / n, (double)s_prof_acc[5] / n,
                 (double)s_prof_acc[6] / n);
        s_adi_draw_cnt = 0;
        s_adi_draw_us = 0;
        for (int i = 0; i < ADI_PROF_SEG; i++) {
            s_prof_acc[i] = 0;
        }
    }
}

/* -------------------------------------------------------------------------- */

esp_err_t gmeter_ui_start(void)
{
    lv_display_t *disp = bsp_display_start();
    if (disp == NULL) {
        ESP_LOGE(TAG, "bsp_display_start failed");
        return ESP_FAIL;
    }

    if (bsp_display_lock(1000) != ESP_OK) {
        ESP_LOGE(TAG, "failed to lock LVGL");
        return ESP_FAIL;
    }

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_scroll_dir(scr, LV_DIR_NONE);
    lv_obj_set_style_bg_color(scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    /* 内圈投影贴图：启动时算一次，之后每帧只做一次 alpha 填充 */
    adi_shadow_build();

    /* ---- 分页容器：横向 flex，一页一屏，松手吸附 ---- */
    s_pager = lv_obj_create(scr);
    lv_obj_set_size(s_pager, UI_SIZE, UI_SIZE);
    lv_obj_center(s_pager);
    lv_obj_set_style_bg_opa(s_pager, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_pager, 0, 0);
    lv_obj_set_style_radius(s_pager, 0, 0);
    lv_obj_set_style_pad_all(s_pager, 0, 0);
    /* 项目间距不清零时，第 2 页会整体右移一个间距 */
    lv_obj_set_style_pad_column(s_pager, 0, 0);
    lv_obj_set_style_pad_row(s_pager, 0, 0);
    lv_obj_set_flex_flow(s_pager, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_pager, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(s_pager, LV_DIR_HOR);
    lv_obj_set_scrollbar_mode(s_pager, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_snap_x(s_pager, LV_SCROLL_SNAP_START);
    lv_obj_add_event_cb(s_pager, on_pager_scroll_end, LV_EVENT_SCROLL_END, NULL);

    s_page_adi = page_create(s_pager);
    s_page_bubble = page_create(s_pager);

    /* ---------- 第 0 页：地平仪 ---------- */
    s_adi = lv_obj_create(s_page_adi);
    lv_obj_set_size(s_adi, UI_SIZE, UI_SIZE);
    lv_obj_set_pos(s_adi, 0, 0);
    lv_obj_set_style_bg_opa(s_adi, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_adi, 0, 0);
    lv_obj_set_style_radius(s_adi, 0, 0);
    lv_obj_set_style_pad_all(s_adi, 0, 0);
    lv_obj_set_scrollable(s_adi, false);
    /* 天地、俯仰梯、滚转刻度、飞机符号全在绘制回调里画 */
    lv_obj_add_event_cb(s_adi, adi_draw_cb, LV_EVENT_DRAW_MAIN, NULL);

#if GMETER_ADI_SHOW_PR
    s_adi_pr = lv_label_create(s_page_adi);
    lv_obj_set_style_text_color(s_adi_pr, lv_color_hex(0xBBBBBB), 0);
    lv_obj_set_style_text_font(s_adi_pr, &lv_font_montserrat_16, 0);
    lv_label_set_text(s_adi_pr, "P +0  R +0");
    lv_obj_align(s_adi_pr, LV_ALIGN_CENTER, 0, UI_PAGE_DOT_Y - 26);
#endif

    /* ---------- 第 1 页：气泡 G 值 ---------- */
    /* 十字准线 */
    lv_obj_t *h_line = make_obj(s_page_bubble, 120, 1, COL_CROSS, 0);
    lv_obj_align(h_line, LV_ALIGN_CENTER, 0, 0);
    lv_obj_t *v_line = make_obj(s_page_bubble, 1, 120, COL_CROSS, 0);
    lv_obj_align(v_line, LV_ALIGN_CENTER, 0, 0);

    /* 中心点 */
    lv_obj_t *center_dot = make_obj(s_page_bubble, 6, 6, COL_CROSS, LV_RADIUS_CIRCLE);
    lv_obj_align(center_dot, LV_ALIGN_CENTER, 0, 0);

    /* 气泡 */
    s_bubble = make_obj(s_page_bubble, BUBBLE_R * 2, BUBBLE_R * 2, COL_OK, LV_RADIUS_CIRCLE);
    lv_obj_set_style_shadow_width(s_bubble, 16, 0);
    lv_obj_set_style_shadow_opa(s_bubble, LV_OPA_50, 0);
    lv_obj_set_style_shadow_spread(s_bubble, 2, 0);
    lv_obj_align(s_bubble, LV_ALIGN_CENTER, 0, 0);

    /* 峰值（顶部） */
    s_peak = lv_label_create(s_page_bubble);
    lv_obj_set_style_text_color(s_peak, lv_color_hex(0x888888), 0);
    lv_label_set_text(s_peak, "MAX 0.0");
    lv_obj_align(s_peak, LV_ALIGN_CENTER, 0, -150);

    /* 路面强度：顶部小进度条（垂直方向加速度的平滑值） */
    s_road = lv_bar_create(s_page_bubble);
    lv_obj_set_size(s_road, 120, 8);
    lv_bar_set_range(s_road, 0, 100);
    lv_bar_set_value(s_road, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_road, lv_color_hex(0x222222), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_road, lv_color_hex(0x00BCD4), LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_road, 4, LV_PART_MAIN);
    lv_obj_set_style_radius(s_road, 4, LV_PART_INDICATOR);
    lv_obj_align(s_road, LV_ALIGN_CENTER, 0, -172);

    lv_obj_t *road_label = lv_label_create(s_page_bubble);
    lv_obj_set_style_text_color(road_label, lv_color_hex(0x666666), 0);
    lv_label_set_text(road_label, "ROAD");
    lv_obj_align(road_label, LV_ALIGN_CENTER, 0, -192);

    /* 转向角速度（顶部下方） */
    s_turn = lv_label_create(s_page_bubble);
    lv_obj_set_style_text_color(s_turn, lv_color_hex(0x666666), 0);
    lv_label_set_text(s_turn, "TURN +0 dps");
    lv_obj_align(s_turn, LV_ALIGN_CENTER, 0, -120);

    /* 提示（标定中 / 就绪） */
    s_hint = lv_label_create(s_page_bubble);
    lv_obj_set_style_text_color(s_hint, lv_color_hex(0xAAAAAA), 0);
    lv_label_set_text(s_hint, "READY");
    lv_obj_align(s_hint, LV_ALIGN_CENTER, 0, -88);

    /* 大数值 */
    s_val = lv_label_create(s_page_bubble);
    lv_obj_set_style_text_color(s_val, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(s_val, &lv_font_montserrat_40, 0);
    lv_label_set_text(s_val, "0.0");
    lv_obj_align(s_val, LV_ALIGN_CENTER, 0, 92);

    /* 单位 */
    s_unit = lv_label_create(s_page_bubble);
    lv_obj_set_style_text_color(s_unit, lv_color_hex(0x777777), 0);
    lv_label_set_text(s_unit, "m/s2");
    lv_obj_align(s_unit, LV_ALIGN_CENTER, 0, 132);

    /* 状态 */
    s_state = lv_label_create(s_page_bubble);
    lv_obj_set_style_text_color(s_state, lv_color_hex(0x999999), 0);
    lv_label_set_text(s_state, "IDLE");
    lv_obj_align(s_state, LV_ALIGN_CENTER, 0, 155);

    /* 底部圆弧：背景弧（淡灰，下半圆）+ 加速弧（绿）+ 刹车弧（红） */
    s_arc_bg = lv_arc_create(s_page_bubble);
    lv_obj_set_size(s_arc_bg, ARC_SIZE, ARC_SIZE);
    lv_obj_center(s_arc_bg);
    lv_obj_set_clickable(s_arc_bg, false);
    lv_arc_set_bg_angles(s_arc_bg, 0, 180);
    lv_arc_set_angles(s_arc_bg, ARC_BOTTOM_DEG, ARC_BOTTOM_DEG);
    lv_obj_set_style_arc_width(s_arc_bg, ARC_W, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_arc_bg, lv_color_hex(0x1A1A1A), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_arc_bg, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_arc_bg, LV_OPA_TRANSP, LV_PART_KNOB);

    s_arc_accel = make_indicator_arc(s_page_bubble, COL_OK);
    s_arc_brake = make_indicator_arc(s_page_bubble, COL_DANGER);

    /* 外圈：最后创建才能压在两页之上；背景透明、不吃点击，手势照旧给 pager */
    lv_obj_t *ring = make_obj(scr, UI_SIZE - 16, UI_SIZE - 16, COL_BG, LV_RADIUS_CIRCLE);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ring, 2, 0);
    lv_obj_set_style_border_color(ring, lv_color_hex(COL_RING), 0);
    lv_obj_set_clickable(ring, false);
    lv_obj_center(ring);

    /* 分页指示点：固定贴在屏幕上，不随页面滑动 */
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        s_dots[i] = make_obj(scr, 8, 8, COL_IDLE, LV_RADIUS_CIRCLE);
        const int32_t dx = (i * 2 - (UI_PAGE_COUNT - 1)) * UI_PAGE_DOT_GAP / 2;
        lv_obj_align(s_dots[i], LV_ALIGN_CENTER, dx, UI_PAGE_DOT_Y);
    }
    dots_update(0);

    /* 30fps 刷新（在 LVGL 任务中执行） */
    lv_timer_create(ui_timer_cb, 33, NULL);

    bsp_display_unlock();

    ESP_LOGI(TAG, "UI ready (%dx%d)", UI_SIZE, UI_SIZE);
    return ESP_OK;
}
