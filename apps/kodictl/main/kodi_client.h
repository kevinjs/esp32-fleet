/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * Kodi JSON-RPC 客户端
 *
 * 线程模型：
 *   - UI 只调用 kodi_client_* 这些非阻塞函数；
 *   - 内部 worker 任务负责 HTTP、认证、轮询和重连；
 *   - 状态通过 kodi_client_status() 取快照，调用方不需要加锁。
 *
 * 只实现白名单内的遥控方法。不要在这里加 Settings.SetSettingValue /
 * Files.* 这类能改配置或读写文件的入口。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define KODI_HOST_MAX   48
#define KODI_USER_MAX   32
#define KODI_PASS_MAX   96
#define KODI_NAME_MAX   64
#define KODI_UUID_MAX   40

/** @brief 一个 Kodi 实例的连接参数（也是 NVS 里保存的内容） */
typedef struct {
    char     host[KODI_HOST_MAX];   /**< IPv4 或主机名，不含 http:// */
    uint16_t port;                  /**< HTTP JSON-RPC 端口，默认 8080 */
    char     user[KODI_USER_MAX];
    char     pass[KODI_PASS_MAX];
    char     name[KODI_NAME_MAX];   /**< mDNS 实例名，仅用于界面显示 */
    char     uuid[KODI_UUID_MAX];   /**< mDNS TXT uuid，用于识别同一台设备 */
} kodi_target_t;

typedef enum {
    KODI_STATE_IDLE = 0,    /**< 还没配置 */
    KODI_STATE_CONNECTING,  /**< 正在 Ping / 认证 */
    KODI_STATE_READY,       /**< 已连接，可以发命令 */
    KODI_STATE_AUTH_FAILED, /**< 401：用户名或密码错 */
    KODI_STATE_ERROR,       /**< 网络/HTTP/解析失败，后台会重试 */
} kodi_state_t;

/** @brief 界面用的状态快照 */
typedef struct {
    kodi_state_t state;
    bool         playing;
    bool         paused;
    int          volume;        /**< 0..100，未知为 -1 */
    bool         muted;
    int          player_id;     /**< -1 = 没有活动播放器 */
    int64_t      position_ms;
    int64_t      duration_ms;
    int          percent;       /**< 0..100 */
    char         title[128];
    char         subtitle[128];
    char         thumbnail[256];/**< 预留；当前界面不加载图片 */
    int64_t      updated_ms;
} kodi_status_t;

/** @brief 创建队列、互斥锁和 worker 任务（在 boot_switch_init 之后调用一次） */
esp_err_t kodi_client_init(void);

/**
 * @brief 配置目标并触发一次连接测试。
 *
 * 非阻塞：函数返回后 worker 会在后台 Ping；结果通过 state 反映。
 */
void kodi_client_configure(const kodi_target_t *target);

/** @brief 清空目标、停止重连（设置页“断开”用） */
void kodi_client_clear(void);

/** @brief 当前目标（返回内部指针，调用方不要修改；多任务下仅用于显示） */
const kodi_target_t *kodi_client_target(void);

kodi_state_t kodi_client_state(void);

/** @brief 拷贝一份状态快照 */
void kodi_client_status(kodi_status_t *out);

/** @brief 最近一次失败原因（短字符串，给界面显示） */
const char *kodi_client_last_error(void);

/* ------------------------------ 遥控命令 ------------------------------ */

/** @brief Input.ExecuteAction：up/down/left/right/select/back/home/info/contextmenu */
void kodi_client_nav(const char *action);

/** @brief 有活动播放器时 PlayPause，否则发 playpause 动作 */
void kodi_client_play_pause(void);

void kodi_client_stop(void);

/** @brief 按百分比跳转（0..100） */
void kodi_client_seek_percent(int percent);

/** @brief 相对跳转：smallforward / smallbackward / bigforward / bigbackward */
void kodi_client_seek_step(const char *step);

/** @brief 音量相对调整（负数为减小），内部按快照计算绝对值 */
void kodi_client_volume_delta(int delta);

/** @brief 直接设绝对音量 0..100（滑杆用，不依赖轮询快照） */
void kodi_client_set_volume(int volume);

void kodi_client_mute(void);

/** @brief "shutdown" 或 "reboot"；调用方必须先让用户确认 */
void kodi_client_power(const char *action);

#ifdef __cplusplus
}
#endif
