/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 倒计时状态机（与界面解耦，和 watch_stopwatch 同一种写法）
 *
 * 计时基准同样用 esp_timer_get_time()：不依赖系统时间，SNTP 校时跳变不影响倒计时。
 * 界面只做两件事：把快照画成进度环，以及把按钮点击转成下面的函数调用。
 *
 * 时长只在"还没开始"或"已经归零"时才允许修改（watch_countdown_set_total 会拒绝
 * 其它情况）。中途改时长会把已走的进度算乱，所以界面在运行中会把滚轮锁住，
 * 想改时间先按"停止"。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool    running;        /* 正在倒数 */
    bool    finished;       /* 已经归零（等用户停止或重新设置时长） */
    int64_t remaining_ms;   /* 剩余时长，归零后恒为 0 */
    int64_t total_ms;       /* 当前设定的总时长 */
} watch_countdown_snapshot_t;

/**
 * @brief 设置倒计时总时长（时/分/秒）。
 *
 * 只在未开始或已归零时生效，其它情况忽略并打日志（返回后请用快照核对）。
 */
void watch_countdown_set_total(int hours, int minutes, int seconds);

/** @brief 开始 / 继续；总时长为 0 时忽略 */
void watch_countdown_start(void);

/** @brief 暂停（保留已走的进度，可再开始继续） */
void watch_countdown_pause(void);

/** @brief 停止：回到设定时长、清掉进度与结束标志 */
void watch_countdown_stop(void);

/** @brief 读快照，供 UI 渲染；归零会在快照里收敛成 finished */
void watch_countdown_snapshot(watch_countdown_snapshot_t *out);
