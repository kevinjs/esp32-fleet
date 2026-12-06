/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * Wi-Fi 设置页：扫描 → 选 AP → 键盘输密码 → 写 NVS
 *
 * 两种视图：
 *   SCAN  —— 附近网络。已保存过的直接连（不再问密码），没保存过的弹键盘
 *   SAVED —— 已保存的网络列表，可逐条删除（密码改了/路由器换了就删掉重配）
 *
 * 全程运行在 LVGL 任务上下文（调用方已持锁），内部不再加锁。
 */
#include "wifi_setup.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "cjk_font.h"
#include "tap_gesture.h"
#include "ui_scroll_fx.h"
#include "ui_theme.h"
#include "wifi_config.h"

static const char *TAG = "selector.wifi";

#define COLOR_BG        0x000000
#define COLOR_TEXT      0xF2F2F2
#define COLOR_MUTED     0x7A7A7A
#define COLOR_ROW       0x141414
#define COLOR_ROW_EDGE  0x2A2A2A
#define COLOR_OK        0x2ECC71
#define COLOR_ACCENT    0x3498DB
#define COLOR_WARN      0xE74C3C

#define MAX_APS         8
#define AP_LIST_W       360
#define AP_LIST_H       230
#define ROW_H           46
#define ROW_W           (AP_LIST_W - 16)

#define STATUS_REFRESH_MS   500

static lv_obj_t *s_root = NULL;
static lv_obj_t *s_status = NULL;
static lv_obj_t *s_list = NULL;
static lv_obj_t *s_pw_panel = NULL;
static lv_obj_t *s_pw_title = NULL;
static lv_obj_t *s_ta = NULL;
static lv_obj_t *s_kb = NULL;
static lv_obj_t *s_mode_label = NULL;
static lv_obj_t *s_rescan_btn = NULL;

static wifi_ap_t s_aps[MAX_APS];
static int s_ap_count = 0;

/* 已保存凭证的本地副本：列表刷新时读一次，避免每画一行都开 NVS */
static wifi_cred_t s_saved[WIFI_CRED_MAX_SAVED];
static int s_saved_count = 0;
static bool s_saved_mode = false;

static volatile bool s_scanning = false;
static volatile bool s_scan_done = false;
static bool s_rebuild_pending = false;
static char s_selected_ssid[WIFI_CRED_SSID_MAX];
static uint32_t s_status_tick = 0;

static void rebuild_list(void);

/**
 * @brief 请求重建列表（下一拍 poll 里执行）。
 *
 * 行自己的 RELEASED 回调里不能直接 lv_obj_clean(s_list)：
 * 那会把正在派发事件的这个行对象删掉。推迟到定时器里做。
 */
static void request_rebuild(void)
{
    s_rebuild_pending = true;
}

/* -------------------------------------------------------------------------- */

static void refresh_saved_cache(void)
{
    s_saved_count = wifi_config_list(s_saved, WIFI_CRED_MAX_SAVED);
}

/** @return 已保存凭证的下标，没有返回 -1 */
static int find_saved(const char *ssid)
{
    for (int i = 0; i < s_saved_count; i++) {
        if (strcmp(s_saved[i].ssid, ssid) == 0) {
            return i;
        }
    }
    return -1;
}

static bool is_connected_ssid(const char *ssid)
{
    return wifi_config_get_state() == WIFI_CFG_STATE_CONNECTED &&
           strcmp(wifi_config_get_ssid(), ssid) == 0;
}

static void update_status_text(void)
{
    if (s_status == NULL) {
        return;
    }

    if (s_scanning) {
        lv_label_set_text(s_status, "scanning...");
        lv_obj_set_style_text_color(s_status, lv_color_hex(COLOR_ACCENT), 0);
        return;
    }

    const wifi_config_state_t state = wifi_config_get_state();
    const wifi_config_fail_t fail = wifi_config_get_fail_reason();

    if (state == WIFI_CFG_STATE_CONNECTED) {
        lv_label_set_text_fmt(s_status, "%s  %s",
                              wifi_config_get_ssid(), wifi_config_get_ip());
        lv_obj_set_style_text_color(s_status, lv_color_hex(COLOR_OK), 0);
    } else if (state == WIFI_CFG_STATE_CONNECTING) {
        lv_label_set_text_fmt(s_status, "connecting %s", wifi_config_get_ssid());
        lv_obj_set_style_text_color(s_status, lv_color_hex(COLOR_ACCENT), 0);
    } else if (fail == WIFI_CFG_FAIL_AUTH) {
        lv_label_set_text_fmt(s_status, "password wrong: %s", wifi_config_get_fail_ssid());
        lv_obj_set_style_text_color(s_status, lv_color_hex(COLOR_WARN), 0);
    } else if (fail == WIFI_CFG_FAIL_NO_AP) {
        lv_label_set_text_fmt(s_status, "not found: %s", wifi_config_get_fail_ssid());
        lv_obj_set_style_text_color(s_status, lv_color_hex(COLOR_MUTED), 0);
    } else if (s_saved_count == 0) {
        lv_label_set_text(s_status, "no network saved");
        lv_obj_set_style_text_color(s_status, lv_color_hex(COLOR_MUTED), 0);
    } else {
        lv_label_set_text_fmt(s_status, "%d saved network%s",
                              s_saved_count, s_saved_count > 1 ? "s" : "");
        lv_obj_set_style_text_color(s_status, lv_color_hex(COLOR_MUTED), 0);
    }
}

