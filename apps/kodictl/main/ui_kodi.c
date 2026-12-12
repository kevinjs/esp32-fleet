/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * kodictl 界面
 *
 * 一屏遥控器 + 一个设置浮层：
 *   - 摇杆页：状态、D-pad、返回、主页；
 *   - 播放页：进度弧、曲目/时间、上一段/播放暂停/下一段；
 *   - 下滑卡片：音量、静音、电源、设置；
 *   - 设置页：mDNS 扫描结果、手动 IP/端口/用户名/密码、连接；
 *   - 电源菜单：关机 / 重启，都必须二次确认。
 *
 * 所有网络调用都在 kodi_client 的 worker 里，UI 只读快照，不阻塞 LVGL。
 */
#include "ui_kodi.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "esp_log.h"
#include "esp_lv_adapter_display.h"
#include "esp_lv_adapter_input.h"
#include "lvgl.h"

#include "cjk_font.h"
#include "kodi_client.h"
#include "kodi_discovery.h"
#include "kodi_store.h"
#include "tap_gesture.h"
#include "ui_bg.h"
#include "wifi_config.h"

static const char *TAG = "kodictl.ui";

#define UI_SIZE 466

#define COL_TEXT   0xF2F2F2
#define COL_DIM    0x8A8A99
#define COL_IDLE   0x4A4A55
#define COL_ACCENT 0x35D0FF
#define COL_OK     0x35D07F
#define COL_WARN   0xE5B454
#define COL_REW    0xB98CFF   /* 倒带的预览色：和「往前跳」的琥珀色区分开 */
#define COL_ERR    0xE05A6A
#define COL_CARD   0x101018
#define COL_BTN    0x141A22

/* 两页共用的状态行（摇杆页 / 播放页各一个 label，位置一致）。
   曲目名、副标题、进度只在播放页出现 —— 摇杆页只负责方向和返回/主页。 */
static lv_obj_t *s_status;

static lv_obj_t *s_status_p;
static lv_obj_t *s_title_p;
static lv_obj_t *s_subtitle_p;
static lv_obj_t *s_time_p;

static lv_obj_t *s_arc;         /* 播放页的环形进度弧 */

/* 播放/暂停图标（播放页）；文字随 Kodi 状态在 PLAY / PAUSE 之间切。
   导航页没有播放键 —— 那一页只负责方向、返回、主页。 */
static lv_obj_t *s_play_icon_play;
static bool s_showing_playing;  /* 上一次的播放状态，避免每 200 ms 重设图标 */

/* 左右分页：page 0 = 摇杆（方向键），page 1 = 播放控制（弧 + 传输按钮）。
   两页都铺在 pager 里，页面本体全透明，渐变背景钉在屏幕上，滑动只搬元素。 */
#define PAGE_NAV       0
#define PAGE_PLAY      1
#define PAGE_COUNT     2
#define PAGE_SNAP_MS   140      /* 松手后吸附到整页的时间，与 watch / game 一致 */
#define PAGE_SCROLL_LIMIT_PX 4  /* 手指挪几 px 就开始跟手（默认 10 太钝） */
#define PAGE_SCROLL_THROW    35 /* 松手后每帧衰减 throw%，剩下 (100-throw)% 继续滑。
                                   LVGL 默认 10 只掉 10%/帧，600 px/s 的甩动要飘两秒多才停；
                                   35 时惯性额外位移只有 30 px 左右，剩下的交给吸附动画。 */
/* 松手时挪过这个距离就翻页。按半屏（233 px）算的话手指要滑到屏幕边缘才切，
   松手还回弹，手感很钝；90 px ≈ 1/5 屏，跟住方向就翻。 */
#define PAGE_SNAP_THRESHOLD_PX 90

/* 播放页进度环：恢复贴着屏幕内沿的大圈（Ø440，弧线离边 13 px）。
   之前缩到 312 是为了躲开触摸，现在弧根本不接收触摸、seek 也要二次确认，
   这个尺寸就没有必要了 —— 大圈在小圆屏上更显眼，进度一眼能看清。 */
#define PLAY_ARC_D      440
#define PLAY_ARC_R      (PLAY_ARC_D / 2 - 1)  /* 弧线中心半径（控件半径 220 减去线宽一半） */
#define ARC_HIT_PX      30      /* 点击离弧线多远还算点在环上 */
#define ARC_CONFIRM_TOL_PCT 4   /* 第二次点击落在目标 ±4% 内才算确认，否则重选目标 */
#define ARC_PREVIEW_PTS 20      /* 预览虚线的点数 */
#define ARC_PREVIEW_R   (PLAY_ARC_R - 10) /* 虚线画在弧内侧，外侧就贴到屏幕边了 */
#define ARC_PREVIEW_MS  6000    /* 预览多久没确认就作废：3 秒太紧，看清提示再去点就过期了 */

static lv_obj_t *s_pager;
static lv_obj_t *s_page_nav;
static lv_obj_t *s_page_play;
static lv_obj_t *s_dot_nav;
static lv_obj_t *s_dot_play;
static int s_page = PAGE_NAV;
static lv_timer_t *s_tick;

/* 方向键：十字四个圆键 + 中心 OK。
   Kodi 的 Input.ExecuteAction 只有 up/down/left/right 四个值，没有斜向也没有量级，
   所以不做模拟摇杆 —— 一个 Ø200 的球在这里没有第二个维度可以花，只会带来
   死区、迟滞、主分量判定这一堆为了「别让一次拖动发三条命令」而存在的逻辑。 */
#define DPAD_BTN_D    64        /* 方向键直径 */
#define DPAD_BTN_DIST 78        /* 方向键圆心到屏幕圆心的距离 */
#define DPAD_OK_D     72        /* 中心 OK 直径 */
#define DPAD_FIRST_REPEAT_MS 420 /* 按住多久开始连发：短按不会多走一格 */
#define DPAD_REPEAT_MS 200      /* 之后每 200ms 一格，按住翻页也够快 */

static const char *s_dpad_dir;         /* 当前按住的方向名，NULL = 没按 */
static int64_t s_dpad_next_ms;         /* 下一次允许连发的时间戳 */
static bool s_dpad_sent;               /* 本次按下已经发过命令（松手时别再补一条） */
static lv_obj_t *s_status_ip;          /* 摇杆页第二行：已连接的 Kodi 地址 */

/* 环形进度弧：只显示，不接收触摸（触摸全交给 pager，横滑和下拉才不会被它吃掉）。
   seek 改成「点目标 -> 虚线预览 -> 再点确认」两步，状态放在下面这几个变量里。 */
static lv_obj_t *s_arc_dots[ARC_PREVIEW_PTS];
static lv_obj_t *s_arc_target;         /* 目标位置的小圆环 */
static lv_obj_t *s_seek_hint;          /* 「再点一次跳到 12:34」 */
static int s_seek_pct = -1;            /* 待确认的目标百分比，-1 = 没有 */
static uint32_t s_seek_pct_ms;

/* 方向键按下时先关掉 pager 的横向滚动：按住方向看列表时手指难免蹭一蹭，
   PAGE_SCROLL_LIMIT_PX 只有 4 px，不锁就把页翻走了。松手（或按下丢失）立刻还回去。 */
static void pager_lock_scroll(bool lock)
{
    if (s_pager == NULL) {
        return;
    }
    lv_obj_set_scroll_dir(s_pager, lock ? LV_DIR_NONE : LV_DIR_HOR);
}

/* -------------------------------------------------------------------------- */
/*  顶部下滑卡片：音量 / 静音 / 电源 / 设置                                     */
/* -------------------------------------------------------------------------- */

/* 卡片 300×148、顶边落在 y=56：圆屏在 y=56 处只剩 ±151 的可用宽度
   （sqrt(233² - 177²) ≈ 151.5），再宽两个上角就会被面板裁掉。
   低频操作（音量、静音、电源、设置）都收在这里，主界面只留方向键或传输控制。 */
#define DD_W            300
#define DD_H            148
#define DD_TOP_Y        56
#define DD_HIDE_OFF     (DD_H + 40)
#define DD_TOP_ZONE     100     /* 顶部这么多像素内按下才认下滑手势 */
#define DD_TRIGGER      30      /* 下拖这么多像素展开 */
#define DD_AUTO_HIDE_MS 3000    /* 无操作自动收起，与 volume_overlay 保持一致 */
#define DD_SHOW_GUARD_MS 500    /* 刚滑出来那一下的松手 CLICKED 不算“点外面” */
#define DD_ANIM_MS      180
#define DD_SEND_MIN_MS  80      /* 音量节流：命令队列很浅，不节流会丢 */

static lv_obj_t *s_dd;
static lv_obj_t *s_dd_vol;
static lv_obj_t *s_dd_vol_value;
static lv_timer_t *s_dd_hide_timer;
static bool      s_dd_open;
static bool      s_dd_dragging;      /* 正在拖音量滑杆，别让轮询覆盖 */
static int       s_dd_last_sent = -1;
static uint32_t  s_dd_last_send_ms;
static uint32_t  s_dd_vol_hold_ms;
static uint32_t  s_dd_shown_ms;
static lv_point_t s_dd_press;

static void dd_show(void);
static void dd_hide(void);

/* 设置浮层 */
static lv_obj_t *s_settings;
static lv_obj_t *s_settings_content;
static lv_obj_t *s_scan_status;
static lv_obj_t *s_scan_list;
static lv_obj_t *s_host_ta;
static lv_obj_t *s_port_ta;
static lv_obj_t *s_user_ta;
static lv_obj_t *s_pass_ta;
static lv_obj_t *s_keyboard;

/* 单字段编辑层：466 圆屏放不下「4 个输入框 + 键盘」，也不能靠上移表单来腾地方
   —— 在 FOCUSED 里移动包含 textarea 的容器，指针释放时命中测试就跑到别处了，
   焦点会丢，键盘绑定的 textarea 变 NULL，退格自然没反应。
   所以编辑动作单独开一层，原表单一个像素都不动。 */
static lv_obj_t *s_edit_layer;
static lv_obj_t *s_edit_title;
static lv_obj_t *s_edit_ta;
static lv_obj_t *s_edit_source;

/* 电源菜单 */
static lv_obj_t *s_power_menu;

static kodi_target_t s_found[6];
static int s_found_count;
static bool s_scanning;
static bool s_seeking;          /* seek 后一小段时间内不让轮询覆盖弧 */
static uint32_t s_seek_hold_ms;

/* -------------------------------------------------------------------------- */
/*  基础控件                                                                   */
/* -------------------------------------------------------------------------- */

static lv_obj_t *label_create(lv_obj_t *parent, const char *text,
                              const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_label_set_text(label, text);
    return label;
}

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

static lv_obj_t *pill_create(lv_obj_t *parent, const char *text,
                             int32_t x, int32_t y, int32_t w, int32_t h,
                             uint32_t color, lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_scrollable(btn, false);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, h / 2, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x22303C), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(color), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_CENTER, x, y);

    lv_obj_t *label = label_create(btn, text, cjk_font_or(16, &lv_font_montserrat_16), color);
    lv_obj_center(label);

    tap_gesture_attach(btn);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_RELEASED, user_data);
    return btn;
}

