/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "wifi_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "wifi_config";

/*
 * 存储布局（namespace "wifi_cfg"）：
 *   "n"       条数
 *   "ssid0"   索引 0 的 SSID（0 = 最近使用）
 *   "pass0"   索引 0 的密码
 *   ...       最多 WIFI_CRED_MAX_SAVED 组
 *
 * 老固件只有 "ssid"/"pass" 两个 key，首次读取时迁移到索引 0。
 */
#define NVS_NAMESPACE   "wifi_cfg"
#define KEY_COUNT       "n"
#define KEY_SSID_PFX    "ssid"
#define KEY_PASS_PFX    "pass"
#define KEY_LEGACY_SSID "ssid"
#define KEY_LEGACY_PASS "pass"

#define AUTOCONNECT_MAX_RETRY   4       /* 单条凭证的重试次数，用尽换下一条 */
#define AUTOCONNECT_RETRY_MS    2000
#define AUTOCONNECT_SWITCH_MS   400     /* 换下一条前稍等一下，避免连环重连 */

static bool s_wifi_inited = false;
static bool s_migrated = false;

/* 自动连接状态：事件回调里写，UI 任务里读 */
static volatile wifi_config_state_t s_state = WIFI_CFG_STATE_IDLE;
static volatile bool s_autoconnect = false;
static bool s_pending_next = false;
static uint8_t s_retry = 0;
static esp_timer_handle_t s_retry_timer = NULL;
static char s_ip[16] = "";

/* 本条连接尝试的候选列表（自动连接时是整份列表，手动连接时只有一条） */
static wifi_cred_t s_cand[WIFI_CRED_MAX_SAVED];
static int s_cand_count = 0;
static int s_cand_idx = 0;

static char s_target_ssid[WIFI_CRED_SSID_MAX] = "";
static volatile wifi_config_fail_t s_fail = WIFI_CFG_FAIL_NONE;
static char s_fail_ssid[WIFI_CRED_SSID_MAX] = "";

/* -------------------------------------------------------------------------- */
/* NVS 列表读写                                                                */
/* -------------------------------------------------------------------------- */

static void make_key(char *out, size_t len, const char *prefix, int index)
{
    snprintf(out, len, "%s%d", prefix, index);
}

/**
 * @brief 读出列表，最多 max_count 条（顺序即"最近使用"顺序）。
 *
 * 遇到读不出来的槽位直接跳过，不会把脏数据塞给调用方。
 */
static esp_err_t store_read(wifi_cred_t *out, int max_count, int *out_count)
{
    if (out_count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;
    if (out == NULL || max_count <= 0) {
        return ESP_OK;
    }

    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;      /* 还没写过任何配置 */
    }
    if (err != ESP_OK) {
        return err;
    }

    uint8_t stored = 0;
    if (nvs_get_u8(handle, KEY_COUNT, &stored) != ESP_OK) {
        stored = 0;
    }
    if (stored > WIFI_CRED_MAX_SAVED) {
        stored = WIFI_CRED_MAX_SAVED;
    }

    int n = 0;
    for (int i = 0; i < stored && n < max_count; i++) {
        char key_ssid[16];
        char key_pass[16];
        make_key(key_ssid, sizeof(key_ssid), KEY_SSID_PFX, i);
        make_key(key_pass, sizeof(key_pass), KEY_PASS_PFX, i);

        wifi_cred_t cred = {0};
        size_t len = sizeof(cred.ssid);
        if (nvs_get_str(handle, key_ssid, cred.ssid, &len) != ESP_OK || cred.ssid[0] == '\0') {
            continue;
        }
        len = sizeof(cred.pass);
        if (nvs_get_str(handle, key_pass, cred.pass, &len) != ESP_OK) {
            cred.pass[0] = '\0';
        }
        out[n++] = cred;
    }

    nvs_close(handle);
    *out_count = n;
    return ESP_OK;
}

