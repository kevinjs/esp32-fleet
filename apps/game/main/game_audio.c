/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "game_audio.h"

#include <stdio.h>

#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "dlna_renderer.h"
#include "music_player.h"
#include "wifi_config.h"

#include "game_config.h"

static const char *TAG = "game.audio";

#define AUDIO_TASK_STACK    6144
#define AUDIO_POLL_MS       500
#define WIFI_RETRY_TICKS    60      /* FAILED 后每 500 ms 一个 tick，60 tick = 30 s 重试一次 */
#define SPEC_LOG_TICKS      4       /* 每 2 s 打一行频谱峰值，用来确认"数据真的到了" */

static volatile bool s_dlna_ready = false;
static volatile esp_err_t s_player_err = ESP_ERR_INVALID_STATE;

/* -------------------------------------------------------------------------- */
/*  播放器状态 -> UPnP TransportState                                          */
/* -------------------------------------------------------------------------- */

static dlna_transport_t to_transport(music_state_t state)
{
    switch (state) {
    case MUSIC_STATE_PLAYING:
        return DLNA_TRANSPORT_PLAYING;
    case MUSIC_STATE_PAUSED:
        return DLNA_TRANSPORT_PAUSED;
    case MUSIC_STATE_STOPPED:
        return DLNA_TRANSPORT_STOPPED;
    case MUSIC_STATE_INIT:
    case MUSIC_STATE_NO_TRACK:
    case MUSIC_STATE_ERROR:
    default:
        return DLNA_TRANSPORT_NO_MEDIA;
    }
}

/**
 * @brief 把真实进度回给手机。
 *
 * 只在投屏音源时上报：本地放 WAV 时手机那边没有媒体，回 PLAYING 反而会让
 * QQ 音乐的进度条乱跳。
 */
static void sync_transport(void)
{
    music_status_t st;
    music_player_status(&st);
    if (st.source != MUSIC_SOURCE_DLNA) {
        return;
    }
    dlna_renderer_set_transport(to_transport(st.state), st.position_ms, st.duration_ms);
}

/** @brief renderer 回调（HTTP 任务上下文，必须立即返回；播放器内部只投队列） */
static void on_dlna_cmd(dlna_cmd_t cmd, const char *uri, uint32_t value, void *user)
{
    (void)user;

    switch (cmd) {
    case DLNA_CMD_SET_URI: {
        dlna_media_info_t info = { 0 };
        dlna_renderer_get_media(&info);
        ESP_LOGI(TAG, "phone push: %s - %s (%u ms)", info.artist, info.title,
                 (unsigned)info.duration_ms);
        /* game 不显示封面，这里只取标题/歌手/时长 */
        music_player_play_url(uri, info.title, info.artist, info.duration_ms);
        break;
    }
    case DLNA_CMD_PLAY:
        music_player_resume();
        break;
    case DLNA_CMD_PAUSE:
        music_player_pause();
        break;
    case DLNA_CMD_STOP:
        music_player_stop();
        break;
    case DLNA_CMD_SEEK:
        music_player_seek(value);
        break;
    case DLNA_CMD_SET_VOLUME:
        /* 手机音量滑块走这里。链路：SOAP SetVolume -> 本回调 -> 播放任务 -> ES8311。
           日志用来区分"手机根本没过来说"和"说了但没生效" */
        ESP_LOGI(TAG, "volume cmd from phone: %u", (unsigned)value);
        music_player_set_volume((int)value);
        break;
    default:
        break;
    }
}

static bool start_renderer(void)
{
    const dlna_renderer_cfg_t cfg = {
        .friendly_name = GAME_DLNA_NAME,
        .model_name = "ESP32-S3 Rhythm Ball",
        .port = 8090,
        .on_cmd = on_dlna_cmd,
        .user = NULL,
    };

    if (dlna_renderer_start(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "renderer start failed");
        return false;
    }

    s_dlna_ready = true;
    ESP_LOGI(TAG, "DLNA ready: \"%s\" @ %s:%u", GAME_DLNA_NAME, wifi_config_get_ip(),
             (unsigned)dlna_renderer_port());
    return true;
}

/* -------------------------------------------------------------------------- */
/*  后台任务                                                                    */
/* -------------------------------------------------------------------------- */