/* 圆形图标按钮：传输控制、电源、设置、静音都用它。
   图标一律用 LVGL 内建 Montserrat 里的 LV_SYMBOL_*（FontAwesome 字形），
   不再「线框里套两个汉字」—— 播放/暂停/上一首/下一首/电源/齿轮都是业界通用形状。 */
static lv_obj_t *icon_btn_create(lv_obj_t *parent, const char *symbol,
                                 const lv_font_t *font, int32_t x, int32_t y,
                                 int32_t d, uint32_t color,
                                 lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_scrollable(btn, false);
    lv_obj_set_size(btn, d, d);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x22303C), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(color), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_CENTER, x, y);

    lv_obj_t *icon = label_create(btn, symbol, font, color);
    lv_obj_center(icon);

    tap_gesture_attach(btn);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_RELEASED, user_data);
    return btn;
}

/* 系统键（返回 / 主页）：胶囊形 + 图标 + 中文，和方向键的圆形分开一个形状层级。
   早前返回键也是一个「←」圆按钮，和十字键的左方向长得一模一样 —— 同一个形状、
   同一个字形、两种语义，只能靠位置猜。加文字是最省事也最不会歧义的解法，
   顺带把「系统操作」和「方向操作」用形状区分开。 */
static void pill_btn_create(lv_obj_t *parent, const char *symbol, const char *text,
                            int32_t x, int32_t y, int32_t w, lv_event_cb_t cb,
                            void *user_data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_scrollable(btn, false);
    lv_obj_set_size(btn, w, 48);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x22303C), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(COL_IDLE), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_CENTER, x, y);

    /* 图标 + 文字横排居中：2 px 的行内间隙靠 flex 的 pad_column 控制 */
    lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btn, 5, 0);
    label_create(btn, symbol, &lv_font_montserrat_16, COL_DIM);
    label_create(btn, text, cjk_font_or(14, &lv_font_montserrat_14), COL_TEXT);

    tap_gesture_attach(btn);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_RELEASED, user_data);
}

static lv_obj_t *card_create(lv_obj_t *parent, int32_t w, int32_t h,
                             int32_t x, int32_t y, uint32_t border)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_scrollable(card, false);
    lv_obj_set_size(card, w, h);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(border), 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_align(card, LV_ALIGN_CENTER, x, y);
    return card;
}

static void format_time(int64_t ms, char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return;
    }
    if (ms < 0) {
        ms = 0;
    }
    const int64_t total_s = ms / 1000;
    const int64_t h = total_s / 3600;
    const int64_t m = (total_s / 60) % 60;
    const int64_t s = total_s % 60;

    /* 先拼到足够大的本地缓冲，再按目标长度拷出，避免 snprintf 目标
       尺寸不定时触发 -Wformat-truncation。 */
    char tmp[72];
    if (h > 0) {
        snprintf(tmp, sizeof(tmp), "%lld:%02lld:%02lld",
                 (long long)h, (long long)m, (long long)s);
    } else {
        snprintf(tmp, sizeof(tmp), "%02lld:%02lld", (long long)m, (long long)s);
    }
    size_t n = strlen(tmp);
    if (n >= out_size) {
        n = out_size - 1;
    }
    memcpy(out, tmp, n);
    out[n] = '\0';
}

/* -------------------------------------------------------------------------- */
/*  回调                                                                       */
/* -------------------------------------------------------------------------- */

static void on_nav(lv_event_t *event)
{
    const char *action = (const char *)lv_event_get_user_data(event);
    if (tap_gesture_was_tap() && action != NULL) {
        kodi_client_nav(action);
    }
}

static void on_play(lv_event_t *event)
{
    (void)event;
    if (tap_gesture_was_tap()) {
        kodi_client_play_pause();
    }
}

/* 快退 / 快进：走 Kodi 的 step（smallbackward / smallforward），
   步长由 Kodi 自己的「跳过步长」设置决定，比在这里写死 10 秒更符合用户预期。 */
static void on_seek_back(lv_event_t *event)
{
    (void)event;
    if (tap_gesture_was_tap()) {
        kodi_client_seek_step("smallbackward");
    }
}

static void on_seek_fwd(lv_event_t *event)
{
    (void)event;
    if (tap_gesture_was_tap()) {
        kodi_client_seek_step("smallforward");
    }
}

static void on_mute(lv_event_t *event)
{
    (void)event;
    if (tap_gesture_was_tap()) {
        kodi_client_mute();
    }
}

/* 静音键：喇叭图标 + 静音时叠一道红色斜杠（业界通用的「禁用」叠加）。就摆在原来
   音量喇叭的位置，点一下发 Kodi 的 mute。lv_line 只保存点数组的指针，
   所以点必须是静态存储。 */
static lv_point_precise_t s_mute_slash_pts[2];
static lv_obj_t *s_mute_icon;
static lv_obj_t *s_mute_slash;
static bool s_showing_muted;    /* 上一次的静音状态：只在状态变化时改样式 */

static void mute_btn_create(lv_obj_t *parent, int32_t x, int32_t y)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_scrollable(btn, false);
    lv_obj_set_size(btn, 44, 44);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_TOP_LEFT, x, y);
    lv_obj_set_ext_click_area(btn, 8);   /* 44 px 的圆手指点得中的下限 */

    s_mute_icon = label_create(btn, LV_SYMBOL_VOLUME_MID, &lv_font_montserrat_20, COL_TEXT);
    lv_obj_center(s_mute_icon);

    s_mute_slash = lv_line_create(btn);
    lv_obj_set_size(s_mute_slash, 26, 26);
    s_mute_slash_pts[0].x = 24;
    s_mute_slash_pts[0].y = 2;
    s_mute_slash_pts[1].x = 2;
    s_mute_slash_pts[1].y = 24;
    lv_line_set_points(s_mute_slash, s_mute_slash_pts, 2);
    lv_obj_set_style_line_width(s_mute_slash, 3, 0);
    lv_obj_set_style_line_color(s_mute_slash, lv_color_hex(COL_ERR), 0);
    lv_obj_set_style_line_rounded(s_mute_slash, true, 0);
    lv_obj_center(s_mute_slash);
    /* 默认不静音：只有喇叭，没有斜杠 */
    lv_obj_add_flag(s_mute_slash, LV_OBJ_FLAG_HIDDEN);
    /* 线不能吃点击，否则点在斜杠上就落不到按钮 */
    lv_obj_clear_flag(s_mute_slash, LV_OBJ_FLAG_CLICKABLE);

    tap_gesture_attach(btn);
    lv_obj_add_event_cb(btn, on_mute, LV_EVENT_RELEASED, NULL);
}

/* 音量图标跟静音状态走：正常是喇叭，静音时变成「喇叭 + 红斜杠」。
   只在状态翻转时改，轮询每秒一次，不该每帧重设一次样式。 */
static void mute_icon_sync(bool muted)
{
    if (s_mute_slash == NULL || s_showing_muted == muted) {
        return;
    }
    s_showing_muted = muted;
    if (muted) {
        lv_obj_clear_flag(s_mute_slash, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_mute_slash, LV_OBJ_FLAG_HIDDEN);
    }
}

/* -------------------------------------------------------------------------- */
/*  环形进度弧                                                                 */
/* -------------------------------------------------------------------------- */

/* 从触点反算百分比：0% 在 12 点，顺时针一整圈。
   故意不读 lv_arc 自己的值 —— 它内部有 slew rate 限速（chg_rate），
   快速点一下立刻松手时值还没追到目标角度，seek 会落在半路。 */
static int arc_percent_at(lv_point_t p)
{
    const int32_t c = UI_SIZE / 2;
    const int32_t dx = p.x - c;
    const int32_t dy = p.y - c;
    if (dx == 0 && dy == 0) {
        return -1;
    }

    /* atan2f 的 0° 在 3 点方向、顺时针为正（屏幕 y 向下），加 90° 挪到 12 点 */
    float deg = atan2f((float)dy, (float)dx) * 57.2957795f + 90.0f;
    while (deg < 0.0f) {
        deg += 360.0f;
    }
    while (deg >= 360.0f) {
        deg -= 360.0f;
    }

    int percent = (int)(deg / 3.6f + 0.5f);
    if (percent > 100) {
        percent = 100;
    }
    return percent;
}

/* 百分比 -> 屏幕坐标：0% 在 12 点，顺时针 */
static void arc_pt_at(int percent, int32_t r, lv_point_t *out)
{
    const float rad = ((float)percent * 3.6f - 90.0f) * 0.0174532925f;
    out->x = (int32_t)((float)(UI_SIZE / 2) + cosf(rad) * (float)r);
    out->y = (int32_t)((float)(UI_SIZE / 2) + sinf(rad) * (float)r);
}