static void scan_task(void *arg)
{
    (void)arg;

    wifi_ap_t found[MAX_APS];
    int count = 0;
    esp_err_t err = wifi_config_scan(found, MAX_APS, &count);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
        count = 0;
    } else {
        memcpy(s_aps, found, sizeof(found));
    }

    s_ap_count = count;
    s_scanning = false;
    s_scan_done = true;
    vTaskDelete(NULL);
}

static void start_scan(void)
{
    if (s_scanning) {
        return;
    }
    s_scanning = true;
    s_scan_done = false;
    update_status_text();

    if (xTaskCreate(scan_task, "wifi_scan", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to create scan task");
        s_scanning = false;
        update_status_text();
    }
}

/* -------------------------------------------------------------------------- */
/* 密码输入                                                                   */

static void hide_password_panel(void)
{
    if (s_pw_panel != NULL) {
        lv_obj_set_hidden(s_pw_panel, true);
    }
    if (s_list != NULL) {
        lv_obj_set_hidden(s_list, false);
    }
}

static void connect_ssid(const char *ssid, const char *pass)
{
    const esp_err_t err = (pass != NULL)
                          ? wifi_config_connect(ssid, pass)
                          : wifi_config_connect_saved(ssid);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "connect \"%s\"", ssid);
    } else {
        ESP_LOGE(TAG, "connect \"%s\" failed: %s", ssid, esp_err_to_name(err));
    }
    request_rebuild();
    update_status_text();
}

static void keyboard_event_cb(lv_event_t *event)
{
    const lv_event_code_t code = lv_event_get_code(event);

    if (code == LV_EVENT_READY) {
        const char *text = lv_textarea_get_text(s_ta);
        connect_ssid(s_selected_ssid, text != NULL ? text : "");
        hide_password_panel();
    } else if (code == LV_EVENT_CANCEL) {
        hide_password_panel();
    }
}

static void show_password_panel(const char *ssid)
{
    strlcpy(s_selected_ssid, ssid, sizeof(s_selected_ssid));

    if (s_list != NULL) {
        lv_obj_set_hidden(s_list, true);
    }
    if (s_pw_panel == NULL) {
        return;
    }

    lv_label_set_text_fmt(s_pw_title, "password for %s", s_selected_ssid);
    lv_textarea_set_text(s_ta, "");
    lv_obj_set_hidden(s_pw_panel, false);
    lv_obj_move_to_index(s_pw_panel, -1);
}

/* -------------------------------------------------------------------------- */
/* 列表行                                                                     */

static lv_obj_t *make_row(void)
{
    lv_obj_t *row = lv_obj_create(s_list);
    lv_obj_set_size(row, ROW_W, ROW_H);
    lv_obj_set_style_bg_color(row, lv_color_hex(COLOR_ROW), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(COLOR_ROW_EDGE), 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_scrollable(row, false);
    lv_obj_set_clickable(row, true);
    tap_gesture_attach(row);
    return row;
}

static void ap_clicked_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_RELEASED) {
        return;
    }
    if (!tap_gesture_was_tap()) {
        return;
    }
    const int index = (int)(intptr_t)lv_event_get_user_data(event);
    if (index < 0 || index >= s_ap_count) {
        return;
    }

    const wifi_ap_t *ap = &s_aps[index];

    /* 存过密码：直接连，不再让用户重新输一遍 */
    if (find_saved(ap->ssid) >= 0) {
        ESP_LOGI(TAG, "tap saved \"%s\", connect with stored password", ap->ssid);
        connect_ssid(ap->ssid, NULL);
        return;
    }

    /* 开放网络没有密码，直接连 */
    if (!ap->secure) {
        ESP_LOGI(TAG, "open network \"%s\"", ap->ssid);
        connect_ssid(ap->ssid, "");
        return;
    }

    show_password_panel(ap->ssid);
}