/** @brief 每 2 s 打一行频谱摘要；没有数据时打"无" */
static void log_spectrum(void)
{
    float spec[GAME_SPEC_BANDS];
    if (!game_audio_spectrum(spec, GAME_SPEC_BANDS)) {
        ESP_LOGI(TAG, "spectrum: (no data)");
        return;
    }

    float peak = 0.0f;
    float sum = 0.0f;
    int peak_idx = 0;
    for (int i = 0; i < GAME_SPEC_BANDS; i++) {
        if (spec[i] > peak) {
            peak = spec[i];
            peak_idx = i;
        }
        sum += spec[i];
    }
    ESP_LOGI(TAG, "spectrum: peak %.2f @band %d, avg %.2f", (double)peak, peak_idx,
             (double)(sum / (float)GAME_SPEC_BANDS));
}

static void audio_task(void *arg)
{
    (void)arg;

    /*
     * 1) 播放器：开 I2S/ES8311、挂 storage、找 music-*.wav（没有是正常状态）
     *
     * 这里不再人为延后：那 3 s 的延迟只是用来定位"进 app 一声噗"到底来自
     * 显示还是音频，结论是音频侧（响声跟着延迟一起挪）。真正的修复在
     * es8311.c 的 es8311_enable()：首次上电后等 1 s 再开 PA。
     */
    s_player_err = music_player_init();
    if (s_player_err == ESP_ERR_NOT_FOUND) {
        ESP_LOGI(TAG, "no local track, waiting for DLNA cast");
    } else if (s_player_err != ESP_OK) {
        ESP_LOGE(TAG, "player init failed: %s (game runs silent)", esp_err_to_name(s_player_err));
    }

    /* 2) Wi-Fi：非阻塞；没凭证/连不上都不影响游戏 */
    if (wifi_config_autoconnect() != ESP_OK) {
        ESP_LOGW(TAG, "no Wi-Fi credentials, casting unavailable (set it in selector)");
    }

    bool started = false;
    uint32_t failed_ticks = 0;
    uint32_t log_ticks = 0;

    while (true) {
        const wifi_config_state_t ws = wifi_config_get_state();

        if (!started) {
            if (ws == WIFI_CFG_STATE_CONNECTED) {
                /* 投屏是实时流：默认 WIFI_PS_MIN_MODEM 要等 DTIM 才收包，实测会给
                   单次 8 KB read 带来 50~150 ms 的周期性尖峰，正好把 I2S DMA 打空
                   （听感是偶尔"咔"一下）。播放器场景直接关掉省电。 */
                const esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
                ESP_LOGI(TAG, "wifi power save off: %s", esp_err_to_name(ps));
                started = start_renderer();
                failed_ticks = 0;
            } else if (ws == WIFI_CFG_STATE_FAILED) {
                /* 组件内部重试 10 次就放弃，这里每 30 s 再拉一次，避免必须重启 app */
                if (++failed_ticks >= WIFI_RETRY_TICKS) {
                    failed_ticks = 0;
                    ESP_LOGI(TAG, "wifi retry");
                    wifi_config_autoconnect();
                }
            }
        } else {
            sync_transport();
            if (++log_ticks >= SPEC_LOG_TICKS) {
                log_ticks = 0;
                log_spectrum();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(AUDIO_POLL_MS));
    }
}

/* -------------------------------------------------------------------------- */

esp_err_t game_audio_start(void)
{
    if (xTaskCreate(audio_task, "game.audio", AUDIO_TASK_STACK, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool game_audio_spectrum(float *out, int count)
{
    if (out == NULL || count <= 0) {
        return false;
    }
    return music_player_spectrum(out, count);
}

bool game_audio_playing(void)
{
    music_status_t st;
    music_player_status(&st);
    return st.state == MUSIC_STATE_PLAYING;
}

void game_audio_state_text(char *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return;
    }

    if (s_player_err != ESP_OK && s_player_err != ESP_ERR_NOT_FOUND &&
        s_player_err != ESP_ERR_INVALID_STATE) {
        snprintf(buf, len, "音频不可用");
        return;
    }

    music_status_t st;
    music_player_status(&st);
    switch (st.state) {
    case MUSIC_STATE_PLAYING:
        snprintf(buf, len, "播放中");
        return;
    case MUSIC_STATE_PAUSED:
        snprintf(buf, len, "暂停");
        return;
    case MUSIC_STATE_STOPPED:
        snprintf(buf, len, "投屏结束");
        return;
    case MUSIC_STATE_ERROR:
        snprintf(buf, len, "音频错误");
        return;
    default:
        break;
    }

    if (s_dlna_ready) {
        snprintf(buf, len, "等投屏");
        return;
    }

    const wifi_config_state_t ws = wifi_config_get_state();
    if (ws == WIFI_CFG_STATE_FAILED) {
        snprintf(buf, len, "未配网");
    } else if (ws == WIFI_CFG_STATE_CONNECTED) {
        snprintf(buf, len, "启动投屏");
    } else {
        snprintf(buf, len, "联网中");
    }
}
