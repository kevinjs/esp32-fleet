/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 律动弹球的可调参数集中在这里。
 *
 * 第一步（当前）：只有重力控制的圆弧和小球反弹，还没有音乐频谱。
 *
 * 玩法：
 *   屏幕内沿有一段 72° 的圆弧，位置直接跟着重力方向走——把设备当怀表拿，
 *   在屏幕平面内转动（绕屏幕法线），圆弧就沿着圆周跑。
 *   小球在圆内直线飞行，撞到圆弧按表面反射；撞到没有圆弧的那段圆边则结束。
 */
#pragma once

/* ------------------------------ 场地 ------------------------------ */

#define GAME_SCREEN_SIZE        466
#define GAME_FIELD_R            220.0f   /* 内沿半径，留 13px 避免贴到屏幕边 */
#define GAME_BALL_R             9.0f

/* ------------------------------ 圆弧 ------------------------------ */

#define GAME_ARC_HALF_DEG       36.0f    /* 总宽 72°（整圆的 1/5） */
#define GAME_ARC_POINTS         41       /* 折线采样点，1.8° 一段（r=218 处约 6.8 px） */
#define GAME_ARC_WIDTH          4        /* 底座线宽：细到像一条线，律动针才是主角 */

/* ------------------------------ 小球 ------------------------------ */

#define GAME_BALL_SPEED_START   200.0f   /* px/s */
#define GAME_BALL_SPEED_STEP    7.0f     /* 每接住一次加速 */
#define GAME_BALL_SPEED_MAX     430.0f
#define GAME_RESTITUTION        0.985f   /* 每次碰撞的能量损失 */
#define GAME_BOUNCE_JITTER_DEG  0.0f     /* 反射方向的随机扰动，0 = 完全可预测（波形已提供不确定性） */

/**
 * 物理子步数：每帧位移拆成几段做碰撞检测。
 * 430 px/s × 20 ms = 8.6 px/帧，而波形采样段长约 6.8 px，
 * 拆 2 段后单步 4.3 px，仍小于一段，不会"跳过"一个尖峰。
 */
#define GAME_PHYS_SUBSTEPS      2

/* ------------------------------ 频谱波形 ------------------------------ */

/**
 * 针根与圆弧内沿之间的悬空距离（px）。
 * 静音时是一圈悬空的小刻度，有音乐才从刻度处向内"伸"出来 —— 这样底座弧永远
 * 是完整的一根线，律动不会把弧本身撕成锯齿。
 */
#define GAME_NEEDLE_GAP         6.0f

/** 静音时的针长：和底座线宽一致，看起来是一颗颗小刻度，不是一个点 */
#define GAME_NEEDLE_MIN         ((float)GAME_ARC_WIDTH)

/**
 * 针最长多少像素（= 表面最多向内凹多少）。
 * 配合 1.8 的指数曲线，只有强拍才会拉满；安静时表面仍是平滑圆弧。
 * 再大（>50）球会被困在深槽里出不来，得分节奏明显变慢。
 */
#define GAME_WAVE_DEPTH         45.0f

/**
 * 能量 -> 针长的指数曲线（>1 越大，弱频带压得越低、强拍越突出）。
 * 注意这里不能再取大：采样点已经密到接近"一带一点"，单带能量普遍只有
 * 0.3~0.6，gamma 太大（1.8）会把整圈针压成几像素，看起来像不动。
 * 差异主要由 GAME_WAVE_GAIN_MAX 的自动增益来体现。
 */
#define GAME_WAVE_GAMMA         1.3f

/**
 * 自动增益：本帧最强的那根针至少要有这个高度比例。
 * 频谱的绝对能量随曲目/音量浮动很大，固定映射下"安静的曲子整圈针都只有几像素"。
 * 这里按帧内峰值补增益（峰值低于该值时最多放大 1/该值 倍），
 * 峰值已经很足时不再放大，避免把底噪也拉满。
 */
#define GAME_WAVE_GAIN_MAX      0.60f

/**
 * 相邻针尖的半径差上限（px）。段长 ≈ 6.8 px 时，5 px 对应法线偏转 ≤ 36°。
 * 注意这个值必须跟着采样点数走：点变密后段长变短，同样的 px 差意味着更陡的坡。
 * 不限的话，一根突兀的针能把球直接弹回中心；限太死则深槽被抹平、律动变钝。
 */
#define GAME_WAVE_SLOPE_MAX     5.0f

/** 时间平滑：凸起（半径变小）跟得快，回落慢一点，观感上像"波纹铺开" */
#define GAME_WAVE_ATTACK        0.55f
#define GAME_WAVE_RELEASE       0.30f

/** 针的颜色：低频端红 → 高频端蓝（4 个锚点线性插值） */
#define GAME_WAVE_COL_0         0xFF3B30
#define GAME_WAVE_COL_1         0xFF9500
#define GAME_WAVE_COL_2         0xA24BFF
#define GAME_WAVE_COL_3         0x0A84FF

/* ------------------------------ 刷新 ------------------------------ */

#define GAME_TICK_MS            20
#define GAME_IMU_PERIOD_MS      10

/* ------------------------------ IMU ------------------------------ */

/**
 * 重力方向低通时间常数（s）。
 * 0.06 实测约等于"转动手腕后 3~4 帧跟上"，再小会把手的抖动直接传给圆弧。
 */
#define GAME_GRAVITY_TAU_S      0.06f

/** 屏幕平面内重力分量下限（m/s²，0.2g）。低于它说明设备接近平放，方向不可信 */
#define GAME_GRAVITY_MIN_MPS2   2.0f

/**
 * 轴向修正。屏幕坐标 x 向右、y 向下；
 * 目标是让"设备哪一侧更低"对应圆弧跑到那一侧。装反了就改符号。
 */
#define GAME_ACCEL_X_SIGN       (1.0f)
#define GAME_ACCEL_Y_SIGN       (1.0f)

/* ------------------------------ 音频 / 投屏 ------------------------------ */

/**
 * 手机 QPlay 设备列表里显示的名字。
 * 与 music 的"乐乐酱的吧唧"区分开：同网段时两个 app 各显一台设备。
 */
#define GAME_DLNA_NAME          "乐乐酱的弹球"

/** 频谱带数，必须与 components/audio_player 的 MUSIC_SPEC_BANDS 一致 */
#define GAME_SPEC_BANDS         48

/* ------------------------------ 按键 ------------------------------ */

/** 长按回 selector 的时间（ms），与 boot_switch 的默认配置一致 */
#define GAME_BOOT_SELECTOR_MS   3000
