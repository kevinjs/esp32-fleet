/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * game 的音频/投屏接入层
 *
 * 只是薄胶水：把共享组件 audio_player（本地 WAV + DLNA 投屏 + 48 带频谱）
 * 和共享组件 dlna_renderer（SSDP/SOAP/GENA）接到一起，再暴露给游戏用。
 *
 * 关键约定：**全部异步**。没有任何一步会阻塞首帧或游戏循环 —— 没配网、
 * 连不上、没人投屏时，游戏照常玩，频谱全 0，弧面退化成平滑圆弧。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 起后台任务：初始化播放器 -> 连 Wi-Fi -> 起 DLNA renderer。
 *
 * 立即返回。失败只体现在 game_audio_state_text() 的文案上。
 */
esp_err_t game_audio_start(void);

/**
 * @brief 取最近一帧 48 带频谱（0..1，已做对数频带 + 下落平滑）。
 *
 * 任意任务可调，内部无阻塞。返回 false 表示还没有数据（此时 out 可能是旧值，
 * 调用方应结合 game_audio_playing() 决定是否清零）。
 */
bool game_audio_spectrum(float *out, int count);

/** @brief 是否真的在出声（投屏播放中）。暂停/断流时返回 false。 */
bool game_audio_playing(void);

/**
 * @brief 一句话状态，给界面的小字用（UTF-8，纯中文，不含符号）。
 *
 * 例：「播放中」「暂停」「等投屏」「未配网」「联网中」「音频错误」
 */
void game_audio_state_text(char *buf, size_t len);

#ifdef __cplusplus
}
#endif