/** 整份重写：顺手把多余槽位擦掉，避免列表变短后旧 SSID 残留在 NVS 里 */
static esp_err_t store_write(const wifi_cred_t *list, int count)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs open failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_u8(handle, KEY_COUNT, (uint8_t)count);
    for (int i = 0; err == ESP_OK && i < count; i++) {
        char key_ssid[16];
        char key_pass[16];
        make_key(key_ssid, sizeof(key_ssid), KEY_SSID_PFX, i);
        make_key(key_pass, sizeof(key_pass), KEY_PASS_PFX, i);
        err = nvs_set_str(handle, key_ssid, list[i].ssid);
        if (err == ESP_OK) {
            err = nvs_set_str(handle, key_pass, list[i].pass);
        }
    }

    for (int i = count; err == ESP_OK && i < WIFI_CRED_MAX_SAVED; i++) {
        char key_ssid[16];
        char key_pass[16];
        make_key(key_ssid, sizeof(key_ssid), KEY_SSID_PFX, i);
        make_key(key_pass, sizeof(key_pass), KEY_PASS_PFX, i);
        nvs_erase_key(handle, key_ssid);    /* 不存在时返回 NOT_FOUND，忽略 */
        nvs_erase_key(handle, key_pass);
    }

    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

/** 老固件的单条 "ssid"/"pass" → 列表索引 0（一次开机只尝试一次） */
static void migrate_legacy_once(void)
{
    if (s_migrated) {
        return;
    }
    s_migrated = true;

    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }

    uint8_t count = 0;
    if (nvs_get_u8(handle, KEY_COUNT, &count) == ESP_OK && count > 0) {
        nvs_close(handle);
        return;
    }

    char ssid[WIFI_CRED_SSID_MAX] = {0};
    size_t len = sizeof(ssid);
    if (nvs_get_str(handle, KEY_LEGACY_SSID, ssid, &len) == ESP_OK && ssid[0] != '\0') {
        char pass[WIFI_CRED_PASS_MAX] = {0};
        len = sizeof(pass);
        if (nvs_get_str(handle, KEY_LEGACY_PASS, pass, &len) != ESP_OK) {
            pass[0] = '\0';
        }

        char key_ssid[16];
        char key_pass[16];
        make_key(key_ssid, sizeof(key_ssid), KEY_SSID_PFX, 0);
        make_key(key_pass, sizeof(key_pass), KEY_PASS_PFX, 0);

        const esp_err_t err = nvs_set_u8(handle, KEY_COUNT, 1);
        if (err == ESP_OK) {
            if (nvs_set_str(handle, key_ssid, ssid) == ESP_OK &&
                    nvs_set_str(handle, key_pass, pass) == ESP_OK) {
                nvs_erase_key(handle, KEY_LEGACY_SSID);
                nvs_erase_key(handle, KEY_LEGACY_PASS);
                nvs_commit(handle);
                ESP_LOGI(TAG, "migrated legacy credential \"%s\"", ssid);
            }
        }
    }

    nvs_close(handle);
}

/* -------------------------------------------------------------------------- */
/* 列表 API                                                                    */
/* -------------------------------------------------------------------------- */

