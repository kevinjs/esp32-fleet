/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * audio_player 的可调参数：只放播放通路自己的常量。
 *
 * 界面配色、按键引脚、律动刷新周期这些属于 app，留在各自的 music_config.h /
 * game_config.h 里 —— 组件不该知道谁在用它。
 *
 * 0.1.x 只支持一种本地格式：48 kHz / 16 bit / 单声道 PCM WAV
 * （I2S 与 ES8311 在启动时按这个采样率固定配置，换采样率要改代码重编）。
 */
#pragma once

/* ------------------------------ 音频 ------------------------------ */

#define MUSIC_SAMPLE_RATE           48000
#define MUSIC_CHANNELS              1
#define MUSIC_BITS_PER_SAMPLE       16

/**
 * 解码输出块。
 * FLAC 一帧最大 = blocksize(4608~6144) × 声道 × 采样位宽，实测 QQ 音乐 SQ
 * 要 24576 字节，16 KB 会直接 ESP_AUDIO_ERR_BUFF_NOT_ENOUGH（手机侧表现为"播放失败"）。
 * 可以放 PSRAM：i2s_channel_write 会先把数据拷进内部 DMA 描述符再发。
 */
#define MUSIC_OUT_CHUNK             (32 * 1024)

/* ------------------------------ 存储 ------------------------------ */

#define MUSIC_STORAGE_LABEL         "storage"
#define MUSIC_STORAGE_BASE          "/storage"
#define MUSIC_TRACK_PREFIX          "music-"
#define MUSIC_TRACK_SUFFIX          ".wav"

/* ------------------------------ 网络 / DLNA 投屏 ------------------------------ */

/** HTTP 拉流一次读多少字节（放 PSRAM；QQ 音乐 CDN 是普通 HTTP，非分片） */
#define MUSIC_NET_CHUNK             (8 * 1024)

/** 拉流超时：断网/链接过期（vkey 有有效期）时不要卡死播放任务 */
#define MUSIC_NET_TIMEOUT_MS        8000

/** 等拉流任务把连接建起来的超时（超时报错，别让播放任务干等） */
#define MUSIC_NET_OPEN_TIMEOUT_MS   10000

/** 播控命令队列深度：SetURI→Play 连发时不能丢 */
#define MUSIC_CMD_QUEUE_LEN         4

/** URL 上限：QQ 音乐的 vkey 链接实测 250~400 字节（与 dlna_renderer 的 URI_CAP 对齐） */
#define MUSIC_URL_MAX               640