static void rebuild_scan_list(void)
{
    if (s_ap_count == 0) {
        lv_obj_t *empty = lv_label_create(s_list);
        lv_label_set_text(empty, "no network found\ntap RESCAN");
        lv_obj_set_style_text_color(empty, lv_color_hex(COLOR_MUTED), 0);
        lv_obj_set_style_text_font(empty, cjk_font_or(14, &lv_font_montserrat_14), 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        return;
    }

    for (int i = 0; i < s_ap_count; i++) {
        lv_obj_t *row = make_row();
        lv_obj_add_event_cb(row, ap_clicked_cb, LV_EVENT_RELEASED, (void *)(intptr_t)i);

        lv_obj_t *name = lv_label_create(row);
        lv_label_set_text_fmt(name, "%s", s_aps[i].ssid);
        lv_obj_set_style_text_color(name, lv_color_hex(COLOR_TEXT), 0);
        lv_obj_set_style_text_font(name, cjk_font_or(14, &lv_font_montserrat_14), 0);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 14, 0);

        const bool saved = find_saved(s_aps[i].ssid) >= 0;

        lv_obj_t *meta = lv_label_create(row);
        lv_label_set_text_fmt(meta, saved ? "saved" : "%d%s",
                              (int)s_aps[i].rssi, s_aps[i].secure ? " L" : " O");
        lv_obj_set_style_text_color(meta,
                                    lv_color_hex(saved ? COLOR_OK : COLOR_MUTED), 0);
        lv_obj_set_style_text_font(meta, cjk_font_or(14, &lv_font_montserrat_14), 0);
        lv_obj_align(meta, LV_ALIGN_RIGHT_MID, -14, 0);
    }
}

/* -------------------------------------------------------------------------- */
/* 已保存的网络                                                               */

static void forget_clicked_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_RELEASED) {
        return;
    }
    if (!tap_gesture_was_tap()) {
        return;
    }
    const int index = (int)(intptr_t)lv_event_get_user_data(event);
    if (index < 0 || index >= s_saved_count) {
        return;
    }

    char ssid[WIFI_CRED_SSID_MAX];
    strlcpy(ssid, s_saved[index].ssid, sizeof(ssid));

    ESP_LOGI(TAG, "forget \"%s\"", ssid);
    const esp_err_t err = wifi_config_forget(ssid);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "forget \"%s\" failed: %s", ssid, esp_err_to_name(err));
    }

    request_rebuild();
    update_status_text();
}

static void saved_row_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_RELEASED) {
        return;
    }
    if (!tap_gesture_was_tap()) {
        return;
    }
    const int index = (int)(intptr_t)lv_event_get_user_data(event);
    if (index < 0 || index >= s_saved_count) {
        return;
    }

    ESP_LOGI(TAG, "tap saved row \"%s\"", s_saved[index].ssid);
    connect_ssid(s_saved[index].ssid, NULL);
}