esp_err_t wifi_config_load(wifi_cred_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    migrate_legacy_once();

    int count = 0;
    const esp_err_t err = store_read(out, 1, &count);
    if (err != ESP_OK) {
        return err;
    }
    return (count > 0 && out->ssid[0] != '\0') ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t wifi_config_save(const char *ssid, const char *pass)
{
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) >= WIFI_CRED_SSID_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    migrate_legacy_once();

    wifi_cred_t list[WIFI_CRED_MAX_SAVED];
    int count = 0;
    esp_err_t err = store_read(list, WIFI_CRED_MAX_SAVED, &count);
    if (err != ESP_OK) {
        return err;
    }

    /* 同名先摘掉：无论改密码还是重新连，都只保留一条 */
    for (int i = 0; i < count; i++) {
        if (strcmp(list[i].ssid, ssid) == 0) {
            memmove(&list[i], &list[i + 1], (size_t)(count - i - 1) * sizeof(list[0]));
            count--;
            break;
        }
    }

    /* 插到最前；满了就把末尾（最久没用）挤掉 */
    if (count == WIFI_CRED_MAX_SAVED) {
        count--;
    }
    memmove(&list[1], &list[0], (size_t)count * sizeof(list[0]));
    memset(&list[0], 0, sizeof(list[0]));
    strlcpy(list[0].ssid, ssid, sizeof(list[0].ssid));
    strlcpy(list[0].pass, pass != NULL ? pass : "", sizeof(list[0].pass));
    count++;

    err = store_write(list, count);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "saved \"%s\" (%d/%d)", ssid, count, WIFI_CRED_MAX_SAVED);
    } else {
        ESP_LOGE(TAG, "save failed: %s", esp_err_to_name(err));
    }
    return err;
}

int wifi_config_list(wifi_cred_t *out, int max_count)
{
    if (out == NULL || max_count <= 0) {
        return 0;
    }
    migrate_legacy_once();

    int count = 0;
    if (store_read(out, max_count, &count) != ESP_OK) {
        return 0;
    }
    return count;
}

int wifi_config_count(void)
{
    wifi_cred_t list[WIFI_CRED_MAX_SAVED];
    return wifi_config_list(list, WIFI_CRED_MAX_SAVED);
}

esp_err_t wifi_config_get(const char *ssid, wifi_cred_t *out)
{
    if (ssid == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    wifi_cred_t list[WIFI_CRED_MAX_SAVED];
    const int count = wifi_config_list(list, WIFI_CRED_MAX_SAVED);
    for (int i = 0; i < count; i++) {
        if (strcmp(list[i].ssid, ssid) == 0) {
            *out = list[i];
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

bool wifi_config_is_saved(const char *ssid)
{
    wifi_cred_t cred;
    return wifi_config_get(ssid, &cred) == ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* 连接状态                                                                    */
/* -------------------------------------------------------------------------- */

static void abort_current(void)
{
    s_autoconnect = false;
    s_pending_next = false;
    s_cand_count = 0;
    s_cand_idx = 0;
    s_target_ssid[0] = '\0';
    s_ip[0] = '\0';
    s_state = WIFI_CFG_STATE_IDLE;
    if (s_retry_timer != NULL) {
        esp_timer_stop(s_retry_timer);
    }
    if (s_wifi_inited) {
        esp_wifi_disconnect();
    }
}

esp_err_t wifi_config_forget(const char *ssid)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    migrate_legacy_once();

    wifi_cred_t list[WIFI_CRED_MAX_SAVED];
    int count = 0;
    esp_err_t err = store_read(list, WIFI_CRED_MAX_SAVED, &count);
    if (err != ESP_OK) {
        return err;
    }

    int found = -1;
    for (int i = 0; i < count; i++) {
        if (strcmp(list[i].ssid, ssid) == 0) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        return ESP_ERR_NOT_FOUND;
    }

    memmove(&list[found], &list[found + 1], (size_t)(count - found - 1) * sizeof(list[0]));
    memset(&list[count - 1], 0, sizeof(list[0]));
    count--;

    err = store_write(list, count);
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "forgot \"%s\" (%d left)", ssid, count);

    if (strcmp(s_fail_ssid, ssid) == 0) {
        s_fail = WIFI_CFG_FAIL_NONE;
        s_fail_ssid[0] = '\0';
    }
    if (s_target_ssid[0] != '\0' && strcmp(s_target_ssid, ssid) == 0) {
        abort_current();
    }
    return ESP_OK;
}

esp_err_t wifi_config_clear(void)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_all(handle);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    s_migrated = true;      /* 已清空，别再把老 key 迁回来 */
    s_fail = WIFI_CFG_FAIL_NONE;
    s_fail_ssid[0] = '\0';
    abort_current();
    return err;
}

bool wifi_config_has_credentials(void)
{
    wifi_cred_t cred;
    return wifi_config_load(&cred) == ESP_OK;
}

/* -------------------------------------------------------------------------- */

static bool reason_is_auth_failure(int reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_802_1X_AUTH_FAILED:
        return true;
    default:
        return false;
    }
}

static bool reason_is_no_ap(int reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return true;
    default:
        return false;
    }
}

