/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include <string.h>

#include "plane_game.h"

#define DEG2RAD_F   0.01745329251994f
#define TWO_PI_F    6.28318530717959f

/* -------------------------------------------------------------------------- */
/*  小工具                                                                      */
/* -------------------------------------------------------------------------- */

static uint32_t s_rng = 0x1234567u;

/** @brief xorshift32，0..1 均匀分布（逻辑层不引 esp_random，方便单测） */
static float rnd01(void)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return (float)(s_rng & 0xFFFFFFu) / 16777216.0f;
}

static float clampf(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

/** @brief 障碍外观/尺寸/速度系数 */
typedef struct {
    float vis_r;
    float hit_r;
    float speed_mul;
    uint32_t color;
} kind_spec_t;

static const kind_spec_t KINDS[] = {
    { 15.0f, 13.0f, 1.00f, 0xB8BCC6 },  /* 石块：主体 */
    { 13.0f, 11.0f, 0.85f, 0xFF8A5B },  /* 气球：暖色，慢 */
    {  9.0f,  8.0f, 1.30f, 0x6BE3D6 },  /* 碎片：小而快 */
};

/* -------------------------------------------------------------------------- */
/*  倾角 → 速度                                                                 */
/* -------------------------------------------------------------------------- */

/**
 * @brief 单轴映射：死区外线性归一，再取 gamma 曲线，输出 -1..1。
 *
 * 手腕左右和前后活动范围不同（18° / 20°），所以两轴分开算，不共用一个半径。
 */
static float tilt_axis(float deg, float dead, float full)
{
    deg = clampf(deg, -PLANE_TILT_CLAMP_DEG, PLANE_TILT_CLAMP_DEG);
    const float mag = fabsf(deg);
    if (mag <= dead) {
        return 0.0f;
    }
    float t = (mag - dead) / (full - dead);
    if (t > 1.0f) {
        t = 1.0f;
    }
    t = powf(t, PLANE_TILT_GAMMA);
    return (deg > 0.0f) ? t : -t;
}

/* -------------------------------------------------------------------------- */
/*  粒子                                                                        */
/* -------------------------------------------------------------------------- */

static void burst(plane_game_t *g, float x, float y, uint32_t color, int n)
{
    for (int i = 0; i < n; i++) {
        plane_particle_t *p = NULL;
        for (int j = 0; j < PLANE_FX_MAX; j++) {
            if (!g->fx[j].active) {
                p = &g->fx[j];
                break;
            }
        }
        if (p == NULL) {
            return;
        }
        const float ang = rnd01() * TWO_PI_F;
        const float sp = 40.0f + rnd01() * 120.0f;
        memset(p, 0, sizeof(*p));
        p->active = true;
        p->x = x;
        p->y = y;
        p->vx = cosf(ang) * sp;
        p->vy = sinf(ang) * sp;
        p->life_max = 0.28f + rnd01() * 0.22f;
        p->life = p->life_max;
        p->color = color;
    }
}

static void tick_particles(plane_game_t *g, float dt_s)
{
    for (int i = 0; i < PLANE_FX_MAX; i++) {
        plane_particle_t *p = &g->fx[i];
        if (!p->active) {
            continue;
        }
        p->life -= dt_s;
        if (p->life <= 0.0f) {
            p->active = false;
            continue;
        }
        p->x += p->vx * dt_s;
        p->y += p->vy * dt_s;
        /* 阻尼：粒子在 0.3~0.5 s 内停住，像碎屑而不是烟花 */
        const float damp = 1.0f - fminf(1.0f, 3.0f * dt_s);
        p->vx *= damp;
        p->vy *= damp;
    }
}

/* -------------------------------------------------------------------------- */
/*  障碍                                                                        */
/* -------------------------------------------------------------------------- */

static int active_count(const plane_game_t *g)
{
    int n = 0;
    for (int i = 0; i < PLANE_OBS_MAX; i++) {
        if (g->obs[i].active) {
            n++;
        }
    }
    return n;
}

static float spawn_interval_ms(const plane_game_t *g)
{
    float ms = PLANE_SPAWN_MS_START - PLANE_SPAWN_MS_STEP * (float)g->score;
    if (ms < PLANE_SPAWN_MS_MIN) {
        ms = PLANE_SPAWN_MS_MIN;
    }
    return ms;
}

/**
 * @brief 生成一个障碍。
 *
 * 两条约束必须同时满足，否则会出现"在边上出生、直接飞出场地"的假障碍：
 *   1) 出生角落在前半圆（190°~350°，避开正左/正右）；
 *   2) 速度方向 90° ± 30°，且入射角足够大（点积 >= 0.55），确保轨迹穿过场地。
 *
 * 由这两条可证：从上半圆进入、朝下飞的弦必然从下半圆离开，
 * 所以离场时只需判 y > C.y 就计分（见设计文档 4.1 的证明）。
 */
static bool spawn_obstacle(plane_game_t *g)
{
    float alpha = 0.0f;
    float beta = 0.0f;
    bool found = false;

    for (int t = 0; t < PLANE_SPAWN_TRIES; t++) {
        const float a = PLANE_SPAWN_ARC_MIN +
                        rnd01() * (PLANE_SPAWN_ARC_MAX - PLANE_SPAWN_ARC_MIN);
        const float b = 90.0f + (rnd01() * 2.0f - 1.0f) * PLANE_DIR_SPREAD_DEG;
        const float ar = a * DEG2RAD_F;
        const float br = b * DEG2RAD_F;
        /* (C-P)/R · dir = -(cosα·cosβ + sinα·sinβ) = -cos(α-β) */
        const float inward = -(cosf(ar) * cosf(br) + sinf(ar) * sinf(br));
        if (inward >= PLANE_MIN_INWARD_DOT) {
            alpha = a;
            beta = b;
            found = true;
            break;
        }
    }
    if (!found) {
        return false;
    }

    plane_obstacle_t *o = NULL;
    for (int i = 0; i < PLANE_OBS_MAX; i++) {
        if (!g->obs[i].active) {
            o = &g->obs[i];
            break;
        }
    }
    if (o == NULL) {
        return false;
    }

    const float u = rnd01();
    const uint8_t kind = (u < 0.55f) ? PLANE_OBJ_ROCK
                         : (u < 0.85f) ? PLANE_OBJ_BALLOON
                         : PLANE_OBJ_SHARD;
    const kind_spec_t *k = &KINDS[kind];

    float speed = PLANE_OBS_SPEED_START + PLANE_OBS_SPEED_STEP * (float)g->score;
    speed = fminf(speed, PLANE_OBS_SPEED_MAX);
    speed *= k->speed_mul;
    speed *= 1.0f + (rnd01() * 2.0f - 1.0f) * PLANE_OBS_JITTER;

    const float ar = alpha * DEG2RAD_F;
    const float br = beta * DEG2RAD_F;

    memset(o, 0, sizeof(*o));
    o->active = true;
    o->in_field = false;
    o->kind = kind;
    o->x = PLANE_CX + PLANE_SPAWN_R * cosf(ar);
    o->y = PLANE_CY + PLANE_SPAWN_R * sinf(ar);
    o->vx = speed * cosf(br);
    o->vy = speed * sinf(br);
    o->vis_r = k->vis_r;
    o->hit_r = k->hit_r;
    return true;
}

/* -------------------------------------------------------------------------- */
/*  一局的起止                                                                  */
/* -------------------------------------------------------------------------- */

static void round_reset(plane_game_t *g)
{
    g->score = 0;
    g->x = PLANE_CX;
    g->y = PLANE_CY;
    g->vx = 0.0f;
    g->vy = 0.0f;
    g->bank_deg = 0.0f;
    memset(g->obs, 0, sizeof(g->obs));
    memset(g->fx, 0, sizeof(g->fx));
    g->spawn_ms = 0.0f;
    g->state_ms = 0;
    g->cal_roll_sum = 0.0f;
    g->cal_pitch_sum = 0.0f;
    g->cal_count = 0;
    g->cal_pose_bad = false;
    g->state = g->imu_mode ? PLANE_STATE_CALIB : PLANE_STATE_READY;
}

void plane_game_init(plane_game_t *g, uint32_t best, bool imu_mode)
{
    memset(g, 0, sizeof(*g));
    g->best = best;
    g->imu_mode = imu_mode;
    s_rng ^= best * 2654435761u + 0x9E3779B9u;
    if (s_rng == 0) {
        s_rng = 0x1234567u;
    }
    round_reset(g);
}

/* -------------------------------------------------------------------------- */
/*  各状态                                                                      */
/* -------------------------------------------------------------------------- */

static void tick_calib(plane_game_t *g, const plane_input_t *in, float dt_s)
{
    g->state_ms += (uint32_t)(dt_s * 1000.0f);

    if (in->imu_ok) {
        g->cal_roll_sum += in->roll;
        g->cal_pitch_sum += in->pitch;
        g->cal_count++;
    }

    if (g->state_ms < PLANE_CALIB_MS) {
        return;
    }

    bool ok = false;
    if (g->cal_count >= 8) {
        const float p = g->cal_pitch_sum / (float)g->cal_count;
        const float r = g->cal_roll_sum / (float)g->cal_count;
        if (p >= PLANE_POSE_MIN_DEG && p <= PLANE_POSE_MAX_DEG) {
            g->pitch0 = p;
            g->roll0 = r;
            g->state = PLANE_STATE_READY;
            g->state_ms = 0;
            ok = true;
        }
    }
    g->cal_pose_bad = !ok;
    g->cal_roll_sum = 0.0f;
    g->cal_pitch_sum = 0.0f;
    g->cal_count = 0;
    g->state_ms = 0;
}

static void tick_ready(plane_game_t *g, float dt_s)
{
    g->state_ms += (uint32_t)(dt_s * 1000.0f);
    if (g->state_ms >= PLANE_READY_MS) {
        g->state = PLANE_STATE_RUN;
        g->state_ms = 0;
        /* 开局先给 0.6 个生成间隔的喘息时间 */
        g->spawn_ms = PLANE_SPAWN_MS_START * 0.6f;
    }
}

static void tick_over(plane_game_t *g, const plane_input_t *in, float dt_s)
{
    g->state_ms += (uint32_t)(dt_s * 1000.0f);
    if (in->tap && g->state_ms >= PLANE_OVER_DEBOUNCE_MS) {
        round_reset(g);
    }
}

static void move_plane(plane_game_t *g, const plane_input_t *in, float dt_s)
{
    float nx;
    float ny;
    float bank_src;     /* -1..1：横向"意图"，压坡度用它，不用当帧实际位移 */

    if (g->imu_mode) {
        if (in->imu_ok) {
            g->last_roll = in->roll;
            g->last_pitch = in->pitch;
        }
        const float right = (g->last_roll - g->roll0) * PLANE_ROLL_SIGN;
        const float fwd = (g->last_pitch - g->pitch0) * PLANE_PITCH_SIGN;
        const float ax = tilt_axis(right, PLANE_TILT_DEAD_DEG, PLANE_TILT_FULL_ROLL);
        const float ay = tilt_axis(fwd, PLANE_TILT_DEAD_DEG, PLANE_TILT_FULL_PITCH);
        nx = g->x + PLANE_V_MAX * ax * dt_s;
        ny = g->y - PLANE_V_MAX * ay * dt_s;   /* 屏幕 y 向下，前推 = 上移 */
        bank_src = ax;
    } else {
        /* 触摸兜底：按住哪里飞机就去哪里，松手停住 */
        nx = in->touching ? (float)in->touch_x : g->x;
        ny = in->touching ? (float)in->touch_y : g->y;
        bank_src = (nx - g->x) / (PLANE_V_MAX * dt_s);
    }

    /* 圆内夹取：贴边只限制位置，不反弹（反弹会让贴边操作很难受） */
    const float max_r = PLANE_FIELD_R - PLANE_HIT_R;
    float dx = nx - PLANE_CX;
    float dy = ny - PLANE_CY;
    const float r = sqrtf(dx * dx + dy * dy);
    if (r > max_r) {
        const float s = max_r / r;
        dx *= s;
        dy *= s;
        nx = PLANE_CX + dx;
        ny = PLANE_CY + dy;
    }

    g->vx = (nx - g->x) / dt_s;
    g->vy = (ny - g->y) / dt_s;
    g->x = nx;
    g->y = ny;

    /*
     * 压坡度：一阶低通（时间常数 120 ms）。
     * 直接用当帧位移算坡度时，死区边界附近 vx 会来回变号，翅膀就一抽一抽；
     * 而且贴边夹取会把 vx 清成 0、翅膀突然回正。所以这里用"倾斜意图"，
     * 并且平滑掉微小抖动。
     */
    bank_src = clampf(bank_src, -1.0f, 1.0f);
    const float bank_target = bank_src * PLANE_BANK_DEG;
    const float k = 1.0f - expf(-dt_s / PLANE_BANK_TAU_S);
    g->bank_deg += (bank_target - g->bank_deg) * k;
}

static void tick_run(plane_game_t *g, const plane_input_t *in, float dt_s)
{
    move_plane(g, in, dt_s);

    /* --- 生成 --- */
    if (active_count(g) < PLANE_OBS_MAX) {
        g->spawn_ms -= dt_s * 1000.0f;
        if (g->spawn_ms <= 0.0f) {
            g->spawn_ms += spawn_obstacle(g) ? spawn_interval_ms(g) : 60.0f;
        }
    } else {
        g->spawn_ms = 60.0f;
    }

    /* --- 移动 / 离场计分 --- */
    for (int i = 0; i < PLANE_OBS_MAX; i++) {
        plane_obstacle_t *o = &g->obs[i];
        if (!o->active) {
            continue;
        }
        o->x += o->vx * dt_s;
        o->y += o->vy * dt_s;

        const float dx = o->x - PLANE_CX;
        const float dy = o->y - PLANE_CY;
        const float d = sqrtf(dx * dx + dy * dy);
        if (d <= PLANE_FIELD_R) {
            o->in_field = true;
        }
        if (d > PLANE_EXIT_R) {
            if (o->in_field && o->y > PLANE_CY) {
                g->score++;
                if (g->score > g->best) {
                    g->best = g->score;
                }
            }
            o->active = false;
        }
    }

    /* --- 撞机：优先级高于障碍互撞（同帧都发生时判输） --- */
    const float hit_sum = PLANE_HIT_R;
    for (int i = 0; i < PLANE_OBS_MAX; i++) {
        plane_obstacle_t *o = &g->obs[i];
        if (!o->active) {
            continue;
        }
        const float dx = o->x - g->x;
        const float dy = o->y - g->y;
        const float rr = hit_sum + o->hit_r;
        if (dx * dx + dy * dy < rr * rr) {
            burst(g, o->x, o->y, KINDS[o->kind].color, 10);
            burst(g, g->x, g->y, 0xFFE08A, 6);
            o->active = false;
            if (g->score > g->best) {
                g->best = g->score;
            }
            g->state = PLANE_STATE_OVER;
            g->state_ms = 0;
            return;
        }
    }

    /* --- 障碍互撞：只查双方都已进场的组合，避免圆外"隔空对撞" --- */
    for (int i = 0; i < PLANE_OBS_MAX; i++) {
        plane_obstacle_t *a = &g->obs[i];
        if (!a->active || !a->in_field) {
            continue;
        }
        for (int j = i + 1; j < PLANE_OBS_MAX; j++) {
            plane_obstacle_t *b = &g->obs[j];
            if (!b->active || !b->in_field) {
                continue;
            }
            const float dx = a->x - b->x;
            const float dy = a->y - b->y;
            const float rr = a->hit_r + b->hit_r;
            if (dx * dx + dy * dy < rr * rr) {
                burst(g, (a->x + b->x) * 0.5f, (a->y + b->y) * 0.5f, KINDS[a->kind].color, 8);
                a->active = false;
                b->active = false;
                break;      /* a 已经没了，跳出去查下一个 i */
            }
        }
    }
}

/* -------------------------------------------------------------------------- */

void plane_game_tick(plane_game_t *g, const plane_input_t *in, float dt_s)
{
    if (dt_s < 0.001f) {
        dt_s = 0.001f;
    } else if (dt_s > 0.06f) {
        dt_s = 0.06f;   /* 被抢占太久就按 60 ms 积分，避免一帧穿屏 */
    }

    tick_particles(g, dt_s);

    switch (g->state) {
    case PLANE_STATE_CALIB:
        tick_calib(g, in, dt_s);
        break;
    case PLANE_STATE_READY:
        tick_ready(g, dt_s);
        break;
    case PLANE_STATE_RUN:
        tick_run(g, in, dt_s);
        break;
    case PLANE_STATE_OVER:
        tick_over(g, in, dt_s);
        break;
    default:
        break;
    }
}
