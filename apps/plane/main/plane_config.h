/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 长空（plane）· 所有可调参数
 *
 * 手感参数（死区、满偏角、曲线指数）只能真机试，这里给的是起点，
 * 对应 docs/zh/plane-game-design.md 第 3.5 节。
 */
#pragma once

/* ---------------- 屏幕与场地 ---------------- */
#define PLANE_SCREEN_SIZE       466                     /* 466x466 圆屏 */
#define PLANE_CX                (PLANE_SCREEN_SIZE / 2.0f)
#define PLANE_CY                (PLANE_SCREEN_SIZE / 2.0f)
#define PLANE_FIELD_R           220.0f                  /* 可活动圆半径，左右各留 13 px */
#define PLANE_SPAWN_R           244.0f                  /* 出生点半径：在可视圆外，滑进来 */
#define PLANE_EXIT_R            260.0f                  /* 离场半径：超过就销毁 */
#define PLANE_SPAWN_ARC_MIN     190.0f                  /* 出生角（屏幕角，270°=正上） */
#define PLANE_SPAWN_ARC_MAX     350.0f
#define PLANE_DIR_SPREAD_DEG    30.0f                   /* 速度方向 90° ± 30° */
#define PLANE_SPAWN_TRIES       8                       /* 方向不满足入射角时的重试次数 */

/*
 * 入射约束：-(P-C)/R · dir >= 0.55。
 * 0.35 只保证"从下半圆出"，但轨迹可能整条都擦在 R_PLAY 圆外（撞不到、白送分）；
 * 0.55 时圆心到轨迹的距离 244*0.835 = 204 < 220，确实会穿进场地。
 */
#define PLANE_MIN_INWARD_DOT    0.55f

/* ---------------- 飞机 ---------------- */
#define PLANE_HIT_R             11.0f                   /* 判定半径（视觉约 24 px 长，留擦身容错） */
#define PLANE_V_MAX             260.0f                  /* px/s，60Hz 下 4.3 px/帧 */
#define PLANE_BANK_DEG          12.0f                   /* 压坡度，纯视觉 */
#define PLANE_BANK_TAU_S        0.06f                   /* 压坡度低通：视觉跟随要快，否则看着"迟" */

/* ---------------- 倾角 → 速度 ---------------- */
/*
 * 手感三件套（死区 / 满偏角 / 曲线指数）决定"倾斜多少 → 飞多快"。
 * 想让飞机更跟手：死区调小、满偏角调小、指数调小（指数 <1 会让小角度更灵敏）。
 * 上一版 (2.5 / 18 / 20 / 1.6) 在 5° 倾角时只有 ~0.05 的输出（14 px/s），
 * 手感上就是"推了不动、过一会儿才走"。
 */
#define PLANE_ROLL_SIGN         (+1.0f)                 /* 右边缘压低 → 飞机右移；不对就翻号 */
#define PLANE_PITCH_SIGN        (+1.0f)                 /* 屏幕压平 → 飞机上移；不对就翻号 */
#define PLANE_TILT_DEAD_DEG     1.5f
#define PLANE_TILT_FULL_ROLL    16.0f
#define PLANE_TILT_FULL_PITCH   18.0f
#define PLANE_TILT_CLAMP_DEG    60.0f
#define PLANE_TILT_GAMMA        1.3f

/* ---------------- 校准 / 节奏 ---------------- */
#define PLANE_CALIB_MS          700                     /* 采均值时长 */
#define PLANE_POSE_MIN_DEG      20.0f                   /* pitch0 合法窗口下沿 */
#define PLANE_POSE_MAX_DEG      70.0f                   /* 上沿 */
#define PLANE_READY_MS          3000                    /* 3、2、1 */
#define PLANE_OVER_DEBOUNCE_MS  400                     /* 撞机后多久能点重开 */
#define PLANE_TICK_MS           16                      /* 逻辑 60 Hz，与 LVGL 刷新同频 */
#define PLANE_IMU_PERIOD_MS     5                       /* 采样 200 Hz，tick 拿到的姿态最多 5 ms 旧 */
#define PLANE_IMU_TASK_STACK    4096
#define PLANE_DEBUG_STATS       1                       /* 每秒打一行 fps/脏区统计 */

/* ---------------- 障碍 ---------------- */
#define PLANE_OBS_MAX           5                       /* 同屏上限（渲染预算 + 玩法密度） */
#define PLANE_FX_MAX            16                      /* 粒子上限（脏区数量要压在 32 以内） */
#define PLANE_SPAWN_MS_START    950
#define PLANE_SPAWN_MS_MIN      380
#define PLANE_SPAWN_MS_STEP     12                      /* 每分减少的毫秒 */
#define PLANE_OBS_SPEED_START   130.0f
#define PLANE_OBS_SPEED_STEP    5.0f
#define PLANE_OBS_SPEED_MAX     280.0f
#define PLANE_OBS_JITTER        0.15f                   /* 速度随机抖动 ±15% */