static esp_err_t wifi_lazy_init(void);
static void schedule_next(void);

static esp_err_t begin_candidate(int index)
{
    if (index < 0 || index >= s_cand_count) {
        return ESP_ERR_INVALID_ARG;
    }
    const wifi_cred_t *cred = &s_cand[index];

    esp_err_t err = wifi_lazy_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi init failed: %s", esp_err_to_name(err));
        s_state = WIFI_CFG_STATE_FAILED;
        return err;
    }

    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, cred->ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, cred->pass, sizeof(cfg.sta.password));
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;    /* 允许开放网络 */

    err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set config failed: %s", esp_err_to_name(err));
        s_state = WIFI_CFG_STATE_FAILED;
        return err;
    }

    strlcpy(s_target_ssid, cred->ssid, sizeof(s_target_ssid));
    s_retry = 0;
    s_pending_next = false;
    s_state = WIFI_CFG_STATE_CONNECTING;
    s_autoconnect = true;

    /*
     * 切网时旧连接可能还在：先断开再连。
     * 断开事件会被事件回调当成"掉线"处理并安排重试，而那时配置已经是新网络，
     * 重试等于重连新网络，正好是想要的行为，不需要额外加锁或屏蔽。
     */
    esp_wifi_disconnect();
    err = esp_wifi_connect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
        /*
         * 扫描进行中时 esp_wifi_connect() 会被拒绝（ESP_ERR_WIFI_STATE），
         * 此时不会收到 DISCONNECTED 事件，没人来推进重试，UI 会一直卡在"连接中"。
         * 主动排一次重试，等扫描结束后自然接上。
         */
        ESP_LOGW(TAG, "connect request: %s, retry later", esp_err_to_name(err));
        if (s_retry < AUTOCONNECT_MAX_RETRY) {
            s_retry++;
            if (s_retry_timer != NULL) {
                esp_timer_stop(s_retry_timer);
                esp_timer_start_once(s_retry_timer, AUTOCONNECT_RETRY_MS * 1000);
            }
        } else {
            schedule_next();
        }
    }
    ESP_LOGI(TAG, "connecting \"%s\"", cred->ssid);
    return ESP_OK;
}

/** 当前这条不通：换下一条（没有下一条就置 FAILED） */
static void schedule_next(void)
{
    s_cand_idx++;
    if (s_cand_idx < s_cand_count) {
        s_pending_next = true;
        s_state = WIFI_CFG_STATE_CONNECTING;
        if (s_retry_timer != NULL) {
            esp_timer_stop(s_retry_timer);
            esp_timer_start_once(s_retry_timer, AUTOCONNECT_SWITCH_MS * 1000);
        } else {
            begin_candidate(s_cand_idx);
        }
        return;
    }

    s_autoconnect = false;
    s_state = WIFI_CFG_STATE_FAILED;
    ESP_LOGW(TAG, "all saved networks failed");
}

