/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * plane_game：长空的纯逻辑（状态机 / 生成 / 碰撞 / 计分）
 *
 * 这里**不 include lvgl.h、不碰 NVS、不打印**，只吃一份输入、吐一份状态，
 * 渲染全部交给 plane_ui.c。这样改玩法时不用重编界面代码，也方便以后写单测。
 *
 * 坐标系：屏幕坐标，x 向右、y 向下，圆心 (233, 233)。
 *   机头永远指 12 点（世界不旋转），倾斜只改变飞机位置。
 *   前半圆（生成区）α ∈ (180°, 360°)，后半圆（计分区）α ∈ (0°, 180°)。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "plane_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PLANE_STATE_CALIB = 0,  /**< 采 700 ms 均值，定中性点 */
    PLANE_STATE_READY,      /**< 3、2、1 */
    PLANE_STATE_RUN,        /**< 跑物理 */
    PLANE_STATE_OVER,       /**< 冻结，等点击 */
} plane_state_t;

typedef enum {
    PLANE_OBJ_ROCK = 0,
    PLANE_OBJ_BALLOON,
    PLANE_OBJ_SHARD,
} plane_obj_kind_t;

typedef struct {
    bool active;
    bool in_field;      /**< 已经进入 R_PLAY，用来过滤"擦边飞过"的假障碍 */
    uint8_t kind;
    float x, y;
    float vx, vy;
    float vis_r;
    float hit_r;
} plane_obstacle_t;

typedef struct {
    bool active;
    float x, y;
    float vx, vy;
    float life;
    float life_max;
    uint32_t color;
} plane_particle_t;

typedef struct {
    plane_state_t state;
    uint32_t state_ms;

    bool imu_mode;          /**< false = IMU 不可用，触摸拖动 */
    float x, y;             /**< 飞机位置 */
    float vx, vy;           /**< 本帧实际位移速度（给压坡度/拖尾用） */
    float bank_deg;         /**< 视觉压坡度 */
    float last_roll;        /**< 最近一次有效姿态（IMU 偶发丢帧时沿用） */
    float last_pitch;

    /* 校准 */
    float cal_roll_sum;
    float cal_pitch_sum;
    uint32_t cal_count;
    bool cal_pose_bad;      /**< 握姿不在 20°~70°，界面提示调整 */
    float roll0;
    float pitch0;

    /* 计分 */
    uint32_t score;
    uint32_t best;

    plane_obstacle_t obs[PLANE_OBS_MAX];
    plane_particle_t fx[PLANE_FX_MAX];

    float spawn_ms;         /**< 距离下一次生成的毫秒数 */
} plane_game_t;

typedef struct {
    bool imu_ok;            /**< 本帧姿态是否有效 */
    float roll;
    float pitch;
    bool touching;          /**< 手指是否按住屏幕（触摸兜底模式用） */
    int32_t touch_x;
    int32_t touch_y;
    bool tap;               /**< 本帧发生了一次短按 */
} plane_input_t;

/** @brief 初始化一局（imu_mode=false 时跳过校准，直接倒计时） */
void plane_game_init(plane_game_t *g, uint32_t best, bool imu_mode);

/** @brief 推进一帧；dt_s 为真实间隔（s），内部会自行夹取 */
void plane_game_tick(plane_game_t *g, const plane_input_t *in, float dt_s);

#ifdef __cplusplus
}
#endif
