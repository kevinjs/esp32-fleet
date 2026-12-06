/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "music_ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "cjk_font.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lvgl.h"
#include "ui_bg.h"
#include "volume_overlay.h"

#include "music_config.h"
#include "music_dlna.h"
#include "music_player.h"
#include "remote_image.h"

static const char *TAG = "music.ui";

#define UI_LOCK_MS      1000
/* 触摸控制器上电时会给出一次假触摸，界面刚出现的这段时间忽略点击 */
#define CLICK_GUARD_MS  800

#define TEXT_PX         20
#define SMALL_PX        14

static const lv_font_t *s_font_text = NULL;
static const lv_font_t *s_font_small = NULL;

static lv_obj_t *s_state = NULL;
static lv_obj_t *s_track = NULL;
static lv_obj_t *s_detail = NULL;
static lv_obj_t *s_time = NULL;
static lv_obj_t *s_button = NULL;
static lv_obj_t *s_button_label = NULL;
static uint32_t s_created_tick = 0;

/*
 * 样式缓存：refresh_timer_cb 每 200 ms 跑一次，而 lv_obj_set_style_* 是无条件
 * 让对象失效的。以前状态行颜色、按钮底色/透明度每 200 ms 都重设一遍 —— 于是
 * 中心那个按钮（连同它下面的封面）被周期性标脏重绘，看起来就是在"抽搐"。
 * 值没变就别碰，重绘次数直接归零。
 */
static uint32_t s_state_color = 0xFFFFFFFFu;    /* 0xFFFFFFFF = 还没设过 */
static int s_btn_px = -1;
static int s_btn_style = -1;                    /* bit0 可点、bit1 有封面 */
static lv_timer_t *s_timer_refresh = NULL;   /* 200ms 文字/进度刷新 */
static lv_timer_t *s_timer_spec = NULL;      /* 律动针长刷新（页面不可见时暂停） */

/* -------------------------------------------------------------------------- */

static void set_text_if_changed(lv_obj_t *label, const char *text)
{
    if (label == NULL) {
        return;
    }
    if (text == NULL) {
        text = "";
    }
    const char *current = lv_label_get_text(label);
    if (current != NULL && strcmp(current, text) == 0) {
        return;
    }
    lv_label_set_text(label, text);
}

static void format_time(char *buf, size_t len, uint32_t ms)
{
    const uint32_t total_s = ms / 1000;
    snprintf(buf, len, "%u:%02u", (unsigned)(total_s / 60), (unsigned)(total_s % 60));
}

/* -------------------------------------------------------------------------- */
/*  圆周律动：屏幕正中的一圈细针 + 屏幕边缘的圆弧进度条。                         */
/*                                                                           */
/*  两组东西都画在同一块自绘对象里（LV_EVENT_DRAW_MAIN），所以再密也不增加 LVGL    */
/*  对象（对象本身吃内部 RAM，这板子内部 RAM 很紧）：                             */
/*  · 针：只标脏"长度变化的那一段"（Δ 套筒），不是整根针，失效面积小 3~6 倍；        */
/*  · 弧：只在进度百分比真的变了才标脏变化的那一小段，成本可以忽略；               */
/*  · 角度由画线/画弧端点直接算，不依赖对象 transform 的失效规则，不会有残影。      */
/*                                                                           */
/*  几何：圆心 = 屏幕圆心 (233,233)，针根 r=81（贴着 150 px 封面盘外 6 px），      */
/*  针长 5~51（最外 r=132，不会压到上方曲目名和下方歌手行）；                     */
/*  进度弧 r=220、宽 4（物理圆边 233，留 13 px 余量）。                          */
/* -------------------------------------------------------------------------- */

#define SPEC_RING_R0    81      /* 针根半径：贴着中心 150 px 封面盘外留 6 px */
#define SPEC_BAR_W      4       /* 针宽 */
#define SPEC_BAR_MIN    5       /* 静音时几乎缩成一个点，和播放时的摆幅拉开差距 */
#define SPEC_BAR_MAX    51      /* 满能量长度：81 + 51 = 132，外沿与上一版一致 */
#define SPEC_ARC_R      220     /* 边缘进度弧半径 */
#define SPEC_ARC_W      4
#define SPEC_ARC_START  270     /* 12 点方向（LVGL 弧角度 0=3 点，顺时针） */

/*
 * 律动刷新策略（两种都实现，改这一行即可 A/B 对比）：
 *
 *   1 = 逐针标脏（默认）
 *       只有长度变了的针才标，脏区最小。32 根针最多 32 个脏区，压在
 *       LVGL 的脏区表（LV_INV_BUF_SIZE = 32）以内，不会被 join 成大块。
 *   0 = 整圈四条边条
 *       每帧固定 4 个脏区、写入连续，但每帧都要重画整个环带（约 118 KB），
 *       实测帧率掉到基本不可用，只在需要极端一致性时打开。
 */
#define SPEC_REFRESH_PER_NEEDLE  1

/* 专辑封面：中央封面盘直径 / 背后色雾边长 / 有封面时的播放键直径 */
#define ART_COVER_PX    150     /* 屏幕 466 的 32%：再大就会顶到针圈和曲目名 */
#define ART_WASH_PX     260
#define ART_BTN_PX      64
#define ART_WASH_SRC    24      /* 色雾先降到 24x24 再放大，等于做了一次模糊 */

static lv_obj_t *s_spec_ring = NULL;
static lv_color_t s_spec_col[MUSIC_SPEC_BANDS];
static uint8_t s_spec_len[MUSIC_SPEC_BANDS];        /* 当前长度（px），画的时候直接用 */
static int s_spec_cx = 0;                           /* 屏幕圆心 */
static int s_spec_cy = 0;
static int s_arc_percent = -1;                      /* 上一次画的进度，-1 = 还没画过 */
static uint32_t s_art_quiet_until = 0;              /* 换封面后的一小段静默期（ms） */