static void retry_timer_cb(void *arg)
{
    (void)arg;
    if (!s_autoconnect || s_state == WIFI_CFG_STATE_CONNECTED) {
        return;
    }
    if (s_pending_next) {
        s_pending_next = false;
        begin_candidate(s_cand_idx);
        return;
    }
    ESP_LOGI(TAG, "retry connect \"%s\" (%u/%u)",
             s_target_ssid, (unsigned)s_retry, AUTOCONNECT_MAX_RETRY);
    esp_wifi_connect();
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_autoconnect) {
            esp_wifi_connect();
        }
        return;
    }

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        esp_ip4addr_ntoa(&ev->ip_info.ip, s_ip, sizeof(s_ip));
        s_retry = 0;
        s_pending_next = false;
        s_fail = WIFI_CFG_FAIL_NONE;
        s_fail_ssid[0] = '\0';
        s_state = WIFI_CFG_STATE_CONNECTED;
        if (s_retry_timer != NULL) {
            esp_timer_stop(s_retry_timer);
        }
        ESP_LOGI(TAG, "connected \"%s\", ip %s", s_target_ssid, s_ip);
        return;
    }

    if (!(base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED)) {
        return;
    }

    const wifi_event_sta_disconnected_t *ev = (const wifi_event_sta_disconnected_t *)data;
    const int reason = (ev != NULL) ? ev->reason : 0;
    s_ip[0] = '\0';

    if (!s_autoconnect) {
        s_state = WIFI_CFG_STATE_IDLE;
        return;
    }

    if (reason_is_auth_failure(reason)) {
        /* 密码错没必要在同一个 AP 上耗 8 秒，直接换下一条 */
        s_fail = WIFI_CFG_FAIL_AUTH;
        strlcpy(s_fail_ssid, s_target_ssid, sizeof(s_fail_ssid));
        ESP_LOGW(TAG, "\"%s\" rejected (reason %d), password changed?", s_target_ssid, reason);
        schedule_next();
        return;
    }

    if (reason_is_no_ap(reason)) {
        s_fail = WIFI_CFG_FAIL_NO_AP;
        strlcpy(s_fail_ssid, s_target_ssid, sizeof(s_fail_ssid));
        ESP_LOGW(TAG, "\"%s\" not found (reason %d), try next", s_target_ssid, reason);
        schedule_next();
        return;
    }

    if (s_retry < AUTOCONNECT_MAX_RETRY) {
        s_retry++;
        s_state = WIFI_CFG_STATE_CONNECTING;
        if (s_retry_timer != NULL) {
            esp_timer_stop(s_retry_timer);
            esp_timer_start_once(s_retry_timer, AUTOCONNECT_RETRY_MS * 1000);
        }
        return;
    }

    s_fail = WIFI_CFG_FAIL_OTHER;
    strlcpy(s_fail_ssid, s_target_ssid, sizeof(s_fail_ssid));
    ESP_LOGW(TAG, "\"%s\" failed after %u retries (reason %d)",
             s_target_ssid, (unsigned)s_retry, reason);
    schedule_next();
}

static esp_err_t wifi_lazy_init(void)
{
    if (s_wifi_inited) {
        return ESP_OK;
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    if (esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") == NULL) {
        esp_netif_create_default_wifi_sta();
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        return err;
    }

    if (s_retry_timer == NULL) {
        const esp_timer_create_args_t timer_args = {
            .callback = retry_timer_cb,
            .name = "wifi_retry",
        };
        esp_timer_create(&timer_args, &s_retry_timer);
    }

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                        wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                        wifi_event_handler, NULL, NULL);

    err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    s_wifi_inited = true;
    return ESP_OK;
}

static int compare_rssi(const void *lhs, const void *rhs)
{
    const wifi_ap_t *a = (const wifi_ap_t *)lhs;
    const wifi_ap_t *b = (const wifi_ap_t *)rhs;
    return (int)b->rssi - (int)a->rssi;
}

