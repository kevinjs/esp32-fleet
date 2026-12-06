/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "selector_ui.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "lvgl.h"

#include "battery.h"
#include "cjk_font.h"
#include "clock_sync.h"
#include "image_install.h"
#include "loading_ring.h"
#include "screen_power.h"
#include "settings_ui.h"
#include "tap_gesture.h"
#include "ui_theme.h"
#include "wifi_config.h"

static const char *TAG = "selector.ui";

/* 配色统一在 ui_theme.h，这里用短名字指代，避免改动过多老代码 */
#define COLOR_BG        UI_COLOR_BG_TOP
#define COLOR_TEXT      UI_COLOR_TEXT
#define COLOR_MUTED     UI_COLOR_MUTED
#define COLOR_ROW       UI_COLOR_ROW
#define COLOR_ROW_EDGE  UI_COLOR_ROW_EDGE
#define COLOR_OK        UI_COLOR_OK
#define COLOR_ERR       UI_COLOR_ERR

/* ---------------------------------- 网格 ---------------------------------- */

/*
 * 圆屏（466x466，内切圆半径 233）下 2x2 磁贴的尺寸：
 *   150 x 150，间距 18 → 整块 318x318，四角到圆心 √(159²+159²)=225 < 233，
 *   磁贴还能被手指点到；再大就会顶到圆弧上。
 */
#define TILE_SIZE       132
#define TILE_GAP        20
#define TILE_STEP       (TILE_SIZE + TILE_GAP)
#define TILE_OFF        (TILE_STEP / 2)         /* 每格中心相对屏幕中心的偏移：76 */
#define TILES_PER_PAGE  4
#define PAGER_MAX_PAGES 8
#define PAGE_DOT_Y      187
#define PAGE_DOT_GAP    14

/* 滑动手感（与 watch 一致）：手指挪几像素才开始滚 / 松手后的惯性 / 吸附时长 */
#define PAGER_SCROLL_LIMIT_PX   4
#define PAGER_SCROLL_THROW      9
#define PAGER_SNAP_MS           160

/*
 * 磁贴点击判定：比全局默认（12px / 800ms）更严。
 * 分页很灵敏，滑动的起手几像素经常还没触发滚动，松手就被当成点击，
 * 于是"想翻页"变成"打开 app"。位移收到 6px，且刚滚过一屏的 260ms 内一律不算点击。
 */
#define TILE_TAP_MAX_DIST_PX    6
#define TILE_TAP_MAX_MS         700
#define SCROLL_TAP_GUARD_MS     260

/** @brief 已知 app 的图标外观（id 来自 app-<id>-<版本>.bin） */
typedef struct {
    const char *id;
    /* 磁贴上的名字：现在**不用**——整幅磁贴图已经把用途说明白了，磁贴只画图。
       留着是因为回退路径（没有 icon-<id>.bin 时）和以后想恢复文字时还要用。 */
    const char *title;
    const char *glyph;      /* 烙印图案（UTF-8，汉字或 LV_SYMBOL_*） */
    uint32_t    color;      /* 纯色底，只在没有整图时可见 */
} app_look_t;

static const app_look_t APP_LOOKS[] = {
    { "watch",   "怀表", "表", 0x2F6BFF },
    { "gmeter",  "骑行", "骑", 0x18A56B },
    { "music",   "音乐", "乐", 0xD9A441 },
    { "game",    "弹球", "弹", 0xD9534F },
    { "plane",   "长空", "长", 0x3E8BFF },
    /* title 为空串 = 图标本身就能说明白（笑脸头像），磁贴不再画文字 */
    { "xiaozhi", "",     "智", 0x7C5CFF },
};

/* 未知 app 按文件名哈希取一个底色，保证同一份镜像永远是同一个颜色 */
static const uint32_t TILE_PALETTE[] = {
    0x2F6BFF, 0x18A56B, 0xD9662B, 0xA051D8, 0xC79A17, 0x2FA8C7, 0xC2455B, 0x4C8C2B,
};

static const image_entry_t *s_images = NULL;
static int s_count = 0;
static selector_select_cb_t s_select_cb = NULL;

/* 顶部状态栏：Wi-Fi / 时间 / 电量 */
static lv_obj_t *s_wifi_icon = NULL;
static lv_obj_t *s_clock_label = NULL;
static lv_obj_t *s_bat_charge = NULL;
static lv_obj_t *s_bat_icon = NULL;
static lv_obj_t *s_bat_text = NULL;

static lv_obj_t *s_overlay = NULL;
static lv_obj_t *s_overlay_msg = NULL;   /* 只用于安装失败时的原因，正常进度不显示文字 */
static lv_obj_t *s_ring = NULL;

/* 应用网格：横向分页，每页 2x2 个磁贴（最后一格是设置） */
static lv_obj_t *s_pager = NULL;
static lv_obj_t *s_dots[PAGER_MAX_PAGES];
static int s_page_count = 0;
static int s_dot_count = 0;     /* 实际创建的页码点；只有 1 页时不建 */