/* 专辑封面：色雾层 + 中央封面盘（固定尺寸的圆形容器 + 里面的图片） */
static lv_obj_t *s_art_bg = NULL;
static lv_obj_t *s_art_clip = NULL;
static lv_obj_t *s_art_cover = NULL;
static lv_image_dsc_t s_wash_dsc;
static uint8_t *s_wash_buf = NULL;                  /* ARGB8888，PSRAM */
static uint8_t s_wash_small[ART_WASH_SRC * ART_WASH_SRC * 3];
static const lv_image_dsc_t *s_art_src = NULL;      /* 当前显示的封面（NULL = 没有） */
static uint32_t s_art_gen = 0;

/**
 * @brief 律动层圆心（绝对坐标）。
 *
 * 合并进分页容器后整页会横向平移（第 1 页在 x=+466），所以圆心不能写死成
 * "屏幕中心"，每次从对象实际位置取 —— 否则滑动过程中针圈会钉在原地不动。
 */
static void spec_sync_center(void)
{
    if (s_spec_ring == NULL) {
        return;
    }
    lv_area_t c;
    lv_obj_get_coords(s_spec_ring, &c);
    s_spec_cx = (c.x1 + c.x2 + 1) / 2;
    s_spec_cy = (c.y1 + c.y2 + 1) / 2;
}

#if SPEC_REFRESH_PER_NEEDLE
/** @brief 第 i 根针从 lo 长到 hi 这一段的方框（含针宽），斜着放也一定装得下 */
static void spec_seg_box(int i, int lo, int hi, lv_area_t *box)
{
    spec_sync_center();
    const float a = (float)i * (2.0f * (float)M_PI / (float)MUSIC_SPEC_BANDS);
    const float rc = (float)SPEC_RING_R0 + (float)(lo + hi) * 0.5f;  /* 这段的中点半径 */
    const int bx = s_spec_cx + (int)(rc * sinf(a));
    const int by = s_spec_cy - (int)(rc * cosf(a));
    const int half = (hi - lo + SPEC_BAR_W) / 2 + 2;

    lv_area_set(box, bx - half, by - half, bx + half, by + half);
}
#endif

#if !SPEC_REFRESH_PER_NEEDLE
/**
 * @brief 用"四条边条"标脏整个针环。
 *
 * 四条边条正好是"环带挖掉中心方框"的形状：中心方框取 r_in = 77（> 封面盘半径），
 * 封面和按钮永远不被重绘；一帧只有 4 个脏区、写入连续。
 */
static void spec_ring_invalidate(void)
{
    if (s_spec_ring == NULL) {
        return;
    }
    spec_sync_center();

    const int r_out = SPEC_RING_R0 + SPEC_BAR_MAX + 3;   /* 132 + 圆头余量 */
    const int r_in = SPEC_RING_R0 - 4;                   /* 77：针根圆头也不会越界 */
    const int cx = s_spec_cx;
    const int cy = s_spec_cy;

    lv_area_t a;
    lv_area_set(&a, cx - r_out, cy - r_out, cx + r_out, cy - r_in);     /* 上 */
    lv_obj_invalidate_area(s_spec_ring, &a);
    lv_area_set(&a, cx - r_out, cy + r_in, cx + r_out, cy + r_out);     /* 下 */
    lv_obj_invalidate_area(s_spec_ring, &a);
    lv_area_set(&a, cx - r_out, cy - r_in, cx - r_in, cy + r_in);       /* 左 */
    lv_obj_invalidate_area(s_spec_ring, &a);
    lv_area_set(&a, cx + r_in, cy - r_in, cx + r_out, cy + r_in);       /* 右 */
    lv_obj_invalidate_area(s_spec_ring, &a);
}

/**
 * @brief 标脏整圈进度弧（同样用四条边条，避免端点圆帽留下残迹）。
 *
 * 以前只标 prev → percent 那一段矩形：圆头端点、抗锯齿边缘常常落在框外，
 * 进度每走一格就在边缘留一点旧色，看起来"断断续续"。整圈重画让它永远是
 * 一次连续写入，代价只有 4 个窄条。
 */
static void spec_arc_invalidate(void)
{
    if (s_spec_ring == NULL) {
        return;
    }
    spec_sync_center();

    const int r_out = SPEC_ARC_R + SPEC_ARC_W / 2 + 3;
    const int r_in = SPEC_ARC_R - SPEC_ARC_W / 2 - 3;
    const int cx = s_spec_cx;
    const int cy = s_spec_cy;

    lv_area_t a;
    lv_area_set(&a, cx - r_out, cy - r_out, cx + r_out, cy - r_in);
    lv_obj_invalidate_area(s_spec_ring, &a);
    lv_area_set(&a, cx - r_out, cy + r_in, cx + r_out, cy + r_out);
    lv_obj_invalidate_area(s_spec_ring, &a);
    lv_area_set(&a, cx - r_out, cy - r_in, cx - r_in, cy + r_in);
    lv_obj_invalidate_area(s_spec_ring, &a);
    lv_area_set(&a, cx + r_in, cy - r_in, cx + r_out, cy + r_in);
    lv_obj_invalidate_area(s_spec_ring, &a);
}
#endif   /* !SPEC_REFRESH_PER_NEEDLE */