esp_err_t wifi_config_scan(wifi_ap_t *out, int max_count, int *out_count)
{
    if (out == NULL || out_count == NULL || max_count <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;

    esp_err_t err = wifi_lazy_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi init failed: %s", esp_err_to_name(err));
        return err;
    }

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time = {
            .active = {
                .min = 60,
                .max = 120,
            },
        },
    };

    err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "scan start failed: %s", esp_err_to_name(err));
        return err;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num == 0) {
        return ESP_OK;
    }

    const uint16_t ask = ap_num > 32 ? 32 : ap_num;
    wifi_ap_record_t *records = calloc(ask, sizeof(wifi_ap_record_t));
    if (records == NULL) {
        return ESP_ERR_NO_MEM;
    }

    uint16_t got = ask;
    err = esp_wifi_scan_get_ap_records(&got, records);
    if (err != ESP_OK) {
        free(records);
        return err;
    }

    int count = 0;
    for (uint16_t i = 0; i < got && count < max_count; i++) {
        const char *ssid = (const char *)records[i].ssid;
        if (ssid[0] == '\0') {
            continue;   /* 隐藏 SSID */
        }

        bool duplicate = false;
        for (int j = 0; j < count; j++) {
            if (strcmp(out[j].ssid, ssid) == 0) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }

        strlcpy(out[count].ssid, ssid, sizeof(out[count].ssid));
        out[count].rssi = records[i].rssi;
        out[count].secure = records[i].authmode != WIFI_AUTH_OPEN;
        count++;
    }

    free(records);
    qsort(out, count, sizeof(out[0]), compare_rssi);
    *out_count = count;
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */

esp_err_t wifi_config_autoconnect(void)
{
    s_cand_count = wifi_config_list(s_cand, WIFI_CRED_MAX_SAVED);
    if (s_cand_count <= 0) {
        s_state = WIFI_CFG_STATE_FAILED;
        ESP_LOGW(TAG, "no credentials saved, skip auto connect");
        return ESP_ERR_NOT_FOUND;
    }

    /* 已经连着同一张网就别重复断连（app 里可能周期性调用这个接口） */
    if (s_state == WIFI_CFG_STATE_CONNECTED && strcmp(s_target_ssid, s_cand[0].ssid) == 0) {
        return ESP_OK;
    }

    s_cand_idx = 0;
    s_fail = WIFI_CFG_FAIL_NONE;
    s_fail_ssid[0] = '\0';
    ESP_LOGI(TAG, "auto connect: %d saved, try \"%s\"", s_cand_count, s_cand[0].ssid);
    return begin_candidate(0);
}

static esp_err_t start_single(const wifi_cred_t *cred)
{
    if (s_state == WIFI_CFG_STATE_CONNECTED && strcmp(s_target_ssid, cred->ssid) == 0) {
        return ESP_OK;
    }

    s_fail = WIFI_CFG_FAIL_NONE;
    s_fail_ssid[0] = '\0';
    s_cand[0] = *cred;
    s_cand_count = 1;
    s_cand_idx = 0;
    return begin_candidate(0);
}

esp_err_t wifi_config_connect_saved(const char *ssid)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    wifi_cred_t cred;
    esp_err_t err = wifi_config_get(ssid, &cred);
    if (err != ESP_OK) {
        return err;
    }

    /* 提到列表首位：下次开机先试这张网 */
    wifi_cred_t first;
    if (wifi_config_load(&first) != ESP_OK || strcmp(first.ssid, ssid) != 0) {
        err = wifi_config_save(ssid, cred.pass);
        if (err != ESP_OK) {
            return err;
        }
    }

    return start_single(&cred);
}

esp_err_t wifi_config_connect(const char *ssid, const char *pass)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = wifi_config_save(ssid, pass);
    if (err != ESP_OK) {
        return err;
    }

    wifi_cred_t cred;
    if (wifi_config_get(ssid, &cred) != ESP_OK) {
        memset(&cred, 0, sizeof(cred));
        strlcpy(cred.ssid, ssid, sizeof(cred.ssid));
        strlcpy(cred.pass, pass != NULL ? pass : "", sizeof(cred.pass));
    }
    return start_single(&cred);
}

wifi_config_state_t wifi_config_get_state(void)
{
    return s_state;
}

const char *wifi_config_get_ip(void)
{
    return s_ip;
}

const char *wifi_config_get_ssid(void)
{
    return s_target_ssid;
}

wifi_config_fail_t wifi_config_get_fail_reason(void)
{
    return s_fail;
}

const char *wifi_config_get_fail_ssid(void)
{
    return s_fail_ssid;
}
