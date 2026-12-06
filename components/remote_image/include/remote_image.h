/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * remote_image：把一张网图变成能直接塞给 LVGL 的图（异步、单张缓存）。
 *
 * 定位是"公共能力"：调用方只给一个 URL，组件在自己的低优先级任务里
 * 下载 → JPEG 解码 → 输出 RGB565（PSRAM），全程不阻塞调用方。
 *
 * 设计约束（都是踩过的坑）：
 *   · 绝不在调用者上下文里做 IO/解码：音乐 app 的播放任务一次阻塞就是断音；
 *   · 下载缓冲 / 解码输出全部走 PSRAM：内部 RAM 要留给刷屏的 DMA 中转块；
 *   · 两块输出缓冲轮转，不 free：换曲时旧图可能还在被 LVGL 画，
 *     只在下一次换图时才覆盖，避免 use-after-free 和堆碎片；
 *   · 只吃 baseline JPEG（TJpgDec 不支持 progressive），失败就当没有封面。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 单条 URL 的上限（DLNA 的 albumArtURI 实测 100~200 字节） */
#define REMOTE_IMAGE_URL_MAX    256

/** 当前封面的快照（任意任务可读） */
typedef struct {
    const lv_image_dsc_t *dsc;      /* 直接给 lv_image_set_src()；NULL = 没有封面 */
    uint32_t              generation;   /* 内容每变一次 +1，界面据此判断要不要重画 */
} remote_image_state_t;

/**
 * @brief 初始化：分配两块输出缓冲（PSRAM）并起下载/解码任务。
 *
 * @param max_side 解码后的长边上限（像素，内部按 8 对齐）。建议 96~128：
 *                 96 用于中心封面盘，128 兼顾以后放大显示。
 */
esp_err_t remote_image_init(int max_side);

/**
 * @brief 请求一张图（异步，立即返回）。
 *
 * 连续调用只保留最后一条；URL 与当前已加载的相同则直接忽略。
 * @param url 空串/NULL 等价于 remote_image_clear()。
 */
esp_err_t remote_image_load(const char *url);

/** @brief 丢掉当前图（换曲 / 停止投屏时调）。正在下载的请求也会被忽略。 */
void remote_image_clear(void);

/**
 * @brief 取当前封面快照。
 * @return true = 有图；false = 还没有（dsc 为 NULL）
 */
bool remote_image_get(remote_image_state_t *out);

#ifdef __cplusplus
}
#endif
