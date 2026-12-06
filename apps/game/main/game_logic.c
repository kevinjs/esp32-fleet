/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "game_logic.h"

#include <math.h>
#include <string.h>

#include "esp_random.h"
#include "game_config.h"

#define PI_F        3.14159265358979f
#define DEG2RAD_F   (PI_F / 180.0f)
#define RAD2DEG_F   (180.0f / PI_F)

/*
 * 表面基准半径 = 弧线的内沿。
 * 弧线中心线在 GAME_FIELD_R（220），线宽 4，所以底座内沿是 218。
 * 针根再往圆心缩 GAME_NEEDLE_GAP（悬空），针尖半径 = 针根 - 针长；
 * 针长从 GAME_NEEDLE_MIN（静音，等于弧宽）长到 GAME_WAVE_DEPTH（满幅）。
 */
#define SURF_R          (GAME_FIELD_R - (float)GAME_ARC_WIDTH * 0.5f)
#define NEEDLE_ROOT_R   (SURF_R - GAME_NEEDLE_GAP)

/* 静音 / 满幅时对应的针尖半径 */
#define SURF_SHALLOW    (NEEDLE_ROOT_R - GAME_NEEDLE_MIN)
#define SURF_DEEP       (NEEDLE_ROOT_R - GAME_WAVE_DEPTH)

/* 弧上采样点的角间距 */
#define SEG_DEG     ((GAME_ARC_HALF_DEG * 2.0f) / (float)(GAME_ARC_POINTS - 1))

static bool  s_over;
static int   s_score;
static float s_bx;          /* 球位置，屏幕中心为原点 */
static float s_by;
static float s_vx;          /* px/s */
static float s_vy;
static float s_arc_deg;

/* 每个采样点的针尖半径：物理与绘制共用这一份 */
static float s_surf[GAME_ARC_POINTS];

/** @brief 点 (x, y) 对应的圆周角：0° = 12 点，顺时针 */
static float angle_of(float x, float y)
{
    float deg = atan2f(x, -y) * RAD2DEG_F;
    if (deg < 0.0f) {
        deg += 360.0f;
    }
    return deg;
}

/** @brief 两个角度的最短差值，结果在 -180~180 */
static float angle_diff(float a, float b)
{
    float d = a - b;
    while (d > 180.0f) {
        d -= 360.0f;
    }
    while (d < -180.0f) {
        d += 360.0f;
    }
    return d;
}