/** @brief 画一圈针 + 边缘进度弧 */
static void spec_draw_cb(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    spec_sync_center();         /* 滑动过程中页在移动，圆心每帧都要重取 */

    for (int i = 0; i < MUSIC_SPEC_BANDS; i++) {
        const float a = (float)i * (2.0f * (float)M_PI / (float)MUSIC_SPEC_BANDS);
        const float sa = sinf(a);
        const float ca = cosf(a);
        const float r_in = (float)SPEC_RING_R0;
        const float r_out = (float)SPEC_RING_R0 + (float)s_spec_len[i];

        lv_draw_line_dsc_t dsc;
        lv_draw_line_dsc_init(&dsc);
        dsc.color = s_spec_col[i];
        dsc.width = SPEC_BAR_W;
        dsc.opa = LV_OPA_COVER;
        dsc.round_start = 1;
        dsc.round_end = 1;
        dsc.p1.x = (lv_value_precise_t)(s_spec_cx + r_in * sa);
        dsc.p1.y = (lv_value_precise_t)(s_spec_cy - r_in * ca);
        dsc.p2.x = (lv_value_precise_t)(s_spec_cx + r_out * sa);
        dsc.p2.y = (lv_value_precise_t)(s_spec_cy - r_out * ca);
        lv_draw_line(layer, &dsc);
    }

    /* 边缘进度弧：底圈（整圈暗色）+ 已播部分（主色） */
    lv_draw_arc_dsc_t adsc;
    lv_draw_arc_dsc_init(&adsc);
    adsc.center.x = s_spec_cx;
    adsc.center.y = s_spec_cy;
    adsc.radius = SPEC_ARC_R;
    adsc.width = SPEC_ARC_W;
    adsc.opa = LV_OPA_COVER;
    adsc.rounded = 1;

    adsc.color = lv_color_hex(MUSIC_COL_TRACK);
    adsc.start_angle = SPEC_ARC_START;
    adsc.end_angle = SPEC_ARC_START + 360;
    lv_draw_arc(layer, &adsc);

    if (s_arc_percent > 0) {
        adsc.color = lv_color_hex(MUSIC_COL_ACCENT);
        adsc.start_angle = SPEC_ARC_START;
        adsc.end_angle = SPEC_ARC_START + (lv_value_precise_t)s_arc_percent * 3.6f;
        lv_draw_arc(layer, &adsc);
    }
}

/** @brief 进度变了：标脏变化的那一段弧（整环模式下整圈四边条） */
static void spec_arc_set(int percent)
{
    if (s_spec_ring == NULL || percent < 0) {
        return;
    }
    const int prev = (s_arc_percent < 0) ? 0 : s_arc_percent;
    if (percent == prev) {
        s_arc_percent = percent;
        return;
    }

#if SPEC_REFRESH_PER_NEEDLE
    /*
     * 只标变化段，宽度多给 4 px：adsc.rounded = 1 的端帽会画到弧宽以外，
     * 严格按 SPEC_ARC_W 算框会在端帽边缘留一点旧色（"断断续续"的来源）。
     */
    spec_sync_center();
    lv_area_t dirty;
    lv_draw_arc_get_area(s_spec_cx, s_spec_cy, SPEC_ARC_R,
                         SPEC_ARC_START + (lv_value_precise_t)prev * 3.6f,
                         SPEC_ARC_START + (lv_value_precise_t)percent * 3.6f,
                         SPEC_ARC_W + 4, true, &dirty);
    lv_obj_invalidate_area(s_spec_ring, &dirty);
#else
    spec_arc_invalidate();
#endif
    s_arc_percent = percent;
}

/* -------------------------------------------------------------------------- */
/*  专辑封面：中央封面盘 + 背后的色雾                                             */
/*                                                                           */
/*  为什么不直接"整屏铺原图"：466 圆屏上那层 30° 渐变是整套 UI 的底子，直接铺封面   */
/*  会让白字、青色针、边缘弧全部失去对比度，而且每张封面的配色都可能跟主色打架。     */
/*  这里把同一张图分两层用：                                                    */
/*   · 色雾：先盒式降到 24x24 再插值放大成 240x240（等于做了一次模糊），去饱和、     */
/*     压暗、径向淡出——只在中心一圈贡献"色调"，边缘仍是原渐变，文字与弧的对比度不变；*/
/*   · 封面盘：中央 120 px 圆形（r=60），针圈从它外面 6 px 处开始长。               */
/*  两层都由播放器的 `remote_image` 组件异步供图，界面这边只读快照，不碰网络。      */
/* -------------------------------------------------------------------------- */