static void rebuild_saved_list(void)
{
    if (s_saved_count == 0) {
        lv_obj_t *empty = lv_label_create(s_list);
        lv_label_set_text(empty, "no saved network\nconnect one from SCAN");
        lv_obj_set_style_text_color(empty, lv_color_hex(COLOR_MUTED), 0);
        lv_obj_set_style_text_font(empty, cjk_font_or(14, &lv_font_montserrat_14), 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        return;
    }

    for (int i = 0; i < s_saved_count; i++) {
        lv_obj_t *row = make_row();
        lv_obj_add_event_cb(row, saved_row_cb, LV_EVENT_RELEASED, (void *)(intptr_t)i);

        lv_obj_t *name = lv_label_create(row);
        lv_label_set_text_fmt(name, "%s", s_saved[i].ssid);
        lv_obj_set_style_text_color(name,
                                    lv_color_hex(is_connected_ssid(s_saved[i].ssid)
                                                 ? COLOR_OK : COLOR_TEXT), 0);
        lv_obj_set_style_text_font(name, cjk_font_or(14, &lv_font_montserrat_14), 0);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 14, 0);

        if (is_connected_ssid(s_saved[i].ssid)) {
            lv_obj_t *on = lv_label_create(row);
            lv_label_set_text(on, LV_SYMBOL_OK);
            lv_obj_set_style_text_color(on, lv_color_hex(COLOR_OK), 0);
            lv_obj_set_style_text_font(on, &lv_font_montserrat_16, 0);
            lv_obj_align(on, LV_ALIGN_RIGHT_MID, -52, 0);
        }

        /*
         * 垃圾桶是行内的独立可点对象：LVGL 9 默认不开事件冒泡，
         * 按在它上面只会走它自己的 RELEASED，不会顺带触发整行的"连接"。
         */
        lv_obj_t *trash = lv_obj_create(row);
        lv_obj_set_size(trash, 40, 40);
        lv_obj_align(trash, LV_ALIGN_RIGHT_MID, -6, 0);
        lv_obj_set_style_bg_opa(trash, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(trash, 0, 0);
        lv_obj_set_style_pad_all(trash, 0, 0);
        lv_obj_set_scrollable(trash, false);
        lv_obj_set_clickable(trash, true);
        tap_gesture_attach(trash);
        lv_obj_add_event_cb(trash, forget_clicked_cb, LV_EVENT_RELEASED, (void *)(intptr_t)i);

        lv_obj_t *icon = lv_label_create(trash);
        lv_label_set_text(icon, LV_SYMBOL_TRASH);
        lv_obj_set_style_text_color(icon, lv_color_hex(COLOR_MUTED), 0);
        lv_obj_set_style_text_font(icon, &lv_font_montserrat_16, 0);
        lv_obj_center(icon);
    }
}

static void rebuild_list(void)
{
    if (s_list == NULL) {
        return;
    }

    /*
     * 列表和 s_saved[] 一起重建：行的 user_data 是数组下标，
     * 提前刷新数组会让"已经画出来的行"和下标错位（快速连点可能删错网络）。
     */
    refresh_saved_cache();

    lv_obj_clean(s_list);
    if (s_saved_mode) {
        rebuild_saved_list();
    } else {
        rebuild_scan_list();
    }

    /* 整批重建后位置变了，重新算一遍淡出 */
    ui_scroll_fx_refresh(s_list);
}

/* -------------------------------------------------------------------------- */
/* 页面                                                                       */

static void poll_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    if (s_rebuild_pending) {
        s_rebuild_pending = false;
        rebuild_list();
    }

    if (s_scan_done) {
        s_scan_done = false;
        if (!s_saved_mode) {
            rebuild_list();
        }
        update_status_text();
    }

    /* 连接状态由后台事件改，文字定时跟一下 */
    const uint32_t now = lv_tick_get();
    if (lv_tick_elaps(s_status_tick) >= STATUS_REFRESH_MS) {
        s_status_tick = now;
        update_status_text();
    }
}

static void rescan_clicked_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_RELEASED || !tap_gesture_was_tap()) {
        return;
    }
    start_scan();
}

static void mode_clicked_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_RELEASED || !tap_gesture_was_tap()) {
        return;
    }

    s_saved_mode = !s_saved_mode;
    refresh_saved_cache();

    if (s_saved_mode) {
        lv_label_set_text(s_mode_label, "SCAN");
        lv_obj_add_flag(s_rescan_btn, LV_OBJ_FLAG_HIDDEN);
        rebuild_list();
    } else {
        lv_label_set_text(s_mode_label, "SAVED");
        lv_obj_remove_flag(s_rescan_btn, LV_OBJ_FLAG_HIDDEN);
        rebuild_list();
        start_scan();       /* 回到扫描页顺手刷新一次 */
    }
    update_status_text();
}

static void close_clicked_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_RELEASED || !tap_gesture_was_tap()) {
        return;
    }
    hide_password_panel();
    lv_obj_set_hidden(s_root, true);
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, int32_t width,
                             int32_t x, lv_event_cb_t cb, lv_obj_t **out_label)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_set_size(btn, width, 40);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COLOR_ROW), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 20, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(COLOR_ROW_EDGE), 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_scrollable(btn, false);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, x, -44);   /* 圆屏下沿要留出弧度 */
    tap_gesture_attach(btn);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_RELEASED, NULL);

    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_set_style_text_font(label, cjk_font_or(14, &lv_font_montserrat_14), 0);
    lv_obj_center(label);

    if (out_label != NULL) {
        *out_label = label;
    }
    return btn;
}

