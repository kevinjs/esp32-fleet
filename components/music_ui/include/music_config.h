/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * music 可调参数集中在这里。
 *
 * 0.1.0 只支持一种格式：48 kHz / 16 bit / 单声道 PCM WAV
 * （I2S 与 ES8311 在启动时按这个采样率固定配置，换采样率要改代码重编）。
 */
#pragma once

/* 播放通路的参数（采样率/声道/输出块/存储/fifo/网络超时）都在组件里，
   music 与 game 共用一份 */
#include "audio_player_cfg.h"

/* ------------------------------ 界面刷新 ------------------------------ */

/** 单个解码块最长占用的播放时间上限，用来给界面刷新兜底 */
#define MUSIC_UI_TICK_MS            200

/**
 * 圆周律动的刷新周期。
 * 30 ms ≈ 33 Hz：取样点已经锚在"即将进 DMA 的那一帧"，界面这一侧的等待就是
 * 这个周期（平均 15 ms）。失效面积只取变化的那一段，这频率的开销扛得住。
 */
#define MUSIC_SPEC_TICK_MS          45

/* ------------------------------ 按键 ------------------------------ */

/** BOOT 键 GPIO（本板 BOOT = GPIO0，低电平有效） */
#define MUSIC_BOOT_GPIO             0

/** 长按多久由 boot_switch 接管回 selector（ms） */
#define MUSIC_BOOT_SELECTOR_MS      3000

/* ------------------------------ 网络 / DLNA 投屏 ------------------------------ */

/** 手机 QPlay / DLNA 设备列表里显示的名字（UTF-8，手机按原名显示） */
#define MUSIC_DLNA_NAME             "乐乐酱的吧唧"

/* ------------------------------ 界面 ------------------------------ */

#define MUSIC_COL_TEXT              0xF2F2F2    /* 与 selector 的 UI_COLOR_TEXT 一致 */
#define MUSIC_COL_MUTED             0x8A8A99    /* 与 selector 的 UI_COLOR_MUTED 一致 */
#define MUSIC_COL_TRACK             0x232333    /* 进度条轨道 */
#define MUSIC_COL_ACCENT            0x7C5CFF    /* selector 主色 */
#define MUSIC_COL_ACCENT_2          0x35D0FF    /* 主色渐变末端（青） */
#define MUSIC_COL_WARN              0xE5B454
#define MUSIC_COL_ERR               0xE74C3C
#define MUSIC_COL_CARD              0x181826