static void art_clear(void)
{
    if (s_art_src != NULL) {
        ESP_LOGI(TAG, "album art off");
    }
    s_art_src = NULL;
    if (s_art_bg != NULL) {
        lv_obj_add_flag(s_art_bg, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_art_clip != NULL) {
        lv_obj_add_flag(s_art_clip, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_art_cover != NULL) {
        lv_obj_add_flag(s_art_cover, LV_OBJ_FLAG_HIDDEN);
    }
}

/*
 * 色雾构建的查表。
 *
 * 这段是在 LVGL 任务里同步跑的，260x260 = 67 600 个像素，每像素一次 sqrtf
 * 加双线性插值 —— 实测换封面时会卡一下（切歌时的"卡顿"有一半来自这里）。
 * x 方向的采样点是每行都一样的，径向 alpha 也只和 d² 有关，两张表一次算好，
 * 主循环里只剩乘加和查表。
 */
static int16_t s_wash_x0[ART_WASH_PX];
static int16_t s_wash_x1[ART_WASH_PX];
static uint8_t s_wash_tx[ART_WASH_PX];                  /* 0..255 */

#define WASH_ALPHA_LUT_N  512
static uint8_t s_wash_alpha_lut[WASH_ALPHA_LUT_N];
static float s_wash_d2_scale = 0.0f;
static bool s_wash_lut_ready = false;

static void wash_lut_init(void)
{
    const float scale = (float)ART_WASH_SRC / (float)ART_WASH_PX;
    for (int x = 0; x < ART_WASH_PX; x++) {
        float gx = ((float)x + 0.5f) * scale - 0.5f;
        int x0 = (int)gx;
        float tx = gx - (float)x0;
        if (x0 < 0) {
            x0 = 0;
            tx = 0.0f;
        }
        int x1 = x0 + 1;
        if (x1 > ART_WASH_SRC - 1) {
            x1 = ART_WASH_SRC - 1;
        }
        s_wash_x0[x] = (int16_t)x0;
        s_wash_x1[x] = (int16_t)x1;
        s_wash_tx[x] = (uint8_t)(tx * 255.0f + 0.5f);
    }

    const float half = (float)ART_WASH_PX * 0.5f;
    const float max_d2 = 2.0f * half * half;             /* 对角线长度的平方 */
    s_wash_d2_scale = (float)(WASH_ALPHA_LUT_N - 1) / max_d2;
    for (int i = 0; i < WASH_ALPHA_LUT_N; i++) {
        const float d2 = (float)i / s_wash_d2_scale;
        const float rd = sqrtf(d2) / half;               /* 0..1.41 */
        float a = (rd <= 0.35f) ? 1.0f : (1.0f - (rd - 0.35f) / 0.65f);
        if (a < 0.0f) {
            a = 0.0f;
        }
        s_wash_alpha_lut[i] = (uint8_t)(a * 0.72f * 255.0f + 0.5f);
    }
    s_wash_lut_ready = true;
}

/** @brief 把封面压成一层低饱和、低亮度的径向色雾（ARGB8888，只做一次） */
static void art_wash_build(const lv_image_dsc_t *src)
{
    const int sw = src->header.w;
    const int sh = src->header.h;
    if (sw <= 0 || sh <= 0 || src->data == NULL) {
        return;
    }

    if (s_wash_buf == NULL) {
        s_wash_buf = heap_caps_malloc((size_t)ART_WASH_PX * ART_WASH_PX * 4,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_wash_buf == NULL) {
            ESP_LOGW(TAG, "wash buffer alloc failed, album tint disabled");
            return;
        }
        memset(&s_wash_dsc, 0, sizeof(s_wash_dsc));
        s_wash_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_wash_dsc.header.cf = LV_COLOR_FORMAT_ARGB8888;
        s_wash_dsc.header.w = ART_WASH_PX;
        s_wash_dsc.header.h = ART_WASH_PX;
        s_wash_dsc.header.stride = ART_WASH_PX * 4;
        s_wash_dsc.data_size = (uint32_t)ART_WASH_PX * ART_WASH_PX * 4;
        s_wash_dsc.data = s_wash_buf;
    }

    /* 1) 盒式降采样到 24x24：这一步就是"模糊"，放大后只剩色块没有细节 */
    const uint16_t *sp = (const uint16_t *)src->data;
    for (int y = 0; y < ART_WASH_SRC; y++) {
        const int y0 = y * sh / ART_WASH_SRC;
        int y1 = (y + 1) * sh / ART_WASH_SRC;
        if (y1 <= y0) {
            y1 = y0 + 1;
        }
        if (y1 > sh) {
            y1 = sh;
        }
        for (int x = 0; x < ART_WASH_SRC; x++) {
            const int x0 = x * sw / ART_WASH_SRC;
            int x1 = (x + 1) * sw / ART_WASH_SRC;
            if (x1 <= x0) {
                x1 = x0 + 1;
            }
            if (x1 > sw) {
                x1 = sw;
            }
            uint32_t r = 0;
            uint32_t g = 0;
            uint32_t b = 0;
            uint32_t n = 0;
            for (int yy = y0; yy < y1; yy++) {
                const uint16_t *row = sp + (size_t)yy * sw;
                for (int xx = x0; xx < x1; xx++) {
                    const uint16_t v = row[xx];
                    r += ((v >> 11) & 0x1Fu) * 255u / 31u;
                    g += ((v >> 5) & 0x3Fu) * 255u / 63u;
                    b += (v & 0x1Fu) * 255u / 31u;
                    n++;
                }
            }
            uint8_t *d = &s_wash_small[(y * ART_WASH_SRC + x) * 3];
            d[0] = (uint8_t)(r / n);
            d[1] = (uint8_t)(g / n);
            d[2] = (uint8_t)(b / n);
        }
    }

    if (!s_wash_lut_ready) {
        wash_lut_init();
    }

    /* 2) 双线性放大 + 去饱和 + 压暗 + 径向淡出，写 ARGB8888（内存序 B,G,R,A） */
    const float half = (float)ART_WASH_PX * 0.5f;
    for (int y = 0; y < ART_WASH_PX; y++) {
        float gy = ((float)y + 0.5f) * (float)ART_WASH_SRC / (float)ART_WASH_PX - 0.5f;
        int y0 = (int)gy;
        float ty = gy - (float)y0;
        if (y0 < 0) {
            y0 = 0;
            ty = 0.0f;
        }
        int y1 = y0 + 1;
        if (y1 > ART_WASH_SRC - 1) {
            y1 = ART_WASH_SRC - 1;
        }
        const float dy = (float)y - half + 0.5f;
        const float dy2 = dy * dy;

        for (int x = 0; x < ART_WASH_PX; x++) {
            const int x0 = s_wash_x0[x];
            const int x1 = s_wash_x1[x];
            const float tx = (float)s_wash_tx[x] * (1.0f / 255.0f);

            const uint8_t *p00 = &s_wash_small[(y0 * ART_WASH_SRC + x0) * 3];
            const uint8_t *p01 = &s_wash_small[(y0 * ART_WASH_SRC + x1) * 3];
            const uint8_t *p10 = &s_wash_small[(y1 * ART_WASH_SRC + x0) * 3];
            const uint8_t *p11 = &s_wash_small[(y1 * ART_WASH_SRC + x1) * 3];
            float c[3];
            for (int k = 0; k < 3; k++) {
                const float a0 = (float)p00[k] + ((float)p01[k] - (float)p00[k]) * tx;
                const float a1 = (float)p10[k] + ((float)p11[k] - (float)p10[k]) * tx;
                c[k] = a0 + (a1 - a0) * ty;
            }

            /* 去饱和 40% + 压暗 42%：白字和青色针仍然是屏幕上最亮的东西 */
            const float luma = 0.30f * c[0] + 0.59f * c[1] + 0.11f * c[2];
            for (int k = 0; k < 3; k++) {
                c[k] = (luma + (c[k] - luma) * 0.60f) * 0.58f;
            }

            /* 径向 alpha：只按 d² 查表，不再每像素开方 */
            const float dx = (float)x - half + 0.5f;
            int ai = (int)((dx * dx + dy2) * s_wash_d2_scale);
            if (ai >= WASH_ALPHA_LUT_N) {
                ai = WASH_ALPHA_LUT_N - 1;
            }

            uint8_t *d = s_wash_buf + ((size_t)y * ART_WASH_PX + x) * 4;
            d[0] = (uint8_t)c[2];
            d[1] = (uint8_t)c[1];
            d[2] = (uint8_t)c[0];
            d[3] = s_wash_alpha_lut[ai];
        }
    }
}

/** @brief 换上一张封面（色雾 + 中央封面盘） */
static void art_apply(const lv_image_dsc_t *src)
{
    if (src == NULL || s_art_bg == NULL || s_art_cover == NULL || s_art_clip == NULL) {
        return;
    }
    s_art_src = src;

    art_wash_build(src);
    if (s_wash_buf != NULL) {
        lv_image_set_src(s_art_bg, &s_wash_dsc);
        lv_obj_set_size(s_art_bg, ART_WASH_PX, ART_WASH_PX);
        lv_obj_clear_flag(s_art_bg, LV_OBJ_FLAG_HIDDEN);
    }

    /*
     * 先把整个封面盘失效掉，再换图。
     *
     * 封面盘的外框尺寸是**固定**的（ART_COVER_PX 的正方形圆角容器），图片只是
     * 容器里的子对象，尺寸随图片变。以前图片直接就是裁剪对象本身、尺寸跟着图片
     * 走，一换图对象就从 150 变 144：LVGL 只失效新尺寸那块，旧尺寸多出来的那一圈
     * （尤其是方形的四个角，半径到 106 px）没有任何人擦，就那么留在屏上 ——
     * 而这四个角正好压在 r=81..132 的针上，于是针在角的范围里"断掉"。
     */
    lv_obj_invalidate(s_art_clip);

    lv_image_set_src(s_art_cover, src);
    /*
     * 对齐居中、不缩放：软件渲染只有在"不缩放"时才走圆角蒙版
     * （lv_draw_sw_img 的 radius 分支要求 transformed == false）。
     * 这里由外层圆形容器负责裁切，所以就算哪天 LVGL 走了方形路径，
     * clip_corner 也会把四个角裁掉，不会漏到针环上。
     */
    lv_image_set_inner_align(s_art_cover, LV_IMAGE_ALIGN_CENTER);
    lv_obj_set_size(s_art_cover, (int32_t)src->header.w, (int32_t)src->header.h);
    lv_obj_center(s_art_cover);

    lv_obj_clear_flag(s_art_clip, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_art_cover, LV_OBJ_FLAG_HIDDEN);

    /*
     * 换封面这一下已经要吃满一帧了：色雾重建（67 600 像素）+ 260x260 色雾和
     * 150x150 封面的整块重绘 + 面板写入。切歌时外面还有解码/HTTP 在抢 PSRAM
     * 带宽，再叠加律动的小碎块刷新，观感就是"切歌卡一下"。这里让律动停 0.6 s，
     * 把这一帧完整让给封面。
     */
    s_art_quiet_until = lv_tick_get() + 600;
    ESP_LOGI(TAG, "album art on: %ux%u", (unsigned)src->header.w, (unsigned)src->header.h);
}

/** @brief 建色雾层（必须在律动层之前建，针才画在它上面） */
static void art_wash_create(lv_obj_t *scr)
{
    s_art_bg = lv_image_create(scr);
    lv_obj_set_size(s_art_bg, ART_WASH_PX, ART_WASH_PX);
    lv_obj_align(s_art_bg, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(s_art_bg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_clickable(s_art_bg, false);      /* 透明层不抢触摸 */
}

/** @brief 建中央封面盘（在律动层之后建，压在针环里面） */
static void art_cover_create(lv_obj_t *scr)
{
    /*
     * 外层是一个**尺寸固定**的圆形容器，只负责两件事：圆形裁切、描边。
     * 图片是它的子对象，尺寸随图片变 —— 这样容器永远不会改大小，
     * 也就不会出现"旧尺寸多出来的那一圈没人擦"的残留。
     */
    s_art_clip = lv_obj_create(scr);
    lv_obj_remove_style_all(s_art_clip);
    lv_obj_set_size(s_art_clip, ART_COVER_PX, ART_COVER_PX);
    lv_obj_set_style_radius(s_art_clip, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_clip_corner(s_art_clip, true, 0);       /* 圆形裁切子对象 */
    lv_obj_set_style_border_width(s_art_clip, 2, 0);         /* 一圈主色描边，保住品牌色 */
    lv_obj_set_style_border_color(s_art_clip, lv_color_hex(MUSIC_COL_ACCENT), 0);
    lv_obj_set_style_border_opa(s_art_clip, LV_OPA_70, 0);
    lv_obj_set_style_pad_all(s_art_clip, 0, 0);
    lv_obj_set_scrollable(s_art_clip, false);
    lv_obj_align(s_art_clip, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(s_art_clip, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_clickable(s_art_clip, false);

    s_art_cover = lv_image_create(s_art_clip);
    lv_obj_set_size(s_art_cover, ART_COVER_PX, ART_COVER_PX);
    lv_obj_center(s_art_cover);
    lv_obj_add_flag(s_art_cover, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_clickable(s_art_cover, false);
}

/** @brief 每帧检查播放器那边有没有新封面（只读快照，不发请求） */
static void art_sync(void)
{
    remote_image_state_t art;
    if (!remote_image_get(&art)) {
        if (s_art_src != NULL) {
            art_clear();
        }
        return;
    }
    if (s_art_src == art.dsc && s_art_gen == art.generation) {
        return;
    }
    s_art_gen = art.generation;
    art_apply(art.dsc);
}

/** @brief 建整屏的律动层；要最先建，针才画在文字/按钮下面 */
static void spec_ring_create(lv_obj_t *scr)
{
    /*
     * 尺寸取显示分辨率，不能取 lv_obj_get_width(scr)：
     * 这一页刚建好、还挂在 flex 容器里，layout 一次都没跑过，obj->coords 还是 0，
     * 取到的就是 0x0 —— 律动层整块被裁掉，针和进度弧一根都画不出来。
     */
    lv_display_t *disp = lv_obj_get_display(scr);
    const int w = (int)lv_display_get_horizontal_resolution(disp);
    const int h = (int)lv_display_get_vertical_resolution(disp);
    /* 圆心就是屏幕圆心 */
    s_spec_cx = w / 2;
    s_spec_cy = h / 2;

    s_spec_ring = lv_obj_create(scr);
    lv_obj_set_size(s_spec_ring, w, h);
    lv_obj_set_pos(s_spec_ring, 0, 0);
    lv_obj_set_style_bg_opa(s_spec_ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_spec_ring, 0, 0);
    lv_obj_set_style_radius(s_spec_ring, 0, 0);
    lv_obj_set_style_pad_all(s_spec_ring, 0, 0);
    lv_obj_set_scrollable(s_spec_ring, false);
    lv_obj_set_clickable(s_spec_ring, false);       /* 透明层不参与触摸，按钮照样能点 */
    lv_obj_add_event_cb(s_spec_ring, spec_draw_cb, LV_EVENT_DRAW_MAIN, NULL);

    for (int i = 0; i < MUSIC_SPEC_BANDS; i++) {
        /* 色相沿圆周渐变：主色 → 青，和界面渐变同一套色 */
        s_spec_col[i] = lv_color_mix(lv_color_hex(MUSIC_COL_ACCENT_2),
                                     lv_color_hex(MUSIC_COL_ACCENT),
                                     (uint8_t)(i * 255 / MUSIC_SPEC_BANDS));
        s_spec_len[i] = SPEC_BAR_MIN;
    }
}

/**
 * @brief 拉一帧频谱刷新针长。
 *
 * 两种策略见 SPEC_REFRESH_PER_NEEDLE：逐针只刷变了的那几根（脏区最小，
 * 32 根针正好压在脏区表上限内），或整圈四条边条一次刷完。
 * 暂停/静音时一次重绘都不产生，和 200ms 的状态刷新完全解耦。
 */
static void spec_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    /* 刚换过封面：先把带宽让给封面重绘，律动晚 0.6 s 再动 */
    if ((int32_t)(s_art_quiet_until - lv_tick_get()) > 0) {
        return;
    }

    music_status_t st;
    music_player_status(&st);

    /*
     * 必须清零初始化：music_player_spectrum 只会填满 min(count, 它自己编译时的
     * bands) 个元素。两边一旦编的不是同一个数，剩下的元素就是栈上的垃圾值 ——
     * 屏幕上表现为"一部分针乱跳"。
     */
    float spec[MUSIC_SPEC_BANDS] = {0};
    if (!music_player_spectrum(spec, MUSIC_SPEC_BANDS) || st.state != MUSIC_STATE_PLAYING) {
        memset(spec, 0, sizeof(spec));      /* 没在播就缩到最短 */
    }

    bool changed = false;

    for (int i = 0; i < MUSIC_SPEC_BANDS; i++) {
        float v = spec[i];
        if (v < 0.0f) {
            v = 0.0f;
        } else if (v > 1.0f) {
            v = 1.0f;
        }
        /* 曲线映射（幂次）已经在播放器里对每帧做过了，这里保持线性：只把 0..1
           拉伸成针长，两条曲线叠在一起会把低位又压回"全满" */
        const uint8_t len = (uint8_t)((float)SPEC_BAR_MIN +
                                      v * (float)(SPEC_BAR_MAX - SPEC_BAR_MIN) + 0.5f);
        if (len == s_spec_len[i]) {
            continue;
        }

#if SPEC_REFRESH_PER_NEEDLE
        /* 只重画变化的那一段（旧长到新长之间），不是整根针 */
        lv_area_t dirty;
        spec_seg_box(i, LV_MIN((int)s_spec_len[i], (int)len),
                     LV_MAX((int)s_spec_len[i], (int)len), &dirty);
        lv_obj_invalidate_area(s_spec_ring, &dirty);
#endif

        /* 状态和标脏必须同时提交：只提交不标脏，旧的那一截就永远留在屏上 */
        s_spec_len[i] = len;
        changed = true;
    }

#if !SPEC_REFRESH_PER_NEEDLE
    if (changed) {
        spec_ring_invalidate();
    }
#else
    (void)changed;
#endif
}

/** @brief 按钮：播放 <-> 暂停 */
static void button_event_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) {
        return;
    }
    if (lv_tick_get() - s_created_tick < CLICK_GUARD_MS) {
        return;
    }
    music_player_toggle();
}

/**
 * @brief 每 200ms 拉一次播放器快照刷新界面。
 *
 * 这个定时器跑在 LVGL 任务里，和按钮回调同一个上下文，不需要再抢显示锁。
 */
static void refresh_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    music_status_t st;
    music_player_status(&st);

    /* 封面是异步来的：有新图就换上（只读快照 + 拼一次色雾，不发请求） */
    art_sync();

    /*
     * 没有本地曲目、也还没收到投屏 = 「未投屏」待机态。
     * 这不是错误（镜像库已经不带试音曲），所以走灰色而不是红色，并且把设备名
     * 摆在曲目行上——手机上投屏列表里看到的就是这个名字。
     */
    const bool no_media = (st.state == MUSIC_STATE_NO_TRACK || st.state == MUSIC_STATE_INIT);
    const bool casting = (st.source == MUSIC_SOURCE_DLNA);

    if (no_media) {
        set_text_if_changed(s_state, "未投屏");
    } else if (casting && st.state == MUSIC_STATE_PLAYING) {
        /* 投屏时状态行说明声音来自手机，避免用户以为是本地曲目 */
        set_text_if_changed(s_state, "投屏播放中");
    } else if (casting && st.state == MUSIC_STATE_PAUSED) {
        set_text_if_changed(s_state, "投屏已暂停");
    } else {
        set_text_if_changed(s_state, music_player_state_text(st.state));
    }

    uint32_t state_color = MUSIC_COL_ACCENT;
    if (no_media) {
        state_color = MUSIC_COL_MUTED;
    } else if (st.state == MUSIC_STATE_PAUSED) {
        state_color = MUSIC_COL_WARN;
    } else if (st.state == MUSIC_STATE_ERROR) {
        state_color = MUSIC_COL_ERR;
    }
    if (state_color != s_state_color) {
        lv_obj_set_style_text_color(s_state, lv_color_hex(state_color), 0);
        s_state_color = state_color;
    }

    if (no_media) {
        set_text_if_changed(s_track, MUSIC_DLNA_NAME);
        set_text_if_changed(s_detail, music_dlna_ready() ? "在手机上选择本机投屏"
                                                         : "投屏服务未就绪，检查 Wi-Fi");
    } else {
        if (st.track[0] != '\0') {
            set_text_if_changed(s_track, st.track);
        }

        /* 有错误就占掉格式那一行；投屏时显示歌手；否则显示实际格式 */
        if (st.state == MUSIC_STATE_ERROR) {
            set_text_if_changed(s_detail, st.error[0] != '\0' ? st.error : "长按 BOOT 回选择器");
        } else if (casting) {
            char info[80];
            if (st.artist[0] != '\0') {
                snprintf(info, sizeof(info), "%s · 手机投屏", st.artist);
            } else {
                snprintf(info, sizeof(info), "手机投屏");
            }
            set_text_if_changed(s_detail, info);
        } else {
            char info[64];
            snprintf(info, sizeof(info), "%u Hz / %u bit / %s",
                     (unsigned)st.sample_rate, (unsigned)st.bits,
                     st.channels > 1 ? "立体声" : "单声道");
            set_text_if_changed(s_detail, info);
        }
    }

    /* 进度：屏幕边缘的圆弧 + 环下方一行时间 */
    int percent = 0;
    if (st.duration_ms > 0 && st.position_ms <= st.duration_ms) {
        percent = (int)((uint64_t)st.position_ms * 100 / st.duration_ms);
    }
    spec_arc_set(percent);

    char now[16];
    char total[16];
    char line[40];
    format_time(now, sizeof(now), st.position_ms);
    format_time(total, sizeof(total), st.duration_ms);
    snprintf(line, sizeof(line), "%s / %s", now, total);
    set_text_if_changed(s_time, line);

    /* 按钮图标/颜色：有封面时缩成封面上的半透明圆片（白图标才不会被封面吃掉），
       没封面仍然是原来的主色圆键 */
    const bool art_on = (s_art_src != NULL);
    const bool can_toggle = (st.state == MUSIC_STATE_PLAYING || st.state == MUSIC_STATE_PAUSED ||
                             st.state == MUSIC_STATE_STOPPED);
    set_text_if_changed(s_button_label,
                        st.state == MUSIC_STATE_PLAYING ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);

    const int btn_px = art_on ? ART_BTN_PX : 80;
    const int btn_style = (art_on ? 2 : 0) | (can_toggle ? 1 : 0);
    if (btn_px != s_btn_px) {
        lv_obj_set_size(s_button, btn_px, btn_px);
        s_btn_px = btn_px;
    }
    if (btn_style != s_btn_style) {
        if (art_on) {
            lv_obj_set_style_bg_color(s_button, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(s_button, LV_OPA_50, 0);
        } else {
            lv_obj_set_style_bg_color(s_button,
                                      lv_color_hex(can_toggle ? MUSIC_COL_ACCENT : MUSIC_COL_CARD), 0);
            lv_obj_set_style_bg_opa(s_button, can_toggle ? LV_OPA_COVER : LV_OPA_60, 0);
        }
        s_btn_style = btn_style;
    }
}

/* -------------------------------------------------------------------------- */

esp_err_t music_ui_create(lv_obj_t *parent)
{
    if (parent == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (cjk_font_init() != ESP_OK) {
        ESP_LOGW(TAG, "shared CJK font unavailable (storage/font-cjk.ttf), falling back");
    }
    /*
     * 小字也必须走 CJK 字体：Montserrat 没有中文字形，「投屏播放中 / 立体声」
     * 这类字会变成口口。纯数字的时间行继续用 Montserrat，字宽更稳。
     */
    s_font_text = cjk_font_or(TEXT_PX, &lv_font_montserrat_20);
    s_font_small = cjk_font_or(SMALL_PX, &lv_font_montserrat_14);

    lv_obj_t *scr = parent;
    lv_obj_set_scroll_dir(scr, LV_DIR_NONE);

    /*
     * 与 selector / watch / xiaozhi 同一张 30° 斜向渐变（components/ui_bg）。
     * 只有直接建在屏幕上时才铺背景：合并 app 里这一页是分页容器里的子对象，
     * 背景由外面统一铺在屏幕上（页保持透明）。否则两页各背一张 466x466 的
     * 渐变图，滑动时每帧都要多搬一整屏像素，还容易在页面接缝处露出色差。
     */
    if (lv_obj_get_parent(scr) == NULL) {
        ui_bg_apply(scr);
    }

    /* 封面取图是异步的：这里只把缓冲和任务准备好，收不到封面就什么都不显示 */
    if (remote_image_init(ART_COVER_PX) != ESP_OK) {
        ESP_LOGW(TAG, "album art disabled");
    }
    art_wash_create(scr);

    /* 律动层（针环 + 边缘进度弧）：最先建，后面的文字和按钮都画在它上面 */
    spec_ring_create(scr);

    /* 中央封面盘：压在针环里面（针根 r=81 > 盘半径 75，不会互相遮挡） */
    art_cover_create(scr);

    /* 状态行：没有标题了，这一行说明来源/状态 */
    s_state = lv_label_create(scr);
    lv_label_set_text(s_state, "");
    lv_obj_set_style_text_color(s_state, lv_color_hex(MUSIC_COL_ACCENT), 0);
    lv_obj_set_style_text_font(s_state, s_font_small, 0);
    lv_obj_align(s_state, LV_ALIGN_TOP_MID, 0, 34);

    /* 曲目名：宽度按边缘弧留余量（y=58 处弧在 x≈±133 之外） */
    s_track = lv_label_create(scr);
    lv_label_set_text(s_track, "…");
    lv_obj_set_style_text_color(s_track, lv_color_hex(MUSIC_COL_TEXT), 0);
    lv_obj_set_style_text_font(s_track, s_font_text, 0);
    lv_label_set_long_mode(s_track, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_track, 240);
    lv_obj_set_style_text_align(s_track, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_track, LV_ALIGN_TOP_MID, 0, 58);

    /* 屏幕正中的播放/暂停键：律动针就从它外圈长出来 */
    s_button = lv_obj_create(scr);
    lv_obj_set_size(s_button, 80, 80);
    lv_obj_set_style_radius(s_button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_button, lv_color_hex(MUSIC_COL_ACCENT), 0);
    lv_obj_set_style_bg_opa(s_button, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_button, 0, 0);
    lv_obj_set_style_pad_all(s_button, 0, 0);
    lv_obj_set_scrollable(s_button, false);
    lv_obj_align(s_button, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_event_cb(s_button, button_event_cb, LV_EVENT_CLICKED, NULL);

    s_button_label = lv_label_create(s_button);
    lv_label_set_text(s_button_label, LV_SYMBOL_PLAY);
    lv_obj_set_style_text_color(s_button_label, lv_color_hex(MUSIC_COL_TEXT), 0);
    lv_obj_set_style_text_font(s_button_label, &lv_font_montserrat_28, 0);
    lv_obj_center(s_button_label);

    /* 歌手 / 投屏提示 / 格式 / 错误：环下方 */
    s_detail = lv_label_create(scr);
    lv_label_set_text(s_detail, "");
    lv_obj_set_style_text_color(s_detail, lv_color_hex(MUSIC_COL_MUTED), 0);
    lv_obj_set_style_text_font(s_detail, s_font_small, 0);
    lv_label_set_long_mode(s_detail, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_detail, 260);
    lv_obj_set_style_text_align(s_detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_detail, LV_ALIGN_TOP_MID, 0, 370);

    /* 时间：一条"1:23 / 4:39"，进度本身由边缘弧表示。纯数字，用 Montserrat 更齐 */
    s_time = lv_label_create(scr);
    lv_label_set_text(s_time, "0:00 / 0:00");
    lv_obj_set_style_text_color(s_time, lv_color_hex(MUSIC_COL_MUTED), 0);
    lv_obj_set_style_text_font(s_time, &lv_font_montserrat_14, 0);
    lv_obj_align(s_time, LV_ALIGN_TOP_MID, 0, 392);

    s_created_tick = lv_tick_get();
    s_timer_refresh = lv_timer_create(refresh_timer_cb, MUSIC_UI_TICK_MS, NULL);
    s_timer_spec = lv_timer_create(spec_timer_cb, MUSIC_SPEC_TICK_MS, NULL);
    refresh_timer_cb(NULL);

    ESP_LOGI(TAG, "page ready");
    return ESP_OK;
}

void music_ui_set_active(bool active)
{
    lv_timer_t *timers[2] = { s_timer_refresh, s_timer_spec };
    for (int i = 0; i < 2; i++) {
        if (timers[i] == NULL) {
            continue;
        }
        if (active) {
            lv_timer_resume(timers[i]);
        } else {
            /* 切到游戏页时停掉：音乐照常在播，只是不再刷新这一页的文字/针长 */
            lv_timer_pause(timers[i]);
        }
    }

    if (active) {
        /* 回到前台立刻对齐一次，避免先显示暂停期间的旧值 */
        refresh_timer_cb(NULL);
    }
}

esp_err_t music_ui_start(void)
{
    /*
     * 界面任务绑核 1：核 0 留给播放（解码）、拉流、喂 I2S 和 wifi。
     * LVGL 优先级(6)比播放任务(5)高，放在同一个核上每次刷新都会把解码打断，
     * 24 bit FLAC 本来就吃满一个核，这点抢占就是"咔"声的来源。
     */
    bsp_display_cfg_t cfg = {
        .lv_adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG(),
        .rotation = ESP_LV_ADAPTER_ROTATE_0,
        .touch_flags = {
            .swap_xy = 0,
            .mirror_x = 1,
            .mirror_y = 1,
        },
    };
    cfg.lv_adapter_cfg.task_core_id = 1;

    lv_display_t *disp = bsp_display_start_with_config(&cfg);
    if (disp == NULL) {
        ESP_LOGE(TAG, "bsp_display_start failed");
        return ESP_FAIL;
    }

    if (bsp_display_lock(UI_LOCK_MS) != ESP_OK) {
        ESP_LOGE(TAG, "failed to lock LVGL");
        return ESP_FAIL;
    }

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_scroll_dir(scr, LV_DIR_NONE);

    const esp_err_t err = music_ui_create(scr);

    /* 顶部下拉出音量卡片（与 game 同一套交互），最后建，保证画在最上层 */
    volume_overlay_init(scr);

    bsp_display_unlock();
    ESP_LOGI(TAG, "ui ready");
    return err;
}