static float clampf(float v, float lo, float hi)
{
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

/** @brief 把速度按"当前分数对应的目标速度"归一化 */
static void speed_apply(void)
{
    const float sp = sqrtf(s_vx * s_vx + s_vy * s_vy);
    if (sp < 0.01f) {
        return;
    }

    float target = GAME_BALL_SPEED_START + (float)s_score * GAME_BALL_SPEED_STEP;
    if (target > GAME_BALL_SPEED_MAX) {
        target = GAME_BALL_SPEED_MAX;
    }
    s_vx *= target / sp;
    s_vy *= target / sp;
}

/** @brief 把速度方向随机偏一点（波形已经提供了不确定性，默认关闭） */
static void velocity_jitter(void)
{
    if (GAME_BOUNCE_JITTER_DEG <= 0.0f) {
        return;
    }

    const float r = (float)(esp_random() % 2001) / 1000.0f - 1.0f;   /* -1..1 */
    const float rad = r * GAME_BOUNCE_JITTER_DEG * DEG2RAD_F;
    const float c = cosf(rad);
    const float s = sinf(rad);

    const float vx = s_vx * c - s_vy * s;
    const float vy = s_vx * s + s_vy * c;
    s_vx = vx;
    s_vy = vy;
}

/* -------------------------------------------------------------------------- */
/*  波形                                                                       */
/* -------------------------------------------------------------------------- */

void game_set_wave(const float *bands, int band_count)
{
    float target[GAME_ARC_POINTS];

    if (bands == NULL || band_count <= 0) {
        memset(target, 0, sizeof(target));
    } else {
        /* 48 带 -> 25 点：每点覆盖 [i*N/n, (i+1)*N/n) 取均值（峰值映射会让单根针乱跳） */
        for (int i = 0; i < GAME_ARC_POINTS; i++) {
            int k0 = i * band_count / GAME_ARC_POINTS;
            int k1 = (i + 1) * band_count / GAME_ARC_POINTS;
            if (k1 <= k0) {
                k1 = k0 + 1;
            }
            if (k1 > band_count) {
                k1 = band_count;
            }

            /*
             * 取覆盖带里的**最大值**而不是均值。
             * 采样点已经密到接近"一带一点"（41 点 / 48 带），再平均等于把峰值
             * 直接抹平 —— 屏幕上就只剩一点点动静，看不出振幅。
             */
            float peak = 0.0f;
            for (int k = k0; k < k1; k++) {
                const float v = clampf(bands[k], 0.0f, 1.0f);
                if (v > peak) {
                    peak = v;
                }
            }

            /* 指数曲线：把弱带压下去、强拍拉满 */
            float e = peak;
            if (e > 0.0f && GAME_WAVE_GAMMA != 1.0f) {
                e = powf(e, GAME_WAVE_GAMMA);
            }
            target[i] = e;
        }

        /*
         * 自动增益：按本帧峰值补高度。
         * 频谱绝对能量随曲目浮动（有的歌整圈带都在 0.3 上下），固定映射下
         * 针只有几个像素、看起来像没动。这里让"最强的针"至少到 GAME_WAVE_GAIN_MAX，
         * 峰值本来就足够大时不再放大，免得把底噪也拉满。
         */
        float emax = 0.0f;
        for (int i = 0; i < GAME_ARC_POINTS; i++) {
            if (target[i] > emax) {
                emax = target[i];
            }
        }
        if (emax > 0.05f) {
            const float gain = 1.0f / fmaxf(emax, GAME_WAVE_GAIN_MAX);
            for (int i = 0; i < GAME_ARC_POINTS; i++) {
                target[i] = clampf(target[i] * gain, 0.0f, 1.0f);
            }
        }

        /* [1,2,1]/4：消掉单点跳变，让波形看起来是连续的波纹而不是锯齿 */
        float tmp[GAME_ARC_POINTS];
        for (int i = 0; i < GAME_ARC_POINTS; i++) {
            const float l = target[(i > 0) ? i - 1 : 0];
            const float r = target[(i < GAME_ARC_POINTS - 1) ? i + 1 : GAME_ARC_POINTS - 1];
            tmp[i] = l * 0.25f + target[i] * 0.5f + r * 0.25f;
        }
        memcpy(target, tmp, sizeof(target));
    }

    /* 能量 -> 针尖半径，并按上升/下降不同系数做时间平滑。
       静音不是"零长度"，而是 GAME_NEEDLE_MIN 的一小截（和弧宽一样），
       所以这里在"静音半径"和"满幅半径"之间插值，而不是从 0 开始。 */
    for (int i = 0; i < GAME_ARC_POINTS; i++) {
        const float goal = SURF_SHALLOW + (SURF_DEEP - SURF_SHALLOW) * target[i];
        const float prev = s_surf[i];
        const float a = (goal < prev) ? GAME_WAVE_ATTACK : GAME_WAVE_RELEASE;
        s_surf[i] = prev + (goal - prev) * a;
    }

    /* 斜率限幅：先正向扫一遍，再反向扫一遍，保证任意相邻两点差不超过上限 */
    for (int i = 1; i < GAME_ARC_POINTS; i++) {
        s_surf[i] = clampf(s_surf[i], s_surf[i - 1] - GAME_WAVE_SLOPE_MAX,
                           s_surf[i - 1] + GAME_WAVE_SLOPE_MAX);
    }
    for (int i = GAME_ARC_POINTS - 2; i >= 0; i--) {
        s_surf[i] = clampf(s_surf[i], s_surf[i + 1] - GAME_WAVE_SLOPE_MAX,
                           s_surf[i + 1] + GAME_WAVE_SLOPE_MAX);
    }
}

int game_surface(float *r_out, int max_count)
{
    if (r_out == NULL || max_count <= 0) {
        return 0;
    }
    const int n = (max_count < GAME_ARC_POINTS) ? max_count : GAME_ARC_POINTS;
    memcpy(r_out, s_surf, (size_t)n * sizeof(float));
    return n;
}

float game_surface_base(void)
{
    return SURF_R;
}

float game_needle_root(void)
{
    return NEEDLE_ROOT_R;
}

/* -------------------------------------------------------------------------- */
/*  物理                                                                       */
/* -------------------------------------------------------------------------- */

/** @brief 第 i 个采样点相对屏幕中心的位置 */
static void point_of(int i, float r, float arc_deg, float *x, float *y)
{
    const float deg = arc_deg - GAME_ARC_HALF_DEG + SEG_DEG * (float)i;
    const float rad = deg * DEG2RAD_F;
    *x = sinf(rad) * r;
    *y = -cosf(rad) * r;
}

/**
 * @brief 与弧面折线求交并反弹。
 *
 * @return true 表示这一子步内发生过接触（速度已更新、位置已推回表面内侧）
 *
 * 法线取"该线段"的法线而不是径向：波形起伏时接触面的朝向本来就变了，
 * 球的反射方向正是由此决定 —— 这就是"波形决定反弹方向"的实现点。
 */
static bool collide_arc(void)
{
    const float br = GAME_BALL_R;
    const float px = s_bx;
    const float py = s_by;

    /*
     * 段长（6.8 px）比球半径（9 px）还短，球几乎总是同时落在两三段的范围内，
     * 所以这里必须取"最近的那一段"而不是第一段命中 —— 否则球会按旁边那根针的
     * 法线弹走，看起来像"穿模弹歪"。
     */
    int best = -1;
    float best_d2 = br * br;
    float best_dx = 0.0f;
    float best_dy = 0.0f;
    float best_qx = 0.0f;
    float best_qy = 0.0f;

    for (int i = 0; i < GAME_ARC_POINTS - 1; i++) {
        float x0, y0, x1, y1;
        point_of(i, s_surf[i], s_arc_deg, &x0, &y0);
        point_of(i + 1, s_surf[i + 1], s_arc_deg, &x1, &y1);

        const float dx = x1 - x0;
        const float dy = y1 - y0;
        const float len2 = dx * dx + dy * dy;
        if (len2 < 0.0001f) {
            continue;
        }

        float t = ((px - x0) * dx + (py - y0) * dy) / len2;
        t = clampf(t, 0.0f, 1.0f);
        const float qx = x0 + t * dx;
        const float qy = y0 + t * dy;

        const float ex = px - qx;
        const float ey = py - qy;
        const float d2 = ex * ex + ey * ey;
        if (d2 < best_d2) {
            best_d2 = d2;
            best = i;
            best_dx = dx;
            best_dy = dy;
            best_qx = qx;
            best_qy = qy;
        }
    }

    if (best < 0) {
        return false;
    }

    /* 段法线，统一成指向圆心（-q 方向） */
    float nx = -best_dy;
    float ny = best_dx;
    const float nl = sqrtf(nx * nx + ny * ny);
    nx /= nl;
    ny /= nl;
    if (nx * best_qx + ny * best_qy > 0.0f) {
        nx = -nx;
        ny = -ny;
    }

    const float vdot = s_vx * nx + s_vy * ny;
    if (vdot < 0.0f) {
        /* 朝外飞才反弹；法线已经包含了波形带来的偏转 */
        s_vx = (s_vx - 2.0f * vdot * nx) * GAME_RESTITUTION;
        s_vy = (s_vy - 2.0f * vdot * ny) * GAME_RESTITUTION;
        velocity_jitter();
        s_score++;
        speed_apply();
    }

    /* 无条件推回表面内侧：波形塌陷/展开时球可能"露"在外面，推回来即可，不算死 */
    s_bx = best_qx + nx * br;
    s_by = best_qy + ny * br;
    return true;
}

/** @brief 单个物理子步 */
static void physics_step(float dt)
{
    s_bx += s_vx * dt;
    s_by += s_vy * dt;

    const float r = sqrtf(s_bx * s_bx + s_by * s_by);
    const float br = GAME_BALL_R;

    /* 弧范围内：交给折线碰撞（含波形）；弧范围外：圆边即死亡线 */
    const float ball_deg = angle_of(s_bx, s_by);
    const float delta = angle_diff(ball_deg, s_arc_deg);

    if (fabsf(delta) <= GAME_ARC_HALF_DEG) {
        /* 先粗筛：球心比"满幅时的针尖"还靠内时不可能接触 */
        if (r >= SURF_DEEP - br - 1.0f) {
            (void)collide_arc();
        }
        return;
    }

    if (r > SURF_R - br) {
        s_over = true;
        const float k = (SURF_R - br) / r;
        s_bx *= k;
        s_by *= k;
        s_vx = 0.0f;
        s_vy = 0.0f;
    }
}

void game_reset(float arc_deg)
{
    s_over = false;
    s_score = 0;
    s_arc_deg = arc_deg;

    s_bx = 0.0f;
    s_by = 0.0f;

    /* 静音起点：一圈悬空的小刻度，波形由音乐慢慢灌进来 */
    for (int i = 0; i < GAME_ARC_POINTS; i++) {
        s_surf[i] = SURF_SHALLOW;
    }

    /* 从中心朝圆弧方向飞出：开局必定接住，玩家先看到一次完整反弹 */
    const float rad = arc_deg * DEG2RAD_F;
    s_vx = sinf(rad) * GAME_BALL_SPEED_START;
    s_vy = -cosf(rad) * GAME_BALL_SPEED_START;
}

void game_step(float dt_s, float gravity_deg, bool gravity_valid)
{
    if (gravity_valid) {
        s_arc_deg = gravity_deg;
    }
    if (s_over) {
        return;
    }
    if (dt_s <= 0.0f) {
        dt_s = (float)GAME_TICK_MS / 1000.0f;
    } else if (dt_s > 0.1f) {
        dt_s = 0.1f;    /* 掉帧时别让球瞬移出圆外 */
    }

    const float sub_dt = dt_s / (float)GAME_PHYS_SUBSTEPS;
    for (int i = 0; i < GAME_PHYS_SUBSTEPS && !s_over; i++) {
        physics_step(sub_dt);
    }
}

void game_view(game_view_t *out)
{
    if (out == NULL) {
        return;
    }
    out->over = s_over;
    out->score = s_score;
    out->bx = s_bx;
    out->by = s_by;
    out->arc_deg = s_arc_deg;
}