/*
 * 磁贴图标：槽位只给"真的有 icon-<id>.bin"的 app 磁贴分配，
 * 和磁贴个数无关（设置格不出图标，不能占槽位）。
 * s_icon_buf 记住每槽的 PSRAM 缓冲起点（= 含 header 的原指针），重建界面时释放。
 */
static lv_image_dsc_t s_icon_dsc[TILES_PER_PAGE * PAGER_MAX_PAGES];
static uint8_t *s_icon_buf[TILES_PER_PAGE * PAGER_MAX_PAGES];
static int s_icon_slot = 0;

static lv_timer_t *s_poll_timer = NULL;
static lv_timer_t *s_status_timer = NULL;

static int s_done_ticks = 0;   /* 圆环闭合后停了几个轮询周期 */
static int s_done_wait = 0;    /* 进 DONE 之后等了几个周期（兜底，防止动画卡住不重启） */
static int s_failed_ticks = 0;
static uint32_t s_created_tick = 0;
static uint32_t s_scroll_begin_tick = 0;    /* 上一次开始滚动的时刻，用于抑制滑动尾巴上的误点 */

/* 触摸控制器上电时可能给出一次假触摸，界面刚出现的这段时间忽略点击 */
#define CLICK_GUARD_MS  800

/* -------------------------------------------------------------------------- */

static void overlay_show(bool visible)
{
    if (s_overlay == NULL) {
        return;
    }
    if (visible) {
        lv_obj_set_hidden(s_overlay, false);
        lv_obj_move_to_index(s_overlay, -1);
    } else {
        lv_obj_set_hidden(s_overlay, true);
    }
}

static void on_tile_released(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_RELEASED || s_select_cb == NULL) {
        return;
    }
    if (!tap_gesture_was_tap_ex(TILE_TAP_MAX_DIST_PX, TILE_TAP_MAX_MS)) {
        return;
    }

    if (lv_tick_get() - s_created_tick < CLICK_GUARD_MS) {
        ESP_LOGI(TAG, "ignoring touch during startup guard");
        return;
    }

    /* 刚翻过一屏（含吸附动画）时抬手，位置常常正压在磁贴上，不能算点击 */
    if (lv_tick_elaps(s_scroll_begin_tick) < SCROLL_TAP_GUARD_MS) {
        ESP_LOGI(TAG, "tap ignored: page just scrolled");
        return;
    }

    const int index = (int)(intptr_t)lv_event_get_user_data(event);
    if (index < 0 || index >= s_count) {
        return;
    }

    image_install_status_t status;
    image_install_status(&status);
    if (status.state == IMAGE_INSTALL_RUNNING || status.state == IMAGE_INSTALL_DONE) {
        return;
    }

    ESP_LOGI(TAG, "selected %s", s_images[index].file);
    s_select_cb(s_images[index].file);
}

static void on_overlay_clicked(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) {
        return;
    }
    image_install_status_t status;
    image_install_status(&status);
    if (status.state == IMAGE_INSTALL_FAILED) {
        image_install_reset();
        s_failed_ticks = 0;
        overlay_show(false);
    }
}

static void on_settings_released(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_RELEASED) {
        return;
    }
    if (!tap_gesture_was_tap_ex(TILE_TAP_MAX_DIST_PX, TILE_TAP_MAX_MS)) {
        return;
    }
    if (lv_tick_get() - s_created_tick < CLICK_GUARD_MS) {
        ESP_LOGI(TAG, "ignoring touch during startup guard");
        return;
    }
    if (lv_tick_elaps(s_scroll_begin_tick) < SCROLL_TAP_GUARD_MS) {
        ESP_LOGI(TAG, "tap ignored: page just scrolled");
        return;
    }
    settings_open();
}

/* -------------------------------------------------------------------------- */
/*  应用磁贴                                                                   */
/* -------------------------------------------------------------------------- */

/** @brief 已知 app 的外观（按 app-<id>-<版本>.bin 里的 id 匹配），未知返回 NULL */
static const app_look_t *lookup_app(const char *file)
{
    if (strncmp(file, "app-", 4) != 0) {
        return NULL;
    }

    for (size_t i = 0; i < sizeof(APP_LOOKS) / sizeof(APP_LOOKS[0]); i++) {
        const size_t id_len = strlen(APP_LOOKS[i].id);
        if (strncmp(file + 4, APP_LOOKS[i].id, id_len) == 0 && file[4 + id_len] == '-') {
            return &APP_LOOKS[i];
        }
    }
    return NULL;
}

/** @brief 未知 app 的底色：文件名哈希到固定调色板（同一份镜像永远同色） */
static uint32_t palette_color(const char *key)
{
    uint32_t hash = 5381u;
    for (const char *p = key; *p != '\0'; p++) {
        hash = hash * 33u + (uint8_t)*p;
    }
    return TILE_PALETTE[hash % (sizeof(TILE_PALETTE) / sizeof(TILE_PALETTE[0]))];
}