static void seek_preview_clear(void)
{
    s_seek_pct = -1;
    for (int i = 0; i < ARC_PREVIEW_PTS; i++) {
        if (s_arc_dots[i] != NULL) {
            lv_obj_add_flag(s_arc_dots[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_arc_target != NULL) {
        lv_obj_add_flag(s_arc_target, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_seek_hint != NULL) {
        lv_obj_add_flag(s_seek_hint, LV_OBJ_FLAG_HIDDEN);
    }
}

/* 第一次点击：在弧的内侧把「当前位置 -> 目标」这一段用一串小圆点画出来，
   并在目标处放一个空心环、圈内提示「再点一次跳到 / 倒回 xx:xx」。
   LVGL 9 的虚线只给 line 用（line_dash_width），arc 没有，所以自己摆点。

   点只走两点之间的那一段：往前跳是顺时针，往前倒带是逆时针。早期版本不管方向
   一律顺时针补 span（`span += 100`），倒带时就会绕整圈画过去 —— 明明只想退 10%，
   屏幕上看却是「要跨过全片」，还盖住了已经播过的那段。
   方向用颜色区分：往前跳=琥珀，倒带=紫，提示文案也跟着换。 */
static void seek_preview_set(int percent, int64_t duration_ms)
{
    if (s_arc == NULL) {
        return;
    }
    s_seek_pct = percent;
    s_seek_pct_ms = lv_tick_get();

    const int cur = lv_arc_get_value(s_arc);
    const int span = percent - cur;                  /* 负数 = 倒带 */
    const uint32_t color = (span < 0) ? COL_REW : COL_WARN;

    /* 跨度越小点越少；正好点在当前位置就不画点，只留目标环和提示 */
    int count = LV_ABS(span) * ARC_PREVIEW_PTS / 100;
    if (count < 2 && span != 0) {
        count = 2;
    }
    if (count > ARC_PREVIEW_PTS) {
        count = ARC_PREVIEW_PTS;
    }

    for (int i = 0; i < ARC_PREVIEW_PTS; i++) {
        if (s_arc_dots[i] == NULL) {
            continue;
        }
        if (i >= count) {
            lv_obj_add_flag(s_arc_dots[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_set_style_bg_color(s_arc_dots[i], lv_color_hex(color), 0);
        const int p = cur + span * (i + 1) / (count + 1);
        lv_point_t pt;
        arc_pt_at(p, ARC_PREVIEW_R, &pt);
        lv_obj_set_pos(s_arc_dots[i], pt.x - 2, pt.y - 2);
        lv_obj_clear_flag(s_arc_dots[i], LV_OBJ_FLAG_HIDDEN);
    }

    if (s_arc_target != NULL) {
        lv_point_t pt;
        arc_pt_at(percent, ARC_PREVIEW_R, &pt);
        lv_obj_set_style_border_color(s_arc_target, lv_color_hex(color), 0);
        lv_obj_set_pos(s_arc_target, pt.x - 5, pt.y - 5);
        lv_obj_clear_flag(s_arc_target, LV_OBJ_FLAG_HIDDEN);
    }

    if (s_seek_hint != NULL) {
        char t[16] = "--:--";
        format_time(duration_ms * percent / 100, t, sizeof(t));
        lv_label_set_text_fmt(s_seek_hint, span < 0 ? "再点一次倒回 %s" : "再点一次跳到 %s", t);
        lv_obj_set_style_text_color(s_seek_hint, lv_color_hex(color), 0);
        lv_obj_clear_flag(s_seek_hint, LV_OBJ_FLAG_HIDDEN);
    }
}

/* 点在环带上 = 选目标 / 确认。弧本身不接收触摸，这个判定挂在 screen 的点击上，
   所以弧上的横滑仍然是翻页、从顶部下拉仍然是拉卡片。 */
static void on_arc_click(lv_point_t p)
{
    if (s_arc == NULL) {
        return;
    }
    const int32_t c = UI_SIZE / 2;
    const int32_t dx = p.x - c;
    const int32_t dy = p.y - c;
    const float dist = sqrtf((float)(dx * dx + dy * dy));
    if (fabsf(dist - (float)PLAY_ARC_R) > (float)ARC_HIT_PX) {
        return;     /* 圆里的曲目名、时间、底部按钮都不在环带上 */
    }

    kodi_status_t st;
    kodi_client_status(&st);
    if (st.duration_ms <= 0) {
        return;     /* 没有时长（没在播放）就没有可跳的位置 */
    }

    const int pct = arc_percent_at(p);
    if (pct < 0) {
        return;
    }

    /* 第二下点在同一处 -> 真的跳；点在别处 -> 把目标挪过去重新预览 */
    if (s_seek_pct >= 0 && LV_ABS(pct - s_seek_pct) <= ARC_CONFIRM_TOL_PCT) {
        kodi_client_seek_percent(pct);
        lv_arc_set_value(s_arc, pct);
        s_seeking = true;
        s_seek_hold_ms = lv_tick_get();
        seek_preview_clear();
        return;
    }
    seek_preview_set(pct, st.duration_ms);
}

/* -------------------------------------------------------------------------- */
/*  五维摇杆                                                                   */
/* -------------------------------------------------------------------------- */

/* -------------------------------------------------------------------------- */
/*  十字方向键                                                                 */
/* -------------------------------------------------------------------------- */

/* 按下只记状态、不立刻发命令：先关掉 pager 的横向滚动，并起一个连发计时。
   这样「从方向键上起手横滑」既不会发出错误方向，也不会把页翻走（tap_gesture 会
   在松手时告诉我们这次到底是不是轻点）。 */
static void on_dpad_pressed(lv_event_t *event)
{
    s_dpad_dir = (const char *)lv_event_get_user_data(event);
    s_dpad_sent = false;
    s_dpad_next_ms = lv_tick_get() + DPAD_FIRST_REPEAT_MS;
    pager_lock_scroll(true);
}

/* 松手：轻点补发一条，按住则连发已经在 tick 里发过（s_dpad_sent），不再重复。
   无论是哪一种，都要清状态并解锁 —— PRESS_LOST（手指滑出键面）也走这里。 */
static void on_dpad_released(lv_event_t *event)
{
    (void)event;
    if (s_dpad_dir != NULL && !s_dpad_sent && tap_gesture_was_tap()) {
        kodi_client_nav(s_dpad_dir);
    }
    s_dpad_dir = NULL;
    s_dpad_sent = false;
    pager_lock_scroll(false);
}

/* 中心的 OK：轻点发 select。没有「按住」语义，所以不参与连发也不锁页。 */
static void on_ok_click(lv_event_t *event)
{
    (void)event;
    if (tap_gesture_was_tap()) {
        kodi_client_nav("select");
    }
}

/* -------------------------------------------------------------------------- */
/*  顶部下滑卡片                                                               */
/* -------------------------------------------------------------------------- */

static void dd_vol_label_update(int volume)
{
    if (s_dd_vol_value == NULL) {
        return;
    }
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    char buf[8];
    snprintf(buf, sizeof(buf), "%d", volume);
    label_set(s_dd_vol_value, buf);
}

/** @brief 音量下发，节流 DD_SEND_MIN_MS；force = 松手时的补发 */
static void dd_vol_send(int volume, bool force)
{
    const uint32_t now = lv_tick_get();
    if (!force) {
        if (volume == s_dd_last_sent) {
            return;
        }
        if ((now - s_dd_last_send_ms) < DD_SEND_MIN_MS) {
            return;
        }
    }
    s_dd_last_send_ms = now;
    s_dd_last_sent = volume;
    s_dd_vol_hold_ms = now;
    kodi_client_set_volume(volume);
}

static void dd_restart_hide(void)
{
    if (s_dd_hide_timer == NULL) {
        return;
    }
    lv_timer_reset(s_dd_hide_timer);
    lv_timer_resume(s_dd_hide_timer);
}

static void dd_translate_cb(void *obj, int32_t value)
{
    lv_obj_set_style_translate_y((lv_obj_t *)obj, value, 0);
}

static void dd_animate(int32_t from, int32_t to, lv_anim_completed_cb_t done)
{
    if (s_dd == NULL) {
        return;
    }
    /* 同一属性上只留一个动画：快速开关时旧动画还在改 translate_y 会和新的打架，
       表现为卡片卡在半路或闪一下 */
    lv_anim_delete(s_dd, dd_translate_cb);

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, s_dd);
    lv_anim_set_exec_cb(&anim, dd_translate_cb);
    lv_anim_set_values(&anim, from, to);
    lv_anim_set_time(&anim, DD_ANIM_MS);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    if (done != NULL) {
        lv_anim_set_completed_cb(&anim, done);
    }
    lv_anim_start(&anim);
}

static void dd_hide_done(lv_anim_t *anim)
{
    (void)anim;
    if (s_dd != NULL && !s_dd_open) {
        lv_obj_add_flag(s_dd, LV_OBJ_FLAG_HIDDEN);
    }
}

static void dd_auto_hide_cb(lv_timer_t *timer)
{
    /* 必须 pause 而不是 repeat_count(1)：后者会让 LVGL 用完一次就删掉计时器，
       句柄悬空后下一次 reset 就是野指针 */
    lv_timer_pause(timer);
    dd_hide();
}

/** @brief 用轮询快照刷新滑杆；音量未知（-1）时保持原值，别显示成 0 */
static void dd_sync_volume(void)
{
    kodi_status_t st;
    kodi_client_status(&st);
    if (st.volume < 0) {
        return;
    }
    const int volume = st.volume > 100 ? 100 : st.volume;
    if (s_dd_vol != NULL) {
        lv_slider_set_value(s_dd_vol, volume, LV_ANIM_OFF);
    }
    dd_vol_label_update(volume);
    s_dd_last_sent = volume;
    s_dd_vol_hold_ms = lv_tick_get();
}

static void dd_show(void)
{
    if (s_dd == NULL || s_dd_open) {
        return;
    }
    s_dd_open = true;
    s_dd_shown_ms = lv_tick_get();
    /* 卡片盖住大半个圆，没确认的 seek 预览留着只会让人以为卡片上也有虚线 */
    seek_preview_clear();
    lv_obj_remove_flag(s_dd, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_dd);
    dd_sync_volume();
    dd_animate(-DD_HIDE_OFF, 0, NULL);
    dd_restart_hide();
}

static void dd_hide(void)
{
    if (s_dd == NULL || !s_dd_open) {
        return;
    }
    s_dd_open = false;
    if (s_dd_hide_timer != NULL) {
        lv_timer_pause(s_dd_hide_timer);
    }
    dd_animate(0, -DD_HIDE_OFF, dd_hide_done);
}

static void on_dd_vol_changed(lv_event_t *event)
{
    (void)event;
    if (s_dd_vol == NULL) {
        return;
    }
    const int volume = (int)lv_slider_get_value(s_dd_vol);
    dd_vol_label_update(volume);
    dd_vol_send(volume, false);
    dd_restart_hide();
}

static void on_dd_vol_pressed(lv_event_t *event)
{
    (void)event;
    s_dd_dragging = true;
    dd_restart_hide();
}

static void on_dd_vol_released(lv_event_t *event)
{
    (void)event;
    /* 拖快的时候中间几档会被 80 ms 节流丢掉，松手补发一次终值 */
    s_dd_dragging = false;
    if (s_dd_vol != NULL) {
        dd_vol_send((int)lv_slider_get_value(s_dd_vol), true);
    }
    dd_restart_hide();
}

/* ---- 顶部下拉手势（挂在屏幕上，只有圆的顶部空白区能触发） ---- */

static void on_scr_pressed(lv_event_t *event)
{
    (void)event;
    lv_indev_t *indev = lv_indev_active();
    if (indev != NULL) {
        lv_indev_get_point(indev, &s_dd_press);
    }
}

static void on_scr_pressing(lv_event_t *event)
{
    (void)event;
    if (s_dd_open || s_dd_press.y > DD_TOP_ZONE) {
        return;
    }
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) {
        return;
    }
    lv_point_t now;
    lv_indev_get_point(indev, &now);
    const int32_t dy = now.y - s_dd_press.y;
    /* 只认以纵向为主的下拖：横向滑页会带一点向下的斜度，不判主方向就会边翻页边拉卡片 */
    if (dy >= DD_TRIGGER && dy > LV_ABS(now.x - s_dd_press.x)) {
        dd_show();
    }
}

static void on_scr_clicked(lv_event_t *event)
{
    (void)event;
    lv_indev_t *indev = lv_indev_active();
    lv_point_t p = { 0, 0 };
    const bool has_point = (indev != NULL);
    if (has_point) {
        lv_indev_get_point(indev, &p);
    }

    if (s_dd_open) {
        /* 刚滑出来那一下的松手也会冒一个 CLICKED，不能当成“点外面收起” */
        if (lv_tick_get() - s_dd_shown_ms < DD_SHOW_GUARD_MS) {
            return;
        }
        if (has_point) {
            lv_area_t a;
            lv_obj_get_coords(s_dd, &a);
            if (p.x >= a.x1 && p.x <= a.x2 && p.y >= a.y1 && p.y <= a.y2) {
                return;
            }
        }
        dd_hide();
        return;
    }

    /* 播放页的进度环：点目标 -> 虚线预览 -> 再点确认。弧自己不接触摸，
       判定放在这里，靠落点到圆心的距离区分「点在环带上」和「点在圆内」。 */
    if (s_page == PAGE_PLAY && has_point) {
        on_arc_click(p);
    }
}

static void on_power_menu(lv_event_t *event)
{
    (void)event;
    if (!tap_gesture_was_tap()) {
        return;
    }
    if (kodi_client_state() != KODI_STATE_READY) {
        return;
    }
    dd_hide();
    lv_obj_clear_flag(s_power_menu, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_power_menu);
}

static void on_power_cancel(lv_event_t *event)
{
    (void)event;
    if (tap_gesture_was_tap()) {
        lv_obj_add_flag(s_power_menu, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_shutdown(lv_event_t *event)
{
    (void)event;
    if (!tap_gesture_was_tap()) {
        return;
    }
    kodi_client_power("shutdown");
    lv_obj_add_flag(s_power_menu, LV_OBJ_FLAG_HIDDEN);
}

static void on_reboot(lv_event_t *event)
{
    (void)event;
    if (!tap_gesture_was_tap()) {
        return;
    }
    kodi_client_power("reboot");
    lv_obj_add_flag(s_power_menu, LV_OBJ_FLAG_HIDDEN);
}

static void on_settings_open(lv_event_t *event)
{
    (void)event;
    if (!tap_gesture_was_tap()) {
        return;
    }
    dd_hide();
    if (s_keyboard != NULL) {
        lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_edit_layer != NULL) {
        lv_obj_add_flag(s_edit_layer, LV_OBJ_FLAG_HIDDEN);
        s_edit_source = NULL;
    }
    if (s_settings_content != NULL) {
        lv_obj_set_y(s_settings_content, 0);
    }
    lv_obj_clear_flag(s_settings, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_settings);
}

/* 收起设置层。关闭按钮 / 连接成功都走这里：
   浮层、单字段编辑层、键盘必须一起藏，少藏一样就会剩半层压在遥控页上。 */
static void settings_hide(void)
{
    if (s_keyboard != NULL) {
        lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_edit_layer != NULL) {
        lv_obj_add_flag(s_edit_layer, LV_OBJ_FLAG_HIDDEN);
        s_edit_source = NULL;
    }
    if (s_settings_content != NULL) {
        lv_obj_set_y(s_settings_content, 0);
    }
    lv_obj_add_flag(s_settings, LV_OBJ_FLAG_HIDDEN);
    /* 设置层是全屏不透明覆盖，隐藏后必须整屏重画，
       否则圆屏边缘会残留上一次的像素，看起来像两页叠在一起。 */
    lv_obj_invalidate(lv_scr_act());
}

static void on_settings_close(lv_event_t *event)
{
    (void)event;
    /* 关闭不做防误触判定：一旦点不动，用户就只能看到浮层盖住遥控页。 */
    settings_hide();
}

/* 点某个输入框 → 打开单字段编辑层。原表单一个像素都不动，避免移动父容器把焦点弄丢。 */
static void on_ta_clicked(lv_event_t *event)
{
    lv_obj_t *ta = (lv_obj_t *)lv_event_get_target(event);
    if (ta == NULL || s_edit_layer == NULL || s_edit_ta == NULL || s_keyboard == NULL) {
        return;
    }

    const bool is_pass = (ta == s_pass_ta);
    const char *title = "IP 地址";
    if (ta == s_port_ta) {
        title = "端口";
    } else if (ta == s_user_ta) {
        title = "用户名";
    } else if (is_pass) {
        title = "密码";
    }

    s_edit_source = ta;

    lv_label_set_text(s_edit_title, title);
    lv_textarea_set_password_mode(s_edit_ta, is_pass);
    lv_textarea_set_max_length(s_edit_ta, is_pass ? KODI_PASS_MAX - 1 : 63);
    /* 端口只收数字；NULL = 不限字符 */
    lv_textarea_set_accepted_chars(s_edit_ta, ta == s_port_ta ? "0123456789" : NULL);
    lv_textarea_set_text(s_edit_ta, lv_textarea_get_text(ta));

    lv_obj_clear_flag(s_edit_layer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_edit_layer);

    lv_keyboard_set_textarea(s_keyboard, s_edit_ta);
    lv_obj_clear_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_keyboard);
}

/* 键盘的 ✓（READY）回写并关闭编辑层；✕（CANCEL）丢弃本次修改。 */
static void on_kb_done(lv_event_t *event)
{
    const lv_event_code_t code = lv_event_get_code(event);

    if (s_keyboard != NULL) {
        lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    }

    if (s_edit_layer != NULL && !lv_obj_has_flag(s_edit_layer, LV_OBJ_FLAG_HIDDEN)) {
        if (code == LV_EVENT_READY && s_edit_source != NULL && s_edit_ta != NULL) {
            lv_textarea_set_text(s_edit_source, lv_textarea_get_text(s_edit_ta));
        }
        lv_obj_add_flag(s_edit_layer, LV_OBJ_FLAG_HIDDEN);
        s_edit_source = NULL;
    }

    lv_obj_invalidate(lv_scr_act());
}

static void on_pick_device(lv_event_t *event)
{
    if (!tap_gesture_was_tap()) {
        return;
    }
    kodi_target_t *t = (kodi_target_t *)lv_event_get_user_data(event);
    if (t == NULL) {
        return;
    }
    if (s_host_ta != NULL) {
        lv_textarea_set_text(s_host_ta, t->host);
    }
    if (s_port_ta != NULL) {
        char port[8];
        snprintf(port, sizeof(port), "%u", (unsigned)t->port);
        lv_textarea_set_text(s_port_ta, port);
    }
    if (s_scan_status != NULL) {
        char text[96];
        snprintf(text, sizeof(text), "已选择 %s", t->name[0] ? t->name : t->host);
        lv_label_set_text(s_scan_status, text);
    }
}

/* -------------------------------------------------------------------------- */
/*  mDNS 扫描                                                                  */
/* -------------------------------------------------------------------------- */

static void scan_task(void *arg)
{
    (void)arg;

    kodi_target_t found[6];
    int count = 0;
    const esp_err_t err = kodi_discovery_scan(found, 6, &count);

    if (bsp_display_lock(1000) == ESP_OK) {
        s_found_count = 0;
        if (s_scan_list != NULL) {
            lv_obj_clean(s_scan_list);
        }

        if (err == ESP_OK && count > 0) {
            s_found_count = count > 6 ? 6 : count;
            for (int i = 0; i < s_found_count; i++) {
                s_found[i] = found[i];
                if (s_scan_list == NULL) {
                    continue;
                }
                lv_obj_t *row = lv_button_create(s_scan_list);
                lv_obj_set_scrollable(row, false);
                lv_obj_set_size(row, 290, 40);
                lv_obj_set_style_radius(row, 10, 0);
                lv_obj_set_style_bg_color(row, lv_color_hex(COL_BTN), 0);
                lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
                lv_obj_set_style_border_width(row, 1, 0);
                lv_obj_set_style_border_color(row, lv_color_hex(COL_IDLE), 0);
                lv_obj_set_style_pad_all(row, 0, 0);

                char text[128];
                /* 精度限定：name 最长 64、host 最长 48，不限定精度时
                   -Wformat-truncation 会按最坏情况报错。 */
                snprintf(text, sizeof(text), "%.32s\n%.40s:%u",
                         s_found[i].name[0] ? s_found[i].name : "Kodi",
                         s_found[i].host, (unsigned)s_found[i].port);
                lv_obj_t *label = label_create(row, text,
                                               cjk_font_or(12, &lv_font_montserrat_14), COL_TEXT);
                lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_center(label);

                tap_gesture_attach(row);
                lv_obj_add_event_cb(row, on_pick_device, LV_EVENT_RELEASED, &s_found[i]);
            }
            if (s_scan_status != NULL) {
                char text[64];
                snprintf(text, sizeof(text), "发现 %d 台 Kodi，点选填入", s_found_count);
                lv_label_set_text(s_scan_status, text);
            }
        } else {
            if (s_scan_status != NULL) {
                lv_label_set_text(s_scan_status,
                                  err == ESP_ERR_INVALID_STATE
                                      ? "Wi-Fi 未连接，先回 selector 配网"
                                      : "未发现 Kodi（检查服务公告设置）");
            }
        }

        s_scanning = false;
        bsp_display_unlock();
    } else {
        s_scanning = false;
    }

    vTaskDelete(NULL);
}

static void on_scan(lv_event_t *event)
{
    if (!tap_gesture_was_tap() || s_scanning) {
        return;
    }
    if (wifi_config_get_state() != WIFI_CFG_STATE_CONNECTED) {
        if (s_scan_status != NULL) {
            lv_label_set_text(s_scan_status, "Wi-Fi 未连接，先回 selector 配网");
        }
        return;
    }

    s_scanning = true;
    if (s_scan_status != NULL) {
        lv_label_set_text(s_scan_status, "扫描中…（约 3 秒）");
    }
    if (xTaskCreate(scan_task, "kodictl.scan", 8192, NULL, 4, NULL) != pdPASS) {
        s_scanning = false;
        if (s_scan_status != NULL) {
            lv_label_set_text(s_scan_status, "创建扫描任务失败");
        }
    }
}

/* -------------------------------------------------------------------------- */
/*  连接                                                                       */
/* -------------------------------------------------------------------------- */

static void on_connect(lv_event_t *event)
{
    if (!tap_gesture_was_tap()) {
        return;
    }

    kodi_target_t t = {0};
    snprintf(t.host, sizeof(t.host), "%s",
             s_host_ta != NULL ? lv_textarea_get_text(s_host_ta) : "");
    snprintf(t.user, sizeof(t.user), "%s",
             s_user_ta != NULL ? lv_textarea_get_text(s_user_ta) : "");
    snprintf(t.pass, sizeof(t.pass), "%s",
             s_pass_ta != NULL ? lv_textarea_get_text(s_pass_ta) : "");

    const char *port_text = s_port_ta != NULL ? lv_textarea_get_text(s_port_ta) : "8080";
    int port = atoi(port_text);
    if (port <= 0 || port > 65535) {
        port = 8080;
    }
    t.port = (uint16_t)port;

    /* 如果刚从扫描列表里选过，把显示名和 uuid 一起带上，方便下次识别 */
    for (int i = 0; i < s_found_count; i++) {
        if (strcmp(s_found[i].host, t.host) == 0 &&
            s_found[i].port == t.port) {
            snprintf(t.name, sizeof(t.name), "%s", s_found[i].name);
            snprintf(t.uuid, sizeof(t.uuid), "%s", s_found[i].uuid);
            break;
        }
    }

    if (t.host[0] == '\0') {
        if (s_scan_status != NULL) {
            lv_label_set_text(s_scan_status, "请输入 Kodi 的 IP 地址");
        }
        return;
    }

    const esp_err_t err = kodi_store_save(&t);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "save target: %s", esp_err_to_name(err));
    }

    kodi_client_configure(&t);
    if (s_scan_status != NULL) {
        lv_label_set_text(s_scan_status, "连接中…");
    }
    settings_hide();
}

/* -------------------------------------------------------------------------- */
/*  界面构建                                                                   */
/* -------------------------------------------------------------------------- */

/* 下滑卡片：音量滑杆 + 静音 / 停止 / 电源 / 设置。
   贴在圆的顶部，从屏幕顶端下拖 30px 展开，2.2 秒无操作自动收起。 */
static void build_dropdown(lv_obj_t *scr)
{
    s_dd = lv_obj_create(scr);
    lv_obj_set_size(s_dd, DD_W, DD_H);
    lv_obj_align(s_dd, LV_ALIGN_TOP_MID, 0, DD_TOP_Y);
    lv_obj_set_style_radius(s_dd, 26, 0);
    lv_obj_set_style_bg_color(s_dd, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(s_dd, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_dd, 1, 0);
    lv_obj_set_style_border_color(s_dd, lv_color_hex(COL_IDLE), 0);
    lv_obj_set_style_pad_all(s_dd, 0, 0);
    lv_obj_clear_flag(s_dd, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_translate_y(s_dd, -DD_HIDE_OFF, 0);
    lv_obj_add_flag(s_dd, LV_OBJ_FLAG_HIDDEN);

    /* 顶部小横条：暗示这里可以上下滑 */
    lv_obj_t *grab = lv_obj_create(s_dd);
    lv_obj_set_size(grab, 42, 4);
    lv_obj_align(grab, LV_ALIGN_TOP_MID, 0, 8);
    lv_obj_set_style_radius(grab, 2, 0);
    lv_obj_set_style_bg_color(grab, lv_color_hex(COL_IDLE), 0);
    lv_obj_set_style_bg_opa(grab, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(grab, 0, 0);
    lv_obj_set_style_pad_all(grab, 0, 0);

    /* 静音键就是原来那个喇叭图标的位置：喇叭 + 红色斜杠（业界通用的静音符号） */
    mute_btn_create(s_dd, 4, 10);

    s_dd_vol = lv_slider_create(s_dd);
    lv_obj_set_size(s_dd_vol, 168, 14);
    lv_obj_align(s_dd_vol, LV_ALIGN_TOP_MID, -10, 25);
    lv_slider_set_range(s_dd_vol, 0, 100);
    lv_slider_set_value(s_dd_vol, 50, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_dd_vol, lv_color_hex(COL_IDLE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_dd_vol, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_dd_vol, 7, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_dd_vol, lv_color_hex(COL_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_dd_vol, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_dd_vol, 7, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_dd_vol, lv_color_hex(COL_TEXT), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_dd_vol, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(s_dd_vol, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_dd_vol, 8, LV_PART_KNOB);   /* 旋钮直径 = 2*8 */
    lv_obj_set_ext_click_area(s_dd_vol, 16);               /* 14px 高的轨道手指点不中 */
    lv_obj_add_event_cb(s_dd_vol, on_dd_vol_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_dd_vol, on_dd_vol_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_dd_vol, on_dd_vol_released, LV_EVENT_RELEASED, NULL);

    s_dd_vol_value = label_create(s_dd, "50", &lv_font_montserrat_16, COL_TEXT);
    lv_obj_align(s_dd_vol_value, LV_ALIGN_TOP_RIGHT, -20, 24);

    /* 系统级操作只剩电源 / 设置。停止键已经搬去播放屏 ——
       卡片里放「停止播放」既不属于音量，也不属于系统，混在这里会让两块界面职责不清。 */
    icon_btn_create(s_dd, LV_SYMBOL_POWER, &lv_font_montserrat_20,
                    -40, 38, 48, COL_ERR, on_power_menu, NULL);
    icon_btn_create(s_dd, LV_SYMBOL_SETTINGS, &lv_font_montserrat_20,
                    40, 38, 48, COL_DIM, on_settings_open, NULL);

    s_dd_hide_timer = lv_timer_create(dd_auto_hide_cb, DD_AUTO_HIDE_MS, NULL);
    lv_timer_pause(s_dd_hide_timer);

    /* 下拉手势挂在屏幕上。圆顶那一片没有可点的控件（标签默认不吃触摸），
       所以按下去的 PRESSED 一定落在 scr 上。 */
    lv_obj_add_event_cb(scr, on_scr_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(scr, on_scr_pressing, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(scr, on_scr_clicked, LV_EVENT_CLICKED, NULL);
}

/* 与视口等大的透明页：自身不滚动、不吃触摸，水平手势交给 pager。
   背景由 ui_bg_apply(scr) 铺一次并钉在屏幕上，两页保持透明 ——
   滑屏时只有元素在动，每帧只搬一张 466×466 的渐变图，不会出现两页各搬一遍的撕裂感。 */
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
    /* 透明页不抢触摸：否则 pager 收不到横向拖动、下拉卡片手势也断了 */
    lv_obj_clear_flag(page, LV_OBJ_FLAG_CLICKABLE);
    return page;
}

/* 顶部状态行（两页各一套，位置完全一致，滑动时看起来就是这一行原地不动）。
   摇杆页只留这一行：曲目名和进度是播放页的事，导航页再放一遍等于把播放状态
   摊在两页上，滑过去以后还多一层重复信息。 */
static void build_status_line(lv_obj_t *page, lv_obj_t **status)
{
    /* 状态：贴顶。圆屏 y=50 处可用宽度约 300 */
    *status = label_create(page, "未配置 Kodi",
                           cjk_font_or(14, &lv_font_montserrat_14), COL_DIM);
    lv_obj_set_width(*status, 300);
    lv_label_set_long_mode(*status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(*status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(*status, LV_ALIGN_CENTER, 0, -183);
}

/* 十键里的一个键：dir 非 NULL 是方向键（按下锁页 + 按住连发），NULL 就是中心 OK。
   外形跟播放页的传输按钮同一套（圆底 + 1 px 描边 + 居中字形），只是没有点击涟漪。 */
static void dpad_btn_create(lv_obj_t *parent, const char *symbol, const lv_font_t *font,
                            int32_t x, int32_t y, int32_t d, uint32_t border,
                            const char *dir)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_scrollable(btn, false);
    lv_obj_set_size(btn, d, d);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x22303C), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(border), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_CENTER, x, y);

    lv_obj_t *icon = label_create(btn, symbol, font, COL_TEXT);
    lv_obj_center(icon);

    tap_gesture_attach(btn);
    if (dir != NULL) {
        lv_obj_add_event_cb(btn, on_dpad_pressed, LV_EVENT_PRESSED, (void *)dir);
        lv_obj_add_event_cb(btn, on_dpad_released, LV_EVENT_RELEASED, NULL);
        lv_obj_add_event_cb(btn, on_dpad_released, LV_EVENT_PRESS_LOST, NULL);
    } else {
        lv_obj_add_event_cb(btn, on_ok_click, LV_EVENT_RELEASED, NULL);
    }
}

/* page 0：方向键 + 返回 / 主页。
   播放中这一页不消失 —— 浏览媒体库、选字幕随时可以滑回来。 */
static void build_page_nav(lv_obj_t *page)
{
    build_status_line(page, &s_status);

    /* 第二行只放「连的是哪台」：IP:端口。比状态行再暗一档，不抢状态的颜色语义 */
    s_status_ip = label_create(page, "", &lv_font_montserrat_14, COL_IDLE);
    lv_obj_set_width(s_status_ip, 300);
    lv_label_set_long_mode(s_status_ip, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(s_status_ip, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_status_ip, LV_ALIGN_CENTER, 0, -163);

    /* 方向键：十字四个圆键 + 中心 OK。Kodi 只有上下左右四个动作，按一次发一条，
       按住 420 ms 后每 200 ms 连发 —— 没有任何模拟量和斜向判定。
       整组上移 14 px：上面是状态行 + 地址两行，下面是 ← / ⌂，这样上下留白才接近。 */
    dpad_btn_create(page, LV_SYMBOL_UP, &lv_font_montserrat_28,
                    0, -14 - DPAD_BTN_DIST, DPAD_BTN_D, COL_IDLE, "up");
    dpad_btn_create(page, LV_SYMBOL_RIGHT, &lv_font_montserrat_28,
                    DPAD_BTN_DIST, -14, DPAD_BTN_D, COL_IDLE, "right");
    dpad_btn_create(page, LV_SYMBOL_DOWN, &lv_font_montserrat_28,
                    0, -14 + DPAD_BTN_DIST, DPAD_BTN_D, COL_IDLE, "down");
    dpad_btn_create(page, LV_SYMBOL_LEFT, &lv_font_montserrat_28,
                    -DPAD_BTN_DIST, -14, DPAD_BTN_D, COL_IDLE, "left");
    dpad_btn_create(page, "OK", &lv_font_montserrat_20,
                    0, -14, DPAD_OK_D, COL_ACCENT, NULL);

    /* 底部只有导航：返回 / 主页。播放/暂停属于播放屏，放在这里职责就重叠了 ——
       导航页管「去哪里」，播放页管「怎么放」，两页各守一边。
       胶囊 + 中文，避免和十字键的左箭头混淆。 */
    pill_btn_create(page, LV_SYMBOL_LEFT, "返回", -58, 157, 104, on_nav, "back");
    pill_btn_create(page, LV_SYMBOL_HOME, "主页", 58, 157, 104, on_nav, "home");
}

/* 预览虚线的一个点。画在弧线内侧 10 px：直接压在 4 px 的青色进度上会糊成一片。
   颜色按方向分：往前跳=琥珀（COL_WARN），倒带=紫（COL_REW），配合提示文案。 */
static lv_obj_t *preview_dot_create(lv_obj_t *parent)
{
    lv_obj_t *dot = lv_obj_create(parent);
    lv_obj_set_size(dot, 4, 4);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(COL_WARN), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_pad_all(dot, 0, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
    return dot;
}

/* page 1：播放控制。Ø440 进度弧 + 圆心曲目名 / 时间 + 三个传输按钮。
   弧只显示、不接触摸：横滑和从顶部下拉都能穿过它，落到 pager / screen 上。 */
static void build_page_play(lv_obj_t *page)
{
    /* 顶部只留状态行，位置与摇杆页完全一致 —— 左右滑动时这一行看起来不动；
       曲目名搬进圆里，和进度放在一起，不再空着一大片。 */
    s_status_p = label_create(page, "未配置 Kodi",
                              cjk_font_or(14, &lv_font_montserrat_14), COL_DIM);
    lv_obj_set_width(s_status_p, 300);
    lv_label_set_long_mode(s_status_p, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(s_status_p, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_status_p, LV_ALIGN_CENTER, 0, -183);

    /* 曲目名：最多两行。文件名是个很长的整体（"Ballerina.2025.1080p..."），
       DOTS 单行会在词边界断不开而继续换行，把下面几行全顶掉，所以固定高度 + WRAP，
       超出的部分裁掉。宽度 260 是 Ø440 圆在 y=-100 处的可用宽度（约 398）之内。 */
    s_title_p = label_create(page, "未在播放",
                             cjk_font_or(16, &lv_font_montserrat_20), COL_TEXT);
    lv_obj_set_width(s_title_p, 260);
    lv_obj_set_height(s_title_p, 44);
    lv_label_set_long_mode(s_title_p, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(s_title_p, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_title_p, LV_ALIGN_CENTER, 0, -100);

    s_subtitle_p = label_create(page, "", cjk_font_or(12, &lv_font_montserrat_14), COL_DIM);
    lv_obj_set_width(s_subtitle_p, 260);
    lv_label_set_long_mode(s_subtitle_p, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(s_subtitle_p, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_subtitle_p, LV_ALIGN_CENTER, 0, -60);

    /* 时间：28 号是这一屏唯一的大字号，压在圆心偏上，给下面的按钮让位 */
    s_time_p = label_create(page, "--:-- / --:--", &lv_font_montserrat_28, COL_TEXT);
    lv_obj_align(s_time_p, LV_ALIGN_CENTER, 0, -16);

    /* 预览提示：点完目标点才出现，确认或 ARC_PREVIEW_MS 后消失 */
    s_seek_hint = label_create(page, "", cjk_font_or(12, &lv_font_montserrat_14), COL_WARN);
    lv_obj_set_width(s_seek_hint, 250);
    lv_obj_set_style_text_align(s_seek_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_seek_hint, LV_ALIGN_CENTER, 0, 22);
    lv_obj_add_flag(s_seek_hint, LV_OBJ_FLAG_HIDDEN);

    /* 进度弧：Ø440，整圈，0% 在 12 点。线宽 4，底轨和进度同半径。 */
    s_arc = lv_arc_create(page);
    lv_obj_set_size(s_arc, PLAY_ARC_D, PLAY_ARC_D);
    lv_obj_center(s_arc);
    lv_arc_set_rotation(s_arc, 270);
    lv_arc_set_bg_angles(s_arc, 0, 360);
    lv_arc_set_range(s_arc, 0, 100);
    lv_arc_set_value(s_arc, 0);
    lv_obj_set_style_arc_width(s_arc, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_arc, 4, LV_PART_INDICATOR);
    /* lv_arc 的指示器半径 = r - 指示器最大 padding（lv_arc_draw 里 indic_r）。
       主题自带的那点 padding 会让亮色进度比灰底轨缩进 10 px 左右，看起来像两个圈，
       所以两侧都显式清零，让底轨和进度严格同半径。 */
    lv_obj_set_style_pad_all(s_arc, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_arc, 0, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_arc, lv_color_hex(COL_IDLE), LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_arc, lv_color_hex(COL_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_arc, LV_OPA_50, LV_PART_MAIN);
    /* 去掉旋钮：4px 的弧上挂个圆点既难看又挡触摸 */
    lv_obj_set_style_bg_opa(s_arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_arc, 0, LV_PART_KNOB);
    /* 关键：弧不接触摸。它铺着 440×440 的方框，一旦可点就会把横滑和下拉手势
       全部吃掉（表现就是「在弧上右滑不翻页」「从顶部拉不出卡片」）。
       点击判定改由 screen 的 CLICKED 做，按到圆心的距离算在不在环带上。 */
    lv_obj_clear_flag(s_arc, LV_OBJ_FLAG_CLICKABLE);

    /* 预览层：目标环 + 一串小圆点。建在文字之后 = 盖在最上面。 */
    s_arc_target = lv_obj_create(page);
    lv_obj_set_size(s_arc_target, 10, 10);
    lv_obj_set_style_radius(s_arc_target, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_arc_target, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_arc_target, 2, 0);
    lv_obj_set_style_border_color(s_arc_target, lv_color_hex(COL_WARN), 0);
    lv_obj_set_style_pad_all(s_arc_target, 0, 0);
    lv_obj_clear_flag(s_arc_target, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_arc_target, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_arc_target, LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < ARC_PREVIEW_PTS; i++) {
        s_arc_dots[i] = preview_dot_create(page);
    }

    /* 三个传输控制，正好对称于圆心（-100 / 0 / +100）：
       ⏮ 后退 / ▶❚❚ 播放暂停 / ⏭ 前进。
       停止键去掉：一行传输控制的标准形状就是这三项，停止（关掉播放器回列表）
       用「暂停 + 返回/主页」同样能到，而且它一进来就把播放键挤成了四个里的第三个，
       一排里唯一的大按钮偏在一边，怎么摆都不平衡。 */
    icon_btn_create(page, LV_SYMBOL_PREV, &lv_font_montserrat_20,
                    -100, 86, 56, COL_DIM, on_seek_back, NULL);
    s_play_icon_play = lv_obj_get_child(
                           icon_btn_create(page, LV_SYMBOL_PLAY, &lv_font_montserrat_28,
                                           0, 86, 68, COL_OK, on_play, NULL), 0);
    icon_btn_create(page, LV_SYMBOL_NEXT, &lv_font_montserrat_20,
                    100, 86, 56, COL_DIM, on_seek_fwd, NULL);
}

/* 页码小圆点：钉在屏幕上不随页滑动，一眼看出还有另一页。
   放在底部而不是顶部：Ø440 的进度弧离顶边只有 13 px，顶上放点必定压在弧轨上。
   底部 y=438（离下沿 28 px）正好落在「摇杆页的 ← / ⌂ 下方 10 px」和
   「播放页弧线内沿 450 的上方 12 px」之间，两页都不碰。 */
static lv_obj_t *dot_create(lv_obj_t *parent, int32_t x)
{
    lv_obj_t *dot = lv_obj_create(parent);
    lv_obj_set_size(dot, 6, 6);
    lv_obj_align(dot, LV_ALIGN_BOTTOM_MID, x, -28);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(COL_IDLE), 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_pad_all(dot, 0, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
    return dot;
}

/* 切页：更新圆点、清掉摇杆的按住状态（长按连发不能翻到后台继续发命令） */
static void pages_show(int page)
{
    if (page < PAGE_NAV) {
        page = PAGE_NAV;
    } else if (page >= PAGE_COUNT) {
        page = PAGE_COUNT - 1;
    }
    s_page = page;

    lv_obj_set_style_bg_color(s_dot_nav,
                              lv_color_hex(page == PAGE_NAV ? COL_ACCENT : COL_IDLE), 0);
    lv_obj_set_style_bg_color(s_dot_play,
                              lv_color_hex(page == PAGE_PLAY ? COL_ACCENT : COL_IDLE), 0);

    if (page != PAGE_NAV) {
        /* 翻页后别再补发方向：按住连发的状态必须断掉，否则滑到播放页还在发 up/down */
        s_dpad_dir = NULL;
        s_dpad_sent = false;
    }
    /* 离开播放页就把没确认的 seek 预览丢掉，回来时不该还挂着一条虚线 */
    if (page != PAGE_PLAY) {
        seek_preview_clear();
    }
}

/* 手指一动就停掉状态轮询：滑动本来就要整屏重画，再让 200 ms 的轮询往里塞脏区，
   每帧会被切得更碎、手感明显发粘。滚完再恢复。 */
static void on_pager_scroll_begin(lv_event_t *event)
{
    (void)event;
    if (s_tick != NULL) {
        lv_timer_pause(s_tick);
    }
}

static void on_pager_scroll_end(lv_event_t *event)
{
    (void)event;
    /* 以"松手时所在页"为基准算位移：往左挪过阈值翻下一页，往右挪过阈值翻上一页。
       不能用绝对位置 x 算 —— 那样从第 1 页往回滑要拖到 x < 466-90 = 376 px 才回退，
       等于要把手指滑满整屏才切，正好是"必须拖到边缘"的根源。
       关掉 LVGL 内建 SNAP 自己算：内建的松手瞬间就和惯性抢方向，常停在两页中间。 */
    const int32_t x = lv_obj_get_scroll_x(s_pager);
    const int32_t delta = x - s_page * UI_SIZE;
    int page = s_page;
    if (delta > PAGE_SNAP_THRESHOLD_PX) {
        page++;
    } else if (delta < -PAGE_SNAP_THRESHOLD_PX) {
        page--;
    }
    if (page < PAGE_NAV) {
        page = PAGE_NAV;
    } else if (page >= PAGE_COUNT) {
        page = PAGE_COUNT - 1;
    }

    const int32_t target = page * UI_SIZE;
    if (x != target) {
        lv_obj_scroll_to_x(s_pager, target, LV_ANIM_ON);
    }
    pages_show(page);

    if (s_tick != NULL) {
        lv_timer_resume(s_tick);
    }
}

/* 触摸手感（与 watch / game 同一套参数）：默认 scroll_limit=10 太钝，
   手指挪 10 px 才开始滚。合成触摸 indev 是在 screen_dump_start() 里才建的，
   比这里晚，所以 main 里还会再调一次 ui_kodi_indev_tuning() 把它也带上。 */
static void apply_indev_tuning(void)
{
    for (lv_indev_t *indev = lv_indev_get_next(NULL); indev != NULL;
            indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            lv_indev_set_scroll_limit(indev, PAGE_SCROLL_LIMIT_PX);
            lv_indev_set_scroll_throw(indev, PAGE_SCROLL_THROW);
        }
    }
}

void ui_kodi_indev_tuning(void)
{
    apply_indev_tuning();
}

/* ---- 分页容器：横向 flex，一页一屏，松手吸附到整页 ---- */
static void build_pager(lv_obj_t *scr)
{
    apply_indev_tuning();

    s_pager = lv_obj_create(scr);
    lv_obj_set_size(s_pager, UI_SIZE, UI_SIZE);
    lv_obj_center(s_pager);
    lv_obj_set_style_bg_opa(s_pager, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_pager, 0, 0);
    lv_obj_set_style_radius(s_pager, 0, 0);
    lv_obj_set_style_pad_all(s_pager, 0, 0);
    lv_obj_set_style_pad_row(s_pager, 0, 0);
    lv_obj_set_style_pad_column(s_pager, 0, 0);
    lv_obj_set_flex_flow(s_pager, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_pager, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(s_pager, LV_DIR_HOR);
    lv_obj_set_scrollbar_mode(s_pager, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_snap_x(s_pager, LV_SCROLL_SNAP_NONE);
    lv_obj_set_style_anim_duration(s_pager, PAGE_SNAP_MS, 0);
    lv_obj_add_event_cb(s_pager, on_pager_scroll_begin, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(s_pager, on_pager_scroll_end, LV_EVENT_SCROLL_END, NULL);
    /* 触摸几乎总落在 pager 上（它铺满整屏、还要负责滚动），而 LVGL 的事件默认
       不往父对象传。下拉卡片的手势挂在 screen 上，不冒泡就永远收不到 ——
       表现就是"下拉卡片没了"。开 EVENT_BUBBLE 让它往上走一层到 screen。 */
    lv_obj_add_flag(s_pager, LV_OBJ_FLAG_EVENT_BUBBLE);

    s_page_nav = page_create(s_pager);
    s_page_play = page_create(s_pager);
    build_page_nav(s_page_nav);
    build_page_play(s_page_play);

    s_dot_nav = dot_create(scr, -8);
    s_dot_play = dot_create(scr, 8);

    build_dropdown(scr);

    /* 起手固定在第 0 页：触摸控制器上电有时会甩一次假触摸，别让它把页面拖偏 */
    lv_obj_scroll_to_x(s_pager, PAGE_NAV * UI_SIZE, LV_ANIM_OFF);
    pages_show(PAGE_NAV);
    lv_obj_update_layout(s_pager);
}

static void build_settings(lv_obj_t *scr)
{
    s_settings = lv_obj_create(scr);
    lv_obj_set_size(s_settings, UI_SIZE, UI_SIZE);
    lv_obj_center(s_settings);
    lv_obj_set_style_bg_color(s_settings, lv_color_hex(0x05050A), 0);
    /* 必须完全不透明：半透明会让底下的遥控页透出来，关掉浮层时看着像两套控件混在一起 */
    lv_obj_set_style_bg_opa(s_settings, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_settings, 0, 0);
    lv_obj_set_style_radius(s_settings, 0, 0);
    lv_obj_set_style_pad_all(s_settings, 0, 0);
    lv_obj_set_scrollable(s_settings, false);
    lv_obj_add_flag(s_settings, LV_OBJ_FLAG_HIDDEN);

    s_settings_content = lv_obj_create(s_settings);
    lv_obj_set_size(s_settings_content, UI_SIZE, UI_SIZE);
    lv_obj_center(s_settings_content);
    lv_obj_set_style_bg_opa(s_settings_content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_settings_content, 0, 0);
    lv_obj_set_style_radius(s_settings_content, 0, 0);
    lv_obj_set_style_pad_all(s_settings_content, 0, 0);
    lv_obj_set_scrollable(s_settings_content, false);

    lv_obj_t *title = label_create(s_settings_content, "连接 Kodi",
                                   cjk_font_or(20, &lv_font_montserrat_20), COL_TEXT);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -197);

    s_scan_status = label_create(s_settings_content, "点“扫描”发现局域网 Kodi",
                                 cjk_font_or(12, &lv_font_montserrat_14), COL_DIM);
    lv_obj_set_width(s_scan_status, 300);
    lv_obj_set_style_text_align(s_scan_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_scan_status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(s_scan_status, LV_ALIGN_CENTER, 0, -171);

    s_scan_list = lv_obj_create(s_settings_content);
    lv_obj_set_size(s_scan_list, 300, 60);
    lv_obj_set_style_bg_opa(s_scan_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_scan_list, 0, 0);
    lv_obj_set_style_pad_all(s_scan_list, 0, 0);
    lv_obj_set_style_pad_row(s_scan_list, 4, 0);
    lv_obj_set_flex_flow(s_scan_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_scan_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_scan_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(s_scan_list, LV_ALIGN_CENTER, 0, -129);

    /* 表单：IP / 端口 / 用户名 / 密码 */
    lv_obj_t *lbl_ip = label_create(s_settings_content, "IP",
                                    cjk_font_or(14, &lv_font_montserrat_14), COL_DIM);
    lv_obj_align(lbl_ip, LV_ALIGN_CENTER, -190, -67);

    s_host_ta = lv_textarea_create(s_settings_content);
    lv_obj_set_size(s_host_ta, 250, 40);
    lv_obj_set_style_bg_color(s_host_ta, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_border_color(s_host_ta, lv_color_hex(COL_IDLE), 0);
    lv_obj_set_style_text_color(s_host_ta, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(s_host_ta, &lv_font_montserrat_16, 0);
    lv_textarea_set_one_line(s_host_ta, true);
    lv_textarea_set_max_length(s_host_ta, KODI_HOST_MAX - 1);
    lv_textarea_set_placeholder_text(s_host_ta, "192.168.1.50");
    lv_obj_align(s_host_ta, LV_ALIGN_CENTER, 40, -67);
    lv_obj_add_event_cb(s_host_ta, on_ta_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_port = label_create(s_settings_content, "端口",
                                      cjk_font_or(14, &lv_font_montserrat_14), COL_DIM);
    lv_obj_align(lbl_port, LV_ALIGN_CENTER, -190, -23);

    s_port_ta = lv_textarea_create(s_settings_content);
    lv_obj_set_size(s_port_ta, 100, 40);
    lv_obj_set_style_bg_color(s_port_ta, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_border_color(s_port_ta, lv_color_hex(COL_IDLE), 0);
    lv_obj_set_style_text_color(s_port_ta, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(s_port_ta, &lv_font_montserrat_16, 0);
    lv_textarea_set_one_line(s_port_ta, true);
    lv_textarea_set_max_length(s_port_ta, 5);
    lv_textarea_set_text(s_port_ta, "8080");
    lv_obj_align(s_port_ta, LV_ALIGN_CENTER, -85, -23);
    lv_obj_add_event_cb(s_port_ta, on_ta_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_user = label_create(s_settings_content, "用户",
                                      cjk_font_or(14, &lv_font_montserrat_14), COL_DIM);
    lv_obj_align(lbl_user, LV_ALIGN_CENTER, -190, 21);

    s_user_ta = lv_textarea_create(s_settings_content);
    lv_obj_set_size(s_user_ta, 250, 40);
    lv_obj_set_style_bg_color(s_user_ta, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_border_color(s_user_ta, lv_color_hex(COL_IDLE), 0);
    lv_obj_set_style_text_color(s_user_ta, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(s_user_ta, &lv_font_montserrat_16, 0);
    lv_textarea_set_one_line(s_user_ta, true);
    lv_textarea_set_max_length(s_user_ta, KODI_USER_MAX - 1);
    lv_textarea_set_placeholder_text(s_user_ta, "kodi");
    lv_obj_align(s_user_ta, LV_ALIGN_CENTER, 40, 21);
    lv_obj_add_event_cb(s_user_ta, on_ta_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_pass = label_create(s_settings_content, "密码",
                                      cjk_font_or(14, &lv_font_montserrat_14), COL_DIM);
    lv_obj_align(lbl_pass, LV_ALIGN_CENTER, -190, 80);

    s_pass_ta = lv_textarea_create(s_settings_content);
    lv_obj_set_size(s_pass_ta, 250, 40);
    lv_obj_set_style_bg_color(s_pass_ta, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_border_color(s_pass_ta, lv_color_hex(COL_IDLE), 0);
    lv_obj_set_style_text_color(s_pass_ta, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(s_pass_ta, &lv_font_montserrat_16, 0);
    lv_textarea_set_one_line(s_pass_ta, true);
    lv_textarea_set_max_length(s_pass_ta, KODI_PASS_MAX - 1);
    lv_textarea_set_password_mode(s_pass_ta, true);
    lv_textarea_set_placeholder_text(s_pass_ta, "Kodi 设置里的密码");
    lv_obj_align(s_pass_ta, LV_ALIGN_CENTER, 40, 65);
    lv_obj_add_event_cb(s_pass_ta, on_ta_clicked, LV_EVENT_CLICKED, NULL);

    pill_create(s_settings_content, "扫描", -125, 117, 100, 40, COL_ACCENT, on_scan, NULL);
    pill_create(s_settings_content, "连接", 0, 117, 100, 40, COL_OK, on_connect, NULL);
    pill_create(s_settings_content, "关闭", 125, 117, 100, 40, COL_DIM, on_settings_close, NULL);

    /* 单字段编辑层：点输入框后在这层里改，原表单一个像素都不动。
       必须建在键盘之前 —— LVGL 里后创建的在更高层，键盘要盖住这一层。 */
    s_edit_layer = lv_obj_create(s_settings);
    lv_obj_set_size(s_edit_layer, UI_SIZE, UI_SIZE);
    lv_obj_center(s_edit_layer);
    lv_obj_set_style_bg_color(s_edit_layer, lv_color_hex(0x05050A), 0);
    lv_obj_set_style_bg_opa(s_edit_layer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_edit_layer, 0, 0);
    lv_obj_set_style_radius(s_edit_layer, 0, 0);
    lv_obj_set_style_pad_all(s_edit_layer, 0, 0);
    lv_obj_set_scrollable(s_edit_layer, false);
    lv_obj_add_flag(s_edit_layer, LV_OBJ_FLAG_HIDDEN);

    s_edit_title = label_create(s_edit_layer, "编辑",
                                cjk_font_or(18, &lv_font_montserrat_20), COL_TEXT);
    lv_obj_align(s_edit_title, LV_ALIGN_CENTER, 0, -160);

    s_edit_ta = lv_textarea_create(s_edit_layer);
    lv_obj_set_size(s_edit_ta, 300, 44);
    lv_obj_set_style_bg_color(s_edit_ta, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_border_color(s_edit_ta, lv_color_hex(COL_ACCENT), 0);
    lv_obj_set_style_text_color(s_edit_ta, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(s_edit_ta, &lv_font_montserrat_16, 0);
    lv_textarea_set_one_line(s_edit_ta, true);
    lv_obj_align(s_edit_ta, LV_ALIGN_CENTER, 0, -100);

    /* 键盘放在浮层上（不在 content 里），这样表单上移时键盘不动。
       466x466 是圆屏：贴底放会让最下一排按键落到圆外，既看不见也点不到。
       360x170 居中偏下，四角都在圆内，上方留出当前输入框的位置。 */
    s_keyboard = lv_keyboard_create(s_settings);
    lv_obj_set_size(s_keyboard, 360, 170);
    lv_obj_align(s_keyboard, LV_ALIGN_CENTER, 0, 50);
    lv_obj_set_style_text_font(s_keyboard, &lv_font_montserrat_14, 0);
    lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_keyboard, on_kb_done, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_keyboard, on_kb_done, LV_EVENT_CANCEL, NULL);
}

static void build_power_menu(lv_obj_t *scr)
{
    s_power_menu = card_create(scr, 300, 200, 0, 0, COL_WARN);
    lv_obj_add_flag(s_power_menu, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = label_create(s_power_menu, "电源",
                                   cjk_font_or(20, &lv_font_montserrat_20), COL_TEXT);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 14);

    pill_create(s_power_menu, "关机", -65, 20, 110, 44, COL_ERR, on_shutdown, NULL);
    pill_create(s_power_menu, "重启", 65, 20, 110, 44, COL_WARN, on_reboot, NULL);
    pill_create(s_power_menu, "取消", 0, 76, 110, 40, COL_DIM, on_power_cancel, NULL);
}

/* -------------------------------------------------------------------------- */
/*  状态刷新                                                                   */
/* -------------------------------------------------------------------------- */

/* 播放 / 暂停图标跟着 Kodi 的实际状态走。
   换页不再由播放状态驱动 —— 手指滑到哪页就是哪页。 */
static void sync_play_icon(bool playing)
{
    if (playing == s_showing_playing) {
        return;
    }
    s_showing_playing = playing;
    const char *sym = playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
    label_set(s_play_icon_play, sym);
}

static void tick_cb(lv_timer_t *timer)
{
    (void)timer;

    kodi_status_t st;
    kodi_client_status(&st);

    /* 有播放器并且在走（speed != 0）才算「正在播放」，只影响按钮图标 */
    const bool playing = (st.state == KODI_STATE_READY && st.player_id >= 0 && st.playing);
    sync_play_icon(playing);

    const wifi_config_state_t wifi = wifi_config_get_state();
    const char *state_text = "未配置 Kodi";
    uint32_t state_color = COL_DIM;

    switch (st.state) {
    case KODI_STATE_READY:
        state_text = "Kodi · 已连接";
        state_color = COL_OK;
        break;
    case KODI_STATE_CONNECTING:
        state_text = "连接中…";
        state_color = COL_WARN;
        break;
    case KODI_STATE_AUTH_FAILED:
        state_text = "认证失败，检查用户名/密码";
        state_color = COL_ERR;
        break;
    case KODI_STATE_ERROR:
        state_text = "无法连接 Kodi";
        state_color = COL_ERR;
        break;
    case KODI_STATE_IDLE:
    default:
        state_text = wifi == WIFI_CFG_STATE_CONNECTED ? "未配置 Kodi" : "Wi-Fi 未连接";
        state_color = COL_DIM;
        break;
    }

    label_set(s_status, state_text);
    label_set(s_status_p, state_text);
    lv_obj_set_style_text_color(s_status, lv_color_hex(state_color), 0);
    lv_obj_set_style_text_color(s_status_p, lv_color_hex(state_color), 0);

    /* 摇杆页第二行：连的是哪台。目标为空（还没配置）或状态是 IDLE 时留空，
       免得显示一条过期的地址。host 里存的是 IPv4 或 mDNS 名字，两种都能直接看。 */
    if (s_status_ip != NULL) {
        const kodi_target_t *target = kodi_client_target();
        if (target != NULL && target->host[0] != '\0' && st.state != KODI_STATE_IDLE) {
            char addr[64];
            snprintf(addr, sizeof(addr), "%s:%u", target->host, (unsigned)target->port);
            label_set(s_status_ip, addr);
        } else {
            label_set(s_status_ip, "");
        }
    }

    if (st.state == KODI_STATE_READY) {
        /* Kodi 有些条目（比如纯音乐流）没有 title，播放中别显示成「未在播放」 */
        const char *fallback = st.playing ? "正在播放" : "未在播放";
        label_set(s_title_p, st.title[0] ? st.title : fallback);
        label_set(s_subtitle_p, st.subtitle);
    } else {
        const char *t = st.state == KODI_STATE_IDLE ? "未配置 Kodi" : "未连接";
        label_set(s_title_p, t);
        label_set(s_subtitle_p, "");
    }

    /* Kodi 对停在 0 秒的播放器（刚 open 的 player、PVR 直播）报 position=0，
       但 percentage 仍然有效。弧按 percentage 画，时间就得跟同一份数据，
       否则会出现「弧走到 44%、时间却是 00:00」这种自相矛盾。
       优先用 Kodi 报的 percentage，只有缺失（-1）时才按 position/duration 自己算。 */
    int percent;
    if (st.percent >= 0) {
        percent = st.percent;
    } else if (st.duration_ms > 0) {
        percent = (int)((st.position_ms * 100) / st.duration_ms);
    } else {
        percent = 0;
    }
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }

    int64_t cur_ms = st.position_ms;
    if (cur_ms <= 0 && percent > 0 && st.duration_ms > 0) {
        cur_ms = st.duration_ms * percent / 100;
    }

    char pos[16] = "--:--";
    char total[16] = "--:--";
    if (st.duration_ms > 0) {
        format_time(cur_ms, pos, sizeof(pos));
        format_time(st.duration_ms, total, sizeof(total));
    }
    char time_text[40];
    snprintf(time_text, sizeof(time_text), "%s / %s", pos, total);
    label_set(s_time_p, time_text);

    /* seek 后 800 ms 内不让轮询覆盖弧，超时就交还给轮询 */
    if (s_seeking && lv_tick_elaps(s_seek_hold_ms) > 800) {
        s_seeking = false;
    }

    /* 预览 3 秒没确认就作废，别一直挂着一圈虚线 */
    if (s_seek_pct >= 0 && lv_tick_elaps(s_seek_pct_ms) > ARC_PREVIEW_MS) {
        seek_preview_clear();
    }

    if (!s_seeking && s_arc != NULL) {
        /* 直接用上面算好的 percent：时间与弧必须同源，不能一个看 position、一个看 percentage */
        lv_arc_set_value(s_arc, percent);
    }

    /* 按住方向键：第一次在 DPAD_FIRST_REPEAT_MS 之后，之后每 DPAD_REPEAT_MS 补一条。
       s_dpad_sent 让松手时知道该不该补发（按过就不再补，避免长按多一条）。 */
    if (s_dpad_dir != NULL && lv_tick_get() >= s_dpad_next_ms) {
        kodi_client_nav(s_dpad_dir);
        s_dpad_sent = true;
        s_dpad_next_ms = lv_tick_get() + DPAD_REPEAT_MS;
    }

    /* 下滑卡片的音量：用户刚拖过（1.2 s 内）就别被轮询拉回去 */
    if (s_dd_open && !s_dd_dragging && s_dd_vol != NULL && st.volume >= 0 &&
            lv_tick_elaps(s_dd_vol_hold_ms) > 1200) {
        const int volume = st.volume > 100 ? 100 : st.volume;
        lv_slider_set_value(s_dd_vol, volume, LV_ANIM_OFF);
        dd_vol_label_update(volume);
    }

    /* 喇叭图标跟静音状态走。没连上时按「不静音」显示，别留一条上次的红斜杠 */
    mute_icon_sync(st.state == KODI_STATE_READY && st.muted);
}

/* -------------------------------------------------------------------------- */
/*  显示初始化                                                                 */
/* -------------------------------------------------------------------------- */

/* 刷屏分块 16 行：draw buffer 466x16x2 ≈ 15 KB/片，双缓冲 30 KB，开机一次分好 */
#define UI_FLUSH_LINES 16

/* CO5300 走 QSPI，写入窗口起止坐标必须落在 2 的边界上（起始偶、结束奇）。
   BSP 把这份 rounder 挂在 INVALIDATE_AREA 上，自建初始化要照抄一份。 */
static void lcd_area_rounder_cb(lv_event_t *e)
{
    lv_area_t *area = (lv_area_t *)lv_event_get_param(e);
    const uint16_t x1 = area->x1;
    const uint16_t x2 = area->x2;
    const uint16_t y1 = area->y1;
    const uint16_t y2 = area->y2;

    area->x1 = (x1 >> 1) << 1;
    area->y1 = (y1 >> 1) << 1;
    area->x2 = ((x2 >> 1) << 1) + 1;
    area->y2 = ((y2 >> 1) << 1) + 1;
}

/*
 * 自建显示初始化：与 bsp_display_start() 等价，只有刷屏缓冲的位置和分块大小不同。
 *
 * BSP 把 draw buffer 放 PSRAM（466x50x2 ≈ 46.6 KB/片），SPI 每次 flush 还要再临时
 * 申请一块同样大的连续内部内存做 DMA 中转。内部 RAM 拿不出 46.6 KB 时
 * spicommon_dma_setup_priv_buffer 直接失败，而 adapter 失败后照样 flush_ready ——
 * 那几片在 LVGL 眼里已经刷完，面板上就永久停在旧像素（logs/dd5.log 里能抓到
 * 连续三行 "Failed to allocate priv TX buffer" → "Draw bitmap failed"）。
 *
 * 设置页是全屏不透明浮层，按 BSP 的 50 行一片算，收起时是一次 10 片的整屏重绘，
 * 丢几片的表现就是「点了关闭没反应，之后只有摇杆自己那块圆圈在刷新，其它地方
 * 还压着设置页」。
 *
 * 所以把 draw buffer 直接放内部 RAM：16 行一片，双缓冲 30 KB，开机一次分配好，
 * 之后每次 flush 都是内部内存直接 DMA，不再有临时申请失败这回事；分块变小也顺带
 * 缩短了面板上同时存在新旧两帧的时间。LVGL 任务栈挪到 PSRAM 把内部 RAM 让给
 * 刷屏缓冲（与 apps/game 同一套参数）。
 */
static lv_display_t *display_start(void)
{
    esp_lv_adapter_config_t acfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    acfg.stack_in_psram = true;
    if (esp_lv_adapter_init(&acfg) != ESP_OK) {
        ESP_LOGE(TAG, "lv adapter init failed");
        return NULL;
    }

    const bsp_display_config_t dcfg = {
        .max_transfer_sz = BSP_LCD_H_RES * BSP_LCD_V_RES * BSP_LCD_BITS_PER_PIXEL / 8,
    };
    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_panel_io_handle_t io = NULL;
    if (bsp_display_new(&dcfg, &panel, &io) != ESP_OK) {
        ESP_LOGE(TAG, "panel init failed");
        return NULL;
    }

    const esp_lv_adapter_display_config_t lv_dcfg = {
        .panel = panel,
        .panel_io = io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = BSP_LCD_H_RES,
            .ver_res = BSP_LCD_V_RES,
            .buffer_height = UI_FLUSH_LINES,
            .use_psram = false,          /* draw buffer 放内部 RAM：SPI 直接 DMA，不用中转块 */
            .enable_ppa_accel = false,
            .require_double_buffer = true,
            .mono_layout = ESP_LV_ADAPTER_MONO_LAYOUT_NONE,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };

    lv_display_t *disp = esp_lv_adapter_register_display(&lv_dcfg);
    if (disp == NULL) {
        ESP_LOGE(TAG, "display register failed");
        return NULL;
    }
    lv_display_add_event_cb(disp, lcd_area_rounder_cb, LV_EVENT_INVALIDATE_AREA, NULL);

    /* 触摸：与 BSP 默认配置一致（这块屏 x/y 都要镜像） */
    const bsp_display_cfg_t tcfg = {
        .touch_flags = {
            .swap_xy = 0,
            .mirror_x = 1,
            .mirror_y = 1,
        },
    };
    esp_lcd_touch_handle_t tp = NULL;
    if (bsp_touch_new(&tcfg, &tp) == ESP_OK && tp != NULL) {
        const esp_lv_adapter_touch_config_t touch_cfg =
            ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, tp);
        esp_lv_adapter_register_touch(&touch_cfg);
    } else {
        ESP_LOGE(TAG, "touch init failed");
    }

    if (bsp_display_brightness_init() != ESP_OK) {
        ESP_LOGW(TAG, "brightness init failed");
    }

    ESP_ERROR_CHECK(esp_lv_adapter_start());
    return disp;
}

esp_err_t ui_kodi_start(void)
{
    if (display_start() == NULL) {
        ESP_LOGE(TAG, "display start failed");
        return ESP_FAIL;
    }

    if (cjk_font_init() != ESP_OK) {
        ESP_LOGW(TAG, "CJK font unavailable, fallback to Montserrat");
    }

    if (bsp_display_lock(1000) != ESP_OK) {
        ESP_LOGE(TAG, "timeout taking LVGL lock");
        return ESP_FAIL;
    }

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_scrollable(scr, false);
    ui_bg_apply(scr);

    build_pager(scr);
    build_settings(scr);
    build_power_menu(scr);

    s_tick = lv_timer_create(tick_cb, 200, NULL);

    /* 把上次保存的连接参数填进设置页 */
    kodi_target_t saved;
    if (kodi_store_load(&saved) == ESP_OK) {
        lv_textarea_set_text(s_host_ta, saved.host);
        char port[8];
        snprintf(port, sizeof(port), "%u", (unsigned)saved.port);
        lv_textarea_set_text(s_port_ta, port);
        lv_textarea_set_text(s_user_ta, saved.user);
        lv_textarea_set_text(s_pass_ta, saved.pass);
    }

    bsp_display_unlock();

    if (kodi_store_load(&saved) == ESP_OK) {
        kodi_client_configure(&saved);
        ESP_LOGI(TAG, "restored target %s:%u", saved.host, (unsigned)saved.port);
    }

    ESP_LOGI(TAG, "UI ready (%dx%d)", UI_SIZE, UI_SIZE);
    return ESP_OK;
}
