/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 共享 Wi-Fi 凭证存储
 *
 * 所有 app（selector / gmeter / xiaozhi / 以后的新 app）读写同一份配置：
 *   NVS namespace "wifi_cfg"
 *
 * 存的是"网络列表"而不是单条：
 *   - 索引 0 = 最近一次用过（开机优先连它），索引越大越久没用
 *   - 最多 WIFI_CRED_MAX_SAVED 条，存满后淘汰末尾那条
 *   - 老固件留下的单条 "ssid"/"pass" 会在首次读取时自动迁移进列表
 *
 * 约定：
 *   - selector 是唯一写入方（设置页保存 / 删除）
 *   - app 只读，不再各自用 menuconfig 硬编码账号
 *   - 换 app 不丢配置，除非手动清除
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_CRED_SSID_MAX      33
#define WIFI_CRED_PASS_MAX      65

/** @brief 最多保留几条已连过的网络（NVS 里约占用 1 KB） */
#define WIFI_CRED_MAX_SAVED     8

typedef struct {
    char ssid[WIFI_CRED_SSID_MAX];
    char pass[WIFI_CRED_PASS_MAX];
} wifi_cred_t;

typedef struct {
    char   ssid[WIFI_CRED_SSID_MAX];
    int8_t rssi;
    bool   secure;
} wifi_ap_t;

/* -------------------------------------------------------------------------- */
/* 列表读写                                                                    */
/* -------------------------------------------------------------------------- */

/** 读取"最近使用"的那条凭证。未保存过时返回 ESP_ERR_NOT_FOUND。 */
esp_err_t wifi_config_load(wifi_cred_t *out);

/**
 * @brief 保存/更新一条凭证，并把它提到列表首位。
 *
 * 同名 SSID 覆盖旧密码；列表满时淘汰最久没用的那条。自动 commit。
 */
esp_err_t wifi_config_save(const char *ssid, const char *pass);

/** 按 SSID 查找已保存凭证。没存过返回 ESP_ERR_NOT_FOUND。 */
esp_err_t wifi_config_get(const char *ssid, wifi_cred_t *out);

/** 指定 SSID 是否保存过。 */
bool wifi_config_is_saved(const char *ssid);

/**
 * @brief 删除一条凭证。
 *
 * 删的正好是当前连接/正在连的那条时，会主动断开并停止重连
 * （否则后台重试会一直用刚删掉的密码撞墙）。
 */
esp_err_t wifi_config_forget(const char *ssid);

/**
 * @brief 按"最近使用"顺序列出凭证（out[0] 最新）。
 * @return 实际写入的条数
 */
int wifi_config_list(wifi_cred_t *out, int max_count);

/** 已保存的条数。 */
int wifi_config_count(void);

/** 清除全部凭证（同时断开当前连接）。 */
esp_err_t wifi_config_clear(void);

/** 是否已经保存过至少一条非空 SSID。 */
bool wifi_config_has_credentials(void);

/* -------------------------------------------------------------------------- */
/* 后台自动连接（selector 与 app 通用）                                        */
/* -------------------------------------------------------------------------- */

typedef enum {
    WIFI_CFG_STATE_IDLE = 0,    /**< 还没发起连接 / 被主动断开 */
    WIFI_CFG_STATE_CONNECTING,  /**< 连接中 / 断线重试中 */
    WIFI_CFG_STATE_CONNECTED,   /**< 已拿到 IP */
    WIFI_CFG_STATE_FAILED,      /**< 没有凭证，或列表里的都试过了 */
} wifi_config_state_t;

/** 最近一次连接失败的原因（给 UI 提示用） */
typedef enum {
    WIFI_CFG_FAIL_NONE = 0,
    WIFI_CFG_FAIL_AUTH,     /**< 认证/握手失败：密码错了，或路由器换了加密方式 */
    WIFI_CFG_FAIL_NO_AP,    /**< 附近搜不到这个 SSID */
    WIFI_CFG_FAIL_OTHER,    /**< 重试用尽（信号弱、AP 拒绝等） */
} wifi_config_fail_t;

/**
 * @brief 按 NVS 里的凭证列表在后台自动连接（非阻塞）。
 *
 * 先连最近用过的那条。碰到"密码错"或"搜不到 AP"立刻换下一条，
 * 其它原因重试 4 次（间隔 2 秒）再换；全部失败置 FAILED。
 * 没有保存过凭证时返回 ESP_ERR_NOT_FOUND。
 */
esp_err_t wifi_config_autoconnect(void);

/** 用已保存的密码立刻连接指定网络（会把它提到列表首位）。 */
esp_err_t wifi_config_connect_saved(const char *ssid);

/** 保存（或更新）密码并立刻连接，用于新网络/改密码。 */
esp_err_t wifi_config_connect(const char *ssid, const char *pass);

/** 当前连接状态。 */
wifi_config_state_t wifi_config_get_state(void);

/** 已连接时的 IPv4 字符串；未连接返回空串。 */
const char *wifi_config_get_ip(void);

/** 最近一次连接（或正在连）的 SSID；从未连过返回空串。 */
const char *wifi_config_get_ssid(void);

/** 最近一次失败的原因。 */
wifi_config_fail_t wifi_config_get_fail_reason(void);

/** 最近一次失败对应的 SSID（未失败返回空串）。 */
const char *wifi_config_get_fail_ssid(void);

/**
 * @brief 扫描附近 AP（阻塞，约 2～4 秒）
 *
 * 首次调用会懒初始化 netif / event loop / esp_wifi(STA)，只扫描不连接。
 * 结果按信号强度降序，同名 SSID 去重。
 */
esp_err_t wifi_config_scan(wifi_ap_t *out, int max_count, int *out_count);

#ifdef __cplusplus
}
#endif