/** @brief pct=100 原色；<100 变暗（刻痕）；>100 变亮（高光） */
static uint32_t shade_color(uint32_t color, unsigned pct)
{
    unsigned r = ((color >> 16) & 0xFFu) * pct / 100u;
    unsigned g = ((color >> 8) & 0xFFu) * pct / 100u;
    unsigned b = (color & 0xFFu) * pct / 100u;
    if (r > 255u) {
        r = 255u;
    }
    if (g > 255u) {
        g = 255u;
    }
    if (b > 255u) {
        b = 255u;
    }
    return (r << 16) | (g << 8) | b;
}

/**
 * @brief 在磁贴上"烙印"图案
 *
 * 两层叠出来：先画一层比底色亮、向下偏 2px 的字当高光，再压一层比底色暗的字，
 * 看起来像刻进去的凹凸印，而不是浮在上面的一张图。
 */
static void tile_stamp(lv_obj_t *tile, const char *glyph, uint32_t color, const lv_font_t *font)
{
    lv_obj_t *hi = lv_label_create(tile);
    lv_label_set_text(hi, glyph);
    lv_obj_set_style_text_font(hi, font, 0);
    lv_obj_set_style_text_color(hi, lv_color_hex(shade_color(color, 155)), 0);
    lv_obj_align(hi, LV_ALIGN_CENTER, 0, -12);

    lv_obj_t *lo = lv_label_create(tile);
    lv_label_set_text(lo, glyph);
    lv_obj_set_style_text_font(lo, font, 0);
    lv_obj_set_style_text_color(lo, lv_color_hex(shade_color(color, 50)), 0);
    lv_obj_align(lo, LV_ALIGN_CENTER, 0, -10);
}

/**
 * @brief 把整张磁贴图贴到磁贴上，并让磁贴自己那层"纯色底 + 边框"退出。
 *
 * 现在 5 个磁贴（含设置）都是设计好的整幅图：底色、圆角、高光、主体全在 PNG 里，
 * 固件再画底色/边框只会把图盖住或露出方块角。所以贴图成功后把背景设为透明、
 * 边框清零，磁贴只剩一个透明的触摸区 + 一张 132x132 的图。
 *
 * @param icon_data image_store 读出来的缓冲（12 字节 header + 像素），成功时由本函数接管
 * @return true = 贴上去了；false = 槽位用尽，缓冲已释放，调用方应回退到烙印字
 */
