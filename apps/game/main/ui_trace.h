/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/**
 * @file ui_trace.h
 * @brief 临时诊断：验证"元素旧位置到底有没有被刷掉"（定位完请连同 ui_trace.c 一起删除）。
 */
#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 装上 flush 探针（包一层 lv_display 的 flush_cb，并在里面取像素）。
 *
 * 只调用一次；重复调用是空操作。装上以后每秒打一行 `trace:` 汇总。
 */
void ui_trace_begin(lv_display_t *disp);

/**
 * @brief 记录一次元素位移，用于验证旧位置那块矩形有没有被完整刷过。
 *
 * @param old_cx, old_cy 移动前元素中心的**绝对屏幕坐标**
 * @param new_cx, new_cy 移动后元素中心的绝对屏幕坐标
 * @param r              元素半径（用于判断探测点是否被新位置盖住）
 *
 * 内部只在"没有探针在途"时抓样本，不会拖慢正常刷新。
 */
void ui_trace_ball(int32_t old_cx, int32_t old_cy, int32_t new_cx, int32_t new_cy, int32_t r);

#ifdef __cplusplus
}
#endif
