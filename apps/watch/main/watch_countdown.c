/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "watch_countdown.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#include "watch_config.h"

static const char *TAG = "watch.cd";

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static int64_t s_total_ms = WATCH_CD_DEFAULT_MS;
static int64_t s_elapsed_ms;    /* 已走掉的时长（暂停时停在累计值） */
static int64_t s_started_us;    /* 本次运行的起点 */
static bool    s_running;
static bool    s_finished;

/** @brief 已走时长（调用方必须已进入临界区） */
static int64_t elapsed_locked(void)
{
    if (!s_running) {
        return s_elapsed_ms;
    }
    int64_t elapsed = s_elapsed_ms + (esp_timer_get_time() - s_started_us) / 1000;
    if (elapsed > s_total_ms) {
        elapsed = s_total_ms;
    }
    return elapsed;
}

void watch_countdown_set_total(int hours, int minutes, int seconds)
{
    if (hours < 0 || hours > 23 || minutes < 0 || minutes > 59 ||
        seconds < 0 || seconds > 59) {
        return;
    }
    const int64_t total_ms = ((int64_t)hours * 3600 + minutes * 60 + seconds) * 1000;

    taskENTER_CRITICAL(&s_lock);
    /* 未开始或已归零才能改：运行中/暂停中改会与已走进度冲突 */
    const bool editable = !s_running && (s_elapsed_ms == 0 || s_finished);
    if (editable) {
        s_total_ms = total_ms;
        s_elapsed_ms = 0;
        s_started_us = 0;
        s_finished = false;
    }
    taskEXIT_CRITICAL(&s_lock);

    if (!editable) {
        ESP_LOGW(TAG, "set_total(%02d:%02d:%02d) ignored: not idle",
                 hours, minutes, seconds);
        return;
    }
    ESP_LOGI(TAG, "total %02d:%02d:%02d", hours, minutes, seconds);
}

void watch_countdown_start(void)
{
    taskENTER_CRITICAL(&s_lock);
    if (s_running || s_total_ms <= 0) {
        taskEXIT_CRITICAL(&s_lock);
        return;
    }
    if (s_finished || s_elapsed_ms >= s_total_ms) {
        s_finished = false;     /* 上一轮已经归零：从满时长重新开始 */
        s_elapsed_ms = 0;
    }
    s_started_us = esp_timer_get_time();
    s_running = true;
    taskEXIT_CRITICAL(&s_lock);

    ESP_LOGI(TAG, "start");
}

void watch_countdown_pause(void)
{
    taskENTER_CRITICAL(&s_lock);
    if (!s_running) {
        taskEXIT_CRITICAL(&s_lock);
        return;
    }
    s_elapsed_ms += (esp_timer_get_time() - s_started_us) / 1000;
    if (s_elapsed_ms > s_total_ms) {
        s_elapsed_ms = s_total_ms;
    }
    s_started_us = 0;
    s_running = false;
    taskEXIT_CRITICAL(&s_lock);

    ESP_LOGI(TAG, "pause");
}

void watch_countdown_stop(void)
{
    taskENTER_CRITICAL(&s_lock);
    s_running = false;
    s_elapsed_ms = 0;
    s_started_us = 0;
    s_finished = false;
    taskEXIT_CRITICAL(&s_lock);

    ESP_LOGI(TAG, "stop");
}

void watch_countdown_snapshot(watch_countdown_snapshot_t *out)
{
    if (out == NULL) {
        return;
    }

    bool just_finished = false;

    taskENTER_CRITICAL(&s_lock);
    int64_t elapsed = elapsed_locked();
    /* 归零在快照里收敛：UI 每 100ms 取一次快照，判定一次就够，
     * 不必在模块里再起一个定时器 */
    if (s_total_ms > 0 && !s_finished && elapsed >= s_total_ms) {
        s_elapsed_ms = s_total_ms;
        s_started_us = 0;
        s_running = false;
        s_finished = true;
        elapsed = s_total_ms;
        just_finished = true;
    }
    out->running = s_running;
    out->finished = s_finished;
    out->total_ms = s_total_ms;
    out->remaining_ms = (s_total_ms > elapsed) ? (s_total_ms - elapsed) : 0;
    taskEXIT_CRITICAL(&s_lock);

    if (just_finished) {
        ESP_LOGI(TAG, "finished");
    }
}