static bool tile_art_attach(lv_obj_t *tile, uint8_t *icon_data, size_t icon_size, const char *what)
{
    const int slot = s_icon_slot;
    if (slot >= (int)(sizeof(s_icon_dsc) / sizeof(s_icon_dsc[0]))) {
        /* 槽位用尽（分页上限内不该发生）：宁可退回烙印字，也别泄漏一块 PSRAM */
        ESP_LOGW(TAG, "%s: no icon slot left, fall back to glyph", what);
        heap_caps_free(icon_data);
        return false;
    }
    s_icon_slot++;
    s_icon_buf[slot] = icon_data;

    lv_image_dsc_t *dsc = &s_icon_dsc[slot];
    dsc->header = *(const lv_image_header_t *)icon_data;
    dsc->data_size = (uint32_t)(icon_size - sizeof(lv_image_header_t));
    dsc->data = icon_data + sizeof(lv_image_header_t);

    lv_obj_t *img = lv_image_create(tile);
    lv_image_set_src(img, dsc);
    /* 整幅图自己带构图，居中顶满，不再为底部文字让位 */
    lv_obj_align(img, LV_ALIGN_CENTER, 0, 0);

    lv_obj_set_style_bg_opa(tile, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(tile, 0, 0);

    ESP_LOGI(TAG, "%s: art %dx%d", what, (int)dsc->header.w, (int)dsc->header.h);
    return true;
}

static lv_obj_t *create_tile(lv_obj_t *page, int32_t x, int32_t y, uint32_t color)
{
    lv_obj_t *tile = lv_obj_create(page);
    lv_obj_set_size(tile, TILE_SIZE, TILE_SIZE);
    lv_obj_set_style_radius(tile, 32, 0);
    lv_obj_set_style_bg_color(tile, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    /*
     * 不用阴影：软件渲染下阴影要让绘制区外扩 16px，而 LV_DRAW_SW_SHADOW_CACHE_SIZE=0
     * 意味着每帧重绘都要重跑一遍模糊。滚动时 4 块磁贴的阴影就够把帧率拖垮，
     * 改用一圈比底色略暗的细边勾轮廓，视觉差别很小但便宜得多。
     */
    lv_obj_set_style_shadow_width(tile, 0, 0);
    lv_obj_set_style_border_width(tile, 1, 0);
    lv_obj_set_style_border_color(tile, lv_color_hex(shade_color(color, 62)), 0);
    lv_obj_set_style_border_opa(tile, LV_OPA_40, 0);
    lv_obj_set_style_pad_all(tile, 0, 0);
    lv_obj_set_scrollable(tile, false);
    lv_obj_set_clickable(tile, true);
    lv_obj_align(tile, LV_ALIGN_CENTER, x, y);
    tap_gesture_attach(tile);
    return tile;
}

/**
 * @brief 磁贴底部一行名字
 *
 * 有整幅磁贴图时一律不画：图本身已经把用途说清楚了（怀表 / 仪表 / 音符 / 齿轮 / 头像），
 * 再压一行"弹球""骑行"是多余信息，还挤占 132px 里最值钱的下半部分。
 *
 * 只有**回退磁贴**（未知 app，没有 icon-<id>.bin，只剩一个烙印首字母）才画名字，
 * 否则一个孤零零的字母完全看不出是什么。真要全部关掉，把这里改成 return 即可。
 */
static void tile_caption(lv_obj_t *tile, const char *title)
{
    lv_obj_t *name = lv_label_create(tile);
    lv_obj_set_width(name, TILE_SIZE - 16);
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_label_set_text(name, title);
    lv_obj_set_style_text_color(name, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(name, cjk_font_or(14, &lv_font_montserrat_14), 0);
    lv_obj_align(name, LV_ALIGN_BOTTOM_MID, 0, -7);
}

static void create_app_tile(lv_obj_t *page, const image_entry_t *entry, int index,
                            int32_t x, int32_t y)
{
    const app_look_t *look = lookup_app(entry->file);
    const uint32_t color = (look != NULL) ? look->color : palette_color(entry->file);

    lv_obj_t *tile = create_tile(page, x, y, color);
    lv_obj_add_event_cb(tile, on_tile_released, LV_EVENT_RELEASED, (void *)(intptr_t)index);

    /*
     * 优先用 app 自带的整幅磁贴图（pack_storage 把 icon-<id>.png 转成 LVGL 二进制），
     * 贴上了磁贴自己的底色/边框就退出；没有图才回退到"烙印汉字/首字母"。
     */
    uint8_t *icon_data = NULL;
    size_t icon_size = 0;
    bool icon_ok = false;

    if (image_store_read_icon(entry->file, &icon_data, &icon_size)) {
        icon_ok = tile_art_attach(tile, icon_data, icon_size, entry->file);
    }

    if (!icon_ok) {
        char fallback[4] = { 0 };
        const char *glyph = NULL;
        const lv_font_t *font = NULL;

        if (look != NULL) {
            glyph = look->glyph;
            font = cjk_font_or(44, &lv_font_montserrat_40);
        } else {
            /* 未知 app：用项目名首字母，ASCII 直接用 Montserrat，避免中文字库缺字形 */
            char c = (entry->name[0] != '\0') ? entry->name[0] : '?';
            if (c >= 'a' && c <= 'z') {
                c = (char)(c - 'a' + 'A');
            }
            fallback[0] = c;
            glyph = fallback;
            font = &lv_font_montserrat_40;
        }
        tile_stamp(tile, glyph, color, font);

        /* 回退磁贴只有一个烙印字/首字母，必须靠名字说明是什么 */
        if (entry->name[0] != '\0') {
            tile_caption(tile, entry->name);
        }
    }
}

/* 设置也是最后一格磁贴，和 app 平级 */
static void create_settings_tile(lv_obj_t *page, int32_t x, int32_t y)
{
    const uint32_t color = 0x6E6E92;

    lv_obj_t *tile = create_tile(page, x, y, color);
    lv_obj_add_event_cb(tile, on_settings_released, LV_EVENT_RELEASED, NULL);

    /* 设置格没有对应的 app 镜像，图标名是固定的 icon-settings.bin */
    uint8_t *icon_data = NULL;
    size_t icon_size = 0;
    if (image_store_read_icon_named("icon-settings.bin", &icon_data, &icon_size) &&
            tile_art_attach(tile, icon_data, icon_size, "settings")) {
        return;
    }

    /* 没有设置图：回退到烙印齿轮（齿轮符号只有 Montserrat 有字形，不能用中文字体） */
    tile_stamp(tile, LV_SYMBOL_SETTINGS, color, &lv_font_montserrat_40);
    tile_caption(tile, "设置");
}

static void dots_update(int page)
{
    for (int i = 0; i < s_dot_count; i++) {
        const uint32_t color = (i == page) ? UI_COLOR_ACCENT_2 : UI_COLOR_DIM;
        lv_obj_set_style_bg_color(s_dots[i], lv_color_hex(color), 0);
    }
}

/** @brief 滚动一开始就记时刻：松手那一下要按"刚滑过"处理，不能当点击 */
static void on_pager_scroll_begin(lv_event_t *event)
{
    (void)event;
    s_scroll_begin_tick = lv_tick_get();
}

static void on_pager_scroll_end(lv_event_t *event)
{
    (void)event;

    /*
     * 惯性滚停后取最近的整页：过半页就翻，不到半页退回去。
     * 收尾用 ANIM_ON 平滑过渡——ANIM_OFF 会把惯性一刀切断，
     * 观感就是"手指一离开立刻弹回原处"。
     */
    const int32_t x = lv_obj_get_scroll_x(s_pager);
    int page = (x + 466 / 2) / 466;
    if (page < 0) {
        page = 0;
    } else if (page >= s_page_count) {
        page = s_page_count - 1;
    }

    const int32_t target = page * 466;
    if (x != target) {
        lv_obj_scroll_to_x(s_pager, target, LV_ANIM_ON);
    }
    dots_update(page);
}

/*
 * 顶部状态栏：Wi-Fi 图标 | 时间 | 电量
 * 宽度 240 是按圆屏 y≈32 处的可用弦宽取的（上下都留了边）。
 */
static void create_status_bar(lv_obj_t *screen)
{
    lv_obj_t *bar = lv_obj_create(screen);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, 240, 26);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 32);
    lv_obj_set_scrollable(bar, false);

    /*
     * 不用 flex 分配宽度：时间单独居中（相对状态栏居中 = 相对屏幕居中），
     * 两侧图标各自贴边，时间就不会因为左右内容宽度不同而偏。
     */
    s_clock_label = lv_label_create(bar);
    lv_label_set_text(s_clock_label, "--:--");
    lv_obj_set_style_text_color(s_clock_label, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_set_style_text_font(s_clock_label, &lv_font_montserrat_20, 0);
    lv_obj_align(s_clock_label, LV_ALIGN_CENTER, 0, 0);

    s_wifi_icon = lv_label_create(bar);
    lv_label_set_text(s_wifi_icon, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_color(s_wifi_icon, lv_color_hex(UI_COLOR_DIM), 0);
    lv_obj_set_style_text_font(s_wifi_icon, &lv_font_montserrat_20, 0);
    /* 离左边缘留一点距离，避免贴到圆屏弧线 */
    lv_obj_align(s_wifi_icon, LV_ALIGN_LEFT_MID, 16, 0);

    lv_obj_t *bat_box = lv_obj_create(bar);
    lv_obj_remove_style_all(bat_box);
    lv_obj_set_size(bat_box, LV_SIZE_CONTENT, 26);
    lv_obj_align(bat_box, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_flex_flow(bat_box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bat_box, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bat_box, 4, 0);
    lv_obj_set_scrollable(bat_box, false);

    s_bat_charge = lv_label_create(bat_box);
    lv_label_set_text(s_bat_charge, "");
    lv_obj_set_style_text_color(s_bat_charge, lv_color_hex(UI_COLOR_WARN), 0);
    lv_obj_set_style_text_font(s_bat_charge, &lv_font_montserrat_16, 0);

    s_bat_icon = lv_label_create(bat_box);
    lv_label_set_text(s_bat_icon, LV_SYMBOL_BATTERY_EMPTY);
    lv_obj_set_style_text_color(s_bat_icon, lv_color_hex(UI_COLOR_DIM), 0);
    lv_obj_set_style_text_font(s_bat_icon, &lv_font_montserrat_20, 0);

    s_bat_text = lv_label_create(bat_box);
    lv_label_set_text(s_bat_text, "");
    lv_obj_set_style_text_color(s_bat_text, lv_color_hex(COLOR_MUTED), 0);
    lv_obj_set_style_text_font(s_bat_text, &lv_font_montserrat_14, 0);
}

static void create_overlay(lv_obj_t *screen)
{
    s_overlay = lv_obj_create(screen);
    lv_obj_set_size(s_overlay, 466, 466);
    lv_obj_align(s_overlay, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_overlay, 0, 0);
    lv_obj_set_style_radius(s_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_overlay, 0, 0);
    lv_obj_set_scrollable(s_overlay, false);
    lv_obj_set_clickable(s_overlay, true);
    lv_obj_add_event_cb(s_overlay, on_overlay_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_set_hidden(s_overlay, true);

    /*
     * 加载动画：与屏幕同心的圆环，12 点起顺时针闭合；圆周内侧一圈短棒随进度点亮。
     * 不显示标题 / 百分比 —— 圆环闭合本身就是"装完了"。
     *
     * 直径 268（原来 400 的 2/3）：圆环收小后中间留出空间放图标，
     * 一眼就能看出"正在装什么 / 装完了 / 装挂了"。
     * 阶段配色：擦写前期偏紫（准备）→ 中段转青（写 ota 槽）→ 末尾转绿（收尾重启），
     * 颜色随进度插值过渡，最后一色和 accent 一致，DONE 切色时不会跳。
     */
    loading_ring_cfg_t ring_cfg = {
        .diameter = 268,
        .tick_count = 60,
        .accent = lv_color_hex(COLOR_OK),
        .track = lv_color_hex(UI_COLOR_TRACK),
        .error = lv_color_hex(COLOR_ERR),
        .phase = {
            lv_color_hex(UI_COLOR_ACCENT),      /* 0%   准备：擦除目标槽 */
            lv_color_hex(UI_COLOR_ACCENT_2),    /* 50%  写入镜像 */
            lv_color_hex(COLOR_OK),             /* 100% 收尾：校验 + 切启动分区 */
        },
        .phase_count = 3,
        .center_symbol = LV_SYMBOL_DOWNLOAD,
        .center_font = &lv_font_montserrat_40,
    };
    s_ring = loading_ring_create(s_overlay, &ring_cfg);
    lv_obj_align(s_ring, LV_ALIGN_CENTER, 0, 0);

    /* 失败原因仍用文字给出（写进 ota_0 失败时用户需要知道为什么），平时整块隐藏。
     * 位置压到圆环下方：圆环直径 268，半径 134，再留一点呼吸空间。 */
    s_overlay_msg = lv_label_create(s_overlay);
    lv_label_set_text(s_overlay_msg, "");
    lv_obj_set_style_text_color(s_overlay_msg, lv_color_hex(COLOR_ERR), 0);
    lv_obj_set_style_text_font(s_overlay_msg, cjk_font_or(14, &lv_font_montserrat_14), 0);
    lv_obj_set_style_text_align(s_overlay_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_overlay_msg, 240);
    lv_obj_align(s_overlay_msg, LV_ALIGN_CENTER, 0, 146);
    lv_obj_add_flag(s_overlay_msg, LV_OBJ_FLAG_HIDDEN);
}

/* -------------------------------------------------------------------------- */

static void poll_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    /* 电源键单击 = 息屏/亮屏；息屏期间触摸设备被禁用，界面不响应任何点击 */
    if (battery_power_key_clicked()) {
        screen_power_toggle();
    }

    image_install_status_t status;
    image_install_status(&status);
    if (status.state == IMAGE_INSTALL_IDLE) {
        return;
    }

    overlay_show(true);

    switch (status.state) {
    case IMAGE_INSTALL_RUNNING:
        s_done_ticks = 0;
        s_done_wait = 0;
        loading_ring_set_state(s_ring, LOADING_RING_WORKING);
        loading_ring_set_progress(s_ring, status.percent);
        lv_obj_add_flag(s_overlay_msg, LV_OBJ_FLAG_HIDDEN);
        break;

    case IMAGE_INSTALL_DONE:
        loading_ring_set_state(s_ring, LOADING_RING_DONE);
        loading_ring_set_progress(s_ring, 100);
        lv_obj_add_flag(s_overlay_msg, LV_OBJ_FLAG_HIDDEN);
        /*
         * 一定要等圆环真正闭合再重启。
         * 缓存命中的安装是"秒完成"（数据早就在槽里），如果没有这道判断，
         * 界面还停在 1/4 圈就被 esp_restart 打断，看起来像根本没装。
         * s_done_wait 只是兜底：万一动画因为别的原因停了，4 s 后照样重启。
         */
        if (loading_ring_get_progress(s_ring) >= 995) {
            if (++s_done_ticks >= 4) {      /* 闭合后再停 0.4 s */
                esp_restart();
            }
        }
        else if (++s_done_wait >= 40) {
            esp_restart();
        }
        break;

    case IMAGE_INSTALL_FAILED:
        loading_ring_set_state(s_ring, LOADING_RING_ERROR);
        if (status.message[0] != '\0') {
            lv_label_set_text(s_overlay_msg, status.message);
            lv_obj_clear_flag(s_overlay_msg, LV_OBJ_FLAG_HIDDEN);
        }
        if (++s_failed_ticks >= 50) {
            image_install_reset();
            s_failed_ticks = 0;
            overlay_show(false);
        }
        break;

    default:
        break;
    }
}

/* -------------------------------------------------------------------------- */

static const char *battery_symbol(uint8_t percent)
{
    if (percent >= 90) {
        return LV_SYMBOL_BATTERY_FULL;
    }
    if (percent >= 70) {
        return LV_SYMBOL_BATTERY_3;
    }
    if (percent >= 45) {
        return LV_SYMBOL_BATTERY_2;
    }
    if (percent >= 20) {
        return LV_SYMBOL_BATTERY_1;
    }
    return LV_SYMBOL_BATTERY_EMPTY;
}

/** 每秒刷新时间与 Wi-Fi 图标；电量 30 s 一次，避免频繁占用 I2C */
static void status_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    static int battery_ticks = 0;

    char hhmm[8];
    clock_sync_hhmm(hhmm, sizeof(hhmm));
    if (s_clock_label != NULL && strcmp(lv_label_get_text(s_clock_label), hhmm) != 0) {
        lv_label_set_text(s_clock_label, hhmm);
    }

    if (s_wifi_icon != NULL) {
        const wifi_config_state_t state = wifi_config_get_state();
        uint32_t color = UI_COLOR_DIM;
        if (state == WIFI_CFG_STATE_CONNECTED) {
            color = UI_COLOR_OK;
        } else if (state == WIFI_CFG_STATE_CONNECTING) {
            color = UI_COLOR_WARN;
        }
        lv_obj_set_style_text_color(s_wifi_icon, lv_color_hex(color), 0);
    }

    if (battery_ticks-- > 0) {
        return;
    }
    battery_ticks = 30;

    battery_info_t info;
    if (battery_read(&info) != ESP_OK) {
        return;
    }

    if (!info.present) {
        lv_label_set_text(s_bat_icon, LV_SYMBOL_BATTERY_EMPTY);
        lv_obj_set_style_text_color(s_bat_icon, lv_color_hex(UI_COLOR_DIM), 0);
        lv_label_set_text(s_bat_charge, "");
        lv_label_set_text(s_bat_text, "");
        return;
    }

    /* 图标配色：充电黄 / 满电绿 / 其余白；百分比文字固定灰色 */
    uint32_t icon_color = UI_COLOR_TEXT;
    if (info.charging) {
        icon_color = UI_COLOR_WARN;
    } else if (info.percent >= 100) {
        icon_color = UI_COLOR_OK;
    }

    lv_label_set_text(s_bat_icon, battery_symbol(info.percent));
    lv_obj_set_style_text_color(s_bat_icon, lv_color_hex(icon_color), 0);
    lv_label_set_text(s_bat_charge, info.charging ? LV_SYMBOL_CHARGE : "");

    char pct_text[8];
    snprintf(pct_text, sizeof(pct_text), "%u%%", (unsigned)info.percent);
    lv_label_set_text(s_bat_text, pct_text);

    ESP_LOGI(TAG, "battery %u%% %u mV charging=%d",
             (unsigned)info.percent, (unsigned)info.millivolt, (int)info.charging);
}

/** @brief 释放所有已加载的磁贴图标（像素在 PSRAM，必须显式归还） */
static void icons_release(void)
{
    for (size_t i = 0; i < sizeof(s_icon_buf) / sizeof(s_icon_buf[0]); i++) {
        if (s_icon_buf[i] != NULL) {
            heap_caps_free(s_icon_buf[i]);
            s_icon_buf[i] = NULL;
        }
    }
    memset(s_icon_dsc, 0, sizeof(s_icon_dsc));
    s_icon_slot = 0;
}

/**
 * @brief 拆掉上一份界面
 *
 * selector_ui_create() 目前只在启动时调一次，但重建（重新扫描镜像后刷新列表）
 * 是迟早要加的功能，这里先把资源收干净：定时器只留一套、控件连同图标缓冲一起清掉。
 * 顺序很关键——控件持有 lv_image_dsc_t 指针，必须先删控件再放缓冲。
 */
static void ui_dispose(void)
{
    if (s_poll_timer != NULL) {
        lv_timer_delete(s_poll_timer);
        s_poll_timer = NULL;
    }
    if (s_status_timer != NULL) {
        lv_timer_delete(s_status_timer);
        s_status_timer = NULL;
    }

    lv_obj_t *screen = lv_screen_active();
    if (screen != NULL) {
        lv_obj_clean(screen);
    }

    s_wifi_icon = NULL;
    s_clock_label = NULL;
    s_bat_charge = NULL;
    s_bat_icon = NULL;
    s_bat_text = NULL;
    s_overlay = NULL;
    s_overlay_msg = NULL;
    s_ring = NULL;
    s_pager = NULL;
    for (size_t i = 0; i < sizeof(s_dots) / sizeof(s_dots[0]); i++) {
        s_dots[i] = NULL;
    }
    s_page_count = 0;
    s_dot_count = 0;
    s_done_ticks = 0;
    s_done_wait = 0;
    s_failed_ticks = 0;

    icons_release();
}

void selector_ui_create(
    const image_entry_t *images,
    int count,
    size_t fs_total,
    size_t fs_used,
    selector_select_cb_t cb
)
{
    /* 首次调用时屏幕是空的、所有静态指针都是 NULL，dispose 相当于空操作 */
    ui_dispose();

    s_images = images;
    s_count = count;
    s_select_cb = cb;

    /*
     * 触摸手感：LVGL 默认 scroll_limit=10（手指挪 10px 才开始滚，明显发黏）、
     * throw=10。收紧到 4 让页面立刻跟手，throw 压到 9 避免一甩冲过头。
     */
    for (lv_indev_t *indev = lv_indev_get_next(NULL); indev != NULL;
         indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            lv_indev_set_scroll_limit(indev, PAGER_SCROLL_LIMIT_PX);
            lv_indev_set_scroll_throw(indev, PAGER_SCROLL_THROW);
        }
    }

    lv_obj_t *screen = lv_screen_active();
    ui_bg_apply(screen);
    lv_obj_set_scrollable(screen, false);

    /*
     * 圆屏布局约束：可视区域是 466x466 的内切圆（半径 233，圆心 233,233）。
     * 所有内容控制在半径 200 以内，否则会被物理圆边裁掉、且触摸点不到。
     *   y=40  处可用半宽约 155
     *   y=100 处约 205
     *   y=320 处约 219
     *   y=400 处约 152
     */
    create_status_bar(screen);

    /*
     * 应用网格：横向分页，每页 2x2 个磁贴，最后一格固定是设置。
     * 用"可横向滚动的容器 + 吸附"来实现翻页，省掉自己写手势识别。
     */
    const int tile_total = count + 1;
    s_page_count = (tile_total + TILES_PER_PAGE - 1) / TILES_PER_PAGE;
    if (s_page_count > PAGER_MAX_PAGES) {
        s_page_count = PAGER_MAX_PAGES;
    }

    s_pager = lv_obj_create(screen);
    lv_obj_set_size(s_pager, 466, 466);
    lv_obj_center(s_pager);
    lv_obj_set_style_bg_opa(s_pager, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_pager, 0, 0);
    lv_obj_set_style_radius(s_pager, 0, 0);
    lv_obj_set_style_pad_all(s_pager, 0, 0);
    /* pad_row / pad_column 是 flex 的项间距，pad_all 管不到；
     * 留一点点都会让第 N 页累积 N×间距 的偏移 */
    lv_obj_set_style_pad_row(s_pager, 0, 0);
    lv_obj_set_style_pad_column(s_pager, 0, 0);
    lv_obj_set_style_anim_duration(s_pager, PAGER_SNAP_MS, 0);
    lv_obj_set_scroll_dir(s_pager, LV_DIR_HOR);
    /*
     * 关掉内置吸附，松手后由 on_pager_scroll_end 自己收到整页：
     * 内置 SNAP 在松手瞬间就和惯性抢方向，页面常滑到一半被拽回去。
     */
    lv_obj_set_scroll_snap_x(s_pager, LV_SCROLL_SNAP_NONE);
    lv_obj_set_scrollbar_mode(s_pager, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(s_pager, LV_FLEX_FLOW_ROW);
    lv_obj_add_event_cb(s_pager, on_pager_scroll_begin, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(s_pager, on_pager_scroll_end, LV_EVENT_SCROLL_END, NULL);

    for (int page = 0; page < s_page_count; page++) {
        lv_obj_t *page_obj = lv_obj_create(s_pager);
        lv_obj_set_size(page_obj, 466, 466);
        lv_obj_set_style_bg_opa(page_obj, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(page_obj, 0, 0);
        lv_obj_set_style_radius(page_obj, 0, 0);
        lv_obj_set_style_pad_all(page_obj, 0, 0);
        lv_obj_set_style_pad_row(page_obj, 0, 0);
        lv_obj_set_style_pad_column(page_obj, 0, 0);
        lv_obj_set_scrollable(page_obj, false);

        if (count == 0) {
            /* 空库：提示 + 一个居中的设置磁贴，否则右上角孤零零一格很奇怪 */
            lv_obj_t *hint = lv_label_create(page_obj);
            lv_label_set_text(hint, "镜像库为空\n\n用 tools/pack_storage.ps1 打包\n再刷 storage 分区");
            lv_obj_set_style_text_color(hint, lv_color_hex(COLOR_MUTED), 0);
            lv_obj_set_style_text_font(hint, cjk_font_or(14, &lv_font_montserrat_14), 0);
            lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_align(hint, LV_ALIGN_CENTER, 0, -110);
            create_settings_tile(page_obj, 0, 50);
            continue;
        }

        for (int slot = 0; slot < TILES_PER_PAGE; slot++) {
            const int idx = page * TILES_PER_PAGE + slot;
            if (idx > count) {
                break;                  /* idx == count 是设置格，再往后就没有了 */
            }

            const int32_t x = (slot % 2 == 0) ? -TILE_OFF : TILE_OFF;
            const int32_t y = (slot < 2) ? -TILE_OFF : TILE_OFF;

            if (idx < count) {
                create_app_tile(page_obj, &images[idx], idx, x, y);
            } else {
                create_settings_tile(page_obj, x, y);
            }
        }
    }

    /* 页码点：画在 pager 之后，保证在最上层且不跟着滑动；只有一页就不放点 */
    s_dot_count = (s_page_count > 1) ? s_page_count : 0;
    for (int i = 0; i < s_dot_count; i++) {
        s_dots[i] = lv_obj_create(screen);
        lv_obj_set_size(s_dots[i], 6, 6);
        lv_obj_set_style_radius(s_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(s_dots[i], LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(s_dots[i], lv_color_hex(UI_COLOR_DIM), 0);
        lv_obj_set_style_border_width(s_dots[i], 0, 0);
        lv_obj_set_style_pad_all(s_dots[i], 0, 0);
        lv_obj_set_scrollable(s_dots[i], false);
        lv_obj_align(s_dots[i], LV_ALIGN_CENTER,
                     (int32_t)(i - (s_page_count - 1) / 2) * PAGE_DOT_GAP, PAGE_DOT_Y);
    }
    dots_update(0);

    /* 存储用量：选中的行写在设置页，这里只留日志方便排查 */
    ESP_LOGI(TAG, "storage %u/%u bytes, %d app(s), %d page(s)",
             (unsigned)fs_used, (unsigned)fs_total, count, s_page_count);

    create_overlay(screen);

    s_created_tick = lv_tick_get();
    s_poll_timer = lv_timer_create(poll_timer_cb, 100, NULL);
    s_status_timer = lv_timer_create(status_timer_cb, 1000, NULL);
    status_timer_cb(NULL);   /* 首帧就带上时间/电量，不用等 1 s */
}