void wifi_setup_open(void)
{
    if (s_root != NULL) {
        /* 每次打开都回到扫描页，并刷新已保存列表 */
        s_saved_mode = false;
        lv_label_set_text(s_mode_label, "SAVED");
        lv_obj_remove_flag(s_rescan_btn, LV_OBJ_FLAG_HIDDEN);
        refresh_saved_cache();
        rebuild_list();
        update_status_text();
        start_scan();
        lv_obj_set_hidden(s_root, false);
        lv_obj_move_to_index(s_root, -1);
        return;
    }

    lv_obj_t *screen = lv_screen_active();

    s_root = lv_obj_create(screen);
    lv_obj_set_size(s_root, 466, 466);
    lv_obj_center(s_root);
    ui_bg_apply(s_root);
    lv_obj_set_scrollable(s_root, false);
    lv_obj_set_clickable(s_root, true);   /* 挡住下层列表的点击 */

    lv_obj_t *title = lv_label_create(s_root);
    lv_label_set_text(title, "WIFI SETUP");
    lv_obj_set_style_text_color(title, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_set_style_text_font(title, cjk_font_or(20, &lv_font_montserrat_20), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 48);

    s_status = lv_label_create(s_root);
    lv_label_set_text(s_status, "");
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_status, 340);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_status, lv_color_hex(COLOR_MUTED), 0);
    lv_obj_set_style_text_font(s_status, cjk_font_or(14, &lv_font_montserrat_14), 0);
    lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, 82);

    s_list = lv_obj_create(s_root);
    lv_obj_set_size(s_list, AP_LIST_W, AP_LIST_H);
    lv_obj_align(s_list, LV_ALIGN_TOP_MID, 0, 110);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_pad_all(s_list, 0, 0);
    lv_obj_set_style_pad_row(s_list, 6, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    ui_scroll_fx_attach(s_list, NULL);

    make_button(s_root, "SAVED", 98, -104, mode_clicked_cb, &s_mode_label);
    s_rescan_btn = make_button(s_root, "RESCAN", 98, 0, rescan_clicked_cb, NULL);
    make_button(s_root, "CLOSE", 98, 104, close_clicked_cb, NULL);

    /* 密码输入层：默认隐藏，选中 AP 后弹出键盘 */
    s_pw_panel = lv_obj_create(s_root);
    lv_obj_set_size(s_pw_panel, 466, 466);
    lv_obj_center(s_pw_panel);
    ui_bg_apply(s_pw_panel);
    lv_obj_set_scrollable(s_pw_panel, false);
    lv_obj_set_hidden(s_pw_panel, true);

    s_pw_title = lv_label_create(s_pw_panel);
    lv_label_set_text(s_pw_title, "password");
    lv_obj_set_style_text_color(s_pw_title, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_set_style_text_font(s_pw_title, cjk_font_or(14, &lv_font_montserrat_14), 0);
    lv_obj_align(s_pw_title, LV_ALIGN_TOP_MID, 0, 40);

    s_ta = lv_textarea_create(s_pw_panel);
    lv_textarea_set_one_line(s_ta, true);
    lv_obj_set_size(s_ta, 300, 52);
    lv_obj_align(s_ta, LV_ALIGN_TOP_MID, 0, 64);
    lv_obj_set_style_text_font(s_ta, cjk_font_or(16, &lv_font_montserrat_16), 0);

    /*
     * 键盘必须整体落在圆内：336x186 居中偏下 40px
     *   占位 y=180..366, x=65..401，最远角到圆心 214 < 233
     * 之前的 440x210 贴底摆放，左下角的 "1#" 和右下角的回车都落在圆外，点不到。
     */
    s_kb = lv_keyboard_create(s_pw_panel);
    lv_obj_set_size(s_kb, 336, 186);
    lv_obj_align(s_kb, LV_ALIGN_CENTER, 0, 40);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(COLOR_ROW), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(0x2A2A2A), LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_kb, lv_color_hex(COLOR_TEXT), LV_PART_ITEMS);
    lv_obj_set_style_border_width(s_kb, 0, LV_PART_MAIN);
    lv_keyboard_set_textarea(s_kb, s_ta);
    lv_obj_add_event_cb(s_kb, keyboard_event_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_kb, keyboard_event_cb, LV_EVENT_CANCEL, NULL);

    lv_timer_create(poll_timer_cb, 200, NULL);
    s_status_tick = lv_tick_get();

    refresh_saved_cache();
    update_status_text();
    start_scan();
    ESP_LOGI(TAG, "wifi setup opened, %d saved network(s)", s_saved_count);
}
