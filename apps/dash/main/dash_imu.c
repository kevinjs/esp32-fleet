/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * dash_imu：车载动力学感知层（阶段四 M1）
 *
 * 这一层存在的唯一理由，是让渲染层只看到"车辆系、重力已补偿"的物理量。
 * 传感器细节（谁家的 IMU、装在哪个角度、陀螺零偏多少、I2C 抽不抽烟）全在这里消化。
 *
 * 数据链路（200 Hz，任务 pin 在 core 0，不占 LVGL 那个核）：
 *   QMI8658 原始比力 f_D / 角速度 ω_D
 *     -> Mahony 四元数姿态（g_D = 世界"上"在设备系里的估计，带可信度加权）
 *     -> 运动加速度 a_D = f_D - g_D          （静止时严格为 0，与安装角度无关）
 *     -> 安装标定矩阵 M（车轴在设备系里的表达） -> a_V = M·a_D、yaw = M·ω_D
 *     -> ≤30 ms 一阶低通 + 软死区 -> 快照
 *
 * 为什么用 f_D - g_D 而不是直接旋转重力：静止时这个差严格为 0，任何安装角度
 * 都不会漏出常量偏置，刻度盘不会"停着就亮一格"。姿态误差在静止时被融合
 * 自己吃掉了，动态时才可能出现几度滞后 —— 那点泄漏远小于 UI 的 0.1 G 一格。
 *
 * 安装标定（一次，存 NVS）：
 *   车静止 -> 3 s 均值得到重力方向 u_D（设备系里的"上"）和陀螺零偏；
 *   车头方向按固定支架约定取 -Z_D（屏幕背面朝车头、屏幕朝驾驶员）；
 *   用施密特正交化把 u_D 和 -Z_D 变成一组车轴，得到 M。
 *   屏幕法线在水平面上的投影太短（<0.6，即屏幕几乎朝上/朝下）时拒绝标定 ——
 *   那种姿态下"车头 = -Z"这个约定解不出航向，标出来的横向是错的。
 *
 * 坐标系：X 车头向前、Y 车身向右、Z 向上；加速度 G，角速度 °/s；右转 yaw > 0。
 */
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "driver/i2c_master.h"

/* BSP 只用来拿 I2C 总线句柄（bsp_i2c_get_handle 内部会按需初始化） */
#include "bsp/esp-bsp.h"

/*
 * qmi8658.h 无条件 #define M_PI，与 IDF v6 (picolibc) 的 math.h 冲突，
 * 官方示例 04_Immersive_block 也用同样的办法绕开。
 */
#ifdef M_PI
#undef M_PI
#endif
#include "qmi8658.h"

#include "dash_imu.h"
#include "dash_log.h"

static const char *TAG = "dash.imu";

/* -------------------------------------------------------------------------- */
/*  参数                                                                       */
/* -------------------------------------------------------------------------- */

#define IMU_PERIOD_MS       5       /* 200 Hz；LVGL tick 是 60 Hz，取最近的样本 */
#define IMU_TASK_PRIO       5
#define IMU_TASK_STACK      4096
#define IMU_TASK_CORE       0

#define IMU_G               9.80665f
#define IMU_DEG2RAD         0.01745329252f
#define IMU_RAD2DEG         57.29577951f

/*
 * Mahony：Kp 是"误差 -> 角速度修正"的增益（1/s），时间常数约 1/Kp。
 * 取 1.5 而不是 plane/gmeter 互补滤波的等效 10 —— 这里加速度计不是用来量姿态的，
 * 它量的恰恰是我们**要输出**的动态加速度，所以宁可让姿态慢一点，也别把转弯时的
 * 0.3 G 当成"重力方向变了"吃掉。Ki 只用来吃掉残余零偏，限幅防止静止时被噪声喂大。
 *
 * 实车 1.0.0/0.1.11 跑下来 1.5 还是太快（τ≈0.67 s）：起步、超车这类**持续**
 * 纵向加速度 1~2 s 就被吸收干净，ax 先变小再反号，界面表现为"加速时 BRAKE 亮、
 * ACCEL 只闪一下"；转弯 3~5 s 里 ay 也被吃掉一半以上，外圈刻度只点一格。
 * 加速度计在物理上分不出"持续加速度"和"重力方向误差"，只能靠把修正放慢、
 * 让陀螺在这几秒里扛住姿态。改成 0.30（τ≈3.3 s）：起步 3~5 s 内轴仍保留
 * 一半以上真实加速度，静止时 3 s 收敛。别再调回 1.5 以上。
 */
#define FUSION_KP           0.30f
#define FUSION_KI           0.010f
/*
 * 零偏积分限幅（rad/s）：旧值 0.20 ≈ 11.5 dps，长弯里一旦风车要很久才退回去。
 * 实测 QMI8658 标定后一小时内的温漂残余约 1~2 dps，0.06 rad/s ≈ 3.4 dps 足够兜住。
 */
#define FUSION_INT_LIMIT    0.06f

/*
 * 姿态可信度门控。
 *
 * 0.1.15 行车日志复盘：真实路面（60~120 km/h）的 vib_lp 常态 0.08~0.20 G，加减速时
 * |f| 瞬时偏离 1G 也常超过 6%，旧门控（2%/6%、20/120 mG）在高速上几乎全程把 trust
 * 压成 0；而 trust=0 时连积分零偏补偿也被乘掉，姿态只剩未补偿陀螺在积分（温漂
 * 1~2 dps），十几分钟就能把倾角拉到几十度 —— 这才是"长途后单方向累积、停车才回零"。
 *
 * 新做法：
 *   - 先用 0.25 s 低通后的**比力向量** f_lp 做误差方向与模长判据，高频零均值路面振动
 *     在向量滤波里自然抵消，不再被当成"动态加速度"；
 *   - 振动门限放宽到 50/450 mG（高速 100~150 mG 仍保留 0.7~0.8 修正增益）；
 *   - 模长偏离门限 3%/10%（仍能识别 0.4 G 以上的持续冲击/大机动）。
 */
#define TRUST_MAG_FULL      0.030f  /* 3% 以内完全信 */
#define TRUST_MAG_ZERO      0.100f  /* 10% 以上完全不信 */
#define TRUST_VIB_FULL      0.050f  /* 振动底噪 50 mG 以内不扣分 */
#define TRUST_VIB_ZERO      0.450f  /* 450 mG 以上才完全不信 */
#define TRUST_GERR_TAU      0.150f  /* |f| 模长偏离的平滑时间常数（s） */
#define TRUST_GYRO_FAST     120.0f  /* dps，急打方向时降权 */
#define F_LP_TAU            0.250f  /* 比力向量低通时间常数（s）：滤掉路面高频振动 */

/*
 * 静止时在线学习竖直轴（绕重力）陀螺零偏。
 * 加速度计永远观测不到绕竖直轴的旋转，标定后的 wx 温漂（日志里 0.8~1.6 dps）会
 * 直接表现为"车停着 yaw 也一直有 0.8 dps"→ 路面常带一点单向弯。
 * 只有准静止且已连续可信（conv_s）时才更新，限幅 ±3 dps，τ=1.5 s。
 */
#define YAW_BIAS_TAU        1.5f
#define YAW_BIAS_LIMIT_DPS  3.0f
#define YAW_BIAS_STATIC_VIB 0.006f  /* G：只有停稳（发动机怠速/熄火）才低于它 */
#define YAW_BIAS_STATIC_GERR 0.020f
#define YAW_BIAS_STATIC_WMAX 3.0f   /* dps */
#define YAW_BIAS_STATIC_ERR 3.0f    /* deg */
#define YAW_BIAS_SETTLE_S   1.0f    /* 连续可信至少 1 s 才允许学 */

/*
 * 动态基线 mag_ref：标定姿态（固定在车上）下 |f| 按定义 = 1.000，但逐轴灵敏度差异
 * 让设备离开支架（桌面平放）时 |f| 变成 0.954 —— gerr 4.6% 把 trust 锁死在 0.35，
 * 同时 a = f - gd 留下 0.046 G 的常量残差（桌面 ACCEL 常亮）。用 mag_ref 跟踪当前
 * 姿态的静态 |f|：在支架上（f̂ 与标定 up 夹角 <15°）向 1.000 慢靠，不在支架上且
 * 静止时向当前 fn 慢靠；输出用 a = f - gd·mag_ref，桌面静止严格为 0。
 */
#define MAG_REF_TAU_MOUNT   3.0f    /* 在支架上 → 1.000 的时间常数（s） */
#define MAG_REF_TAU_POSE    3.0f    /* 离开支架静止时 → 当前 fn 的时间常数（s） */
#define MOUNT_POSE_COS      0.9659f /* cos(15°)：认为"还在支架上"的夹角上限 */
#define MOUNT_STATIC_WMAX   8.0f    /* dps：离开支架时只在这以下才更新 mag_ref */
#define MOUNT_STATIC_VIB    0.020f  /* G */

/*
 * 零偏积分门控（防风车/防假零偏）：
 *   旧版只要 trust>0.90 就积分，但 0.1~0.2 G 的温和横向加速度 |f| 只涨 0.5~2%，
 *   trust 仍为 1，长弯道里误差 e 会持续把"持续加速度"积进零偏，松弯后残留需要
 *   26 s 以上的慢极点才衰减 —— 高速连续弯道就是"误差累积"的来源之一。
 *   现在额外要求误差角小于 INT_LEARN_ERR_DEG 才积分（机动起始/结束的大 e 段不积）；
 *   若误差角长时间（INT_PERSIST_S）都降不下来，那只能是零偏，再解锁继续学。
 *     - 静止残余零偏：平衡误差 = b/(Kp·trust)，b≈2 dps、trust≈1 时约 6.7°，
 *       25 s 后解锁，之后正常收敛到 0；
 *     - 温和长弯道：e 起跳 ~8° 时不积分，衰减到阈值以下后才积，且尾巴在出弯
 *       （e 反号）时对称抵消。
 */
#define INT_LEARN_TRUST     0.50f
#define INT_LEARN_ERR_DEG   6.0f
#define INT_PERSIST_S       25.0f

/*
 * 安装偏航自动估计（只估计+打日志，0.1.14 不改输出）：
 *   标定把"车头"取成 -Z_D 的水平投影（默认屏幕背面正对车头）；支架转向驾驶员
 *   后会偏 ψ 角。过弯时横向加速度指向弯心（右转 yaw>0、向右为正），把水平加速度
 *   乘 sign(yaw) 累加，其方向就是真实"右轴"。
 */
#define TRIM_TRUST_MIN      0.20f   /* 只要融合还认可这部分加速度就采样 */
#define TRIM_YAW_MIN        4.0f    /* dps：至少带点转向 */
#define TRIM_AH_MIN         0.05f   /* G：太小的横向载荷没意义 */
#define TRIM_AH_MAX         0.60f   /* G：太大（急弯/打滑）可能被融合吸掉一部分 */
#define TRIM_VIB_MAX        0.050f  /* G：抖得太厉害不采 */
#define TRIM_WSUM_MIN       30.0    /* Σ|a_h| 权重（≈1 s 的 0.15 G 转弯）后才出角度 */

/* 输出：感知层只做 ≤30 ms 去噪（9.2 的 100 ms 留给标签/日志，不参与动画） */
#define OUT_TAU             0.030f
#define OUT_DEADZONE        0.015f  /* G：软死区，G 球 1px≈0.021G，肉眼不可见 */
#define YAW_DEADZONE        0.60f   /* °/s */
/* 行车日志落盘周期：5 Hz，2.5 MB 环形区约可存 3 小时（见 dash_log.h） */
#define LOG_PERIOD_MS       200

/* 静止标定 */
/*
 * 按下到开始采样之间的缓冲。1.2 s 是给"人"留的：站着按完 BOOT 还要把设备
 * 摆成安装姿态/收回手，300 ms 根本来不及，那 3 s 采样等于白采。
 * 顺便也让按压本身的抖动衰减掉。
 */
#define CALIB_SETTLE_MS     1200
#define CALIB_SAMPLE_N      600     /* 3 s @ 200 Hz */
#define CALIB_MAG_TOL       0.060f  /* |f| 偏离 1G 超过 6% 认为车在动 */
#define CALIB_GYRO_STD_TOL  1.50f   /* dps，三轴标准差上限 */
#define CALIB_FWD_MIN       0.60f   /* 屏幕法线水平投影长度下限 */

/* 收敛判据 */
#define CONV_TRUST_MIN      0.50f   /* trust 达到这个值 = 这一帧的加速度可用于修姿态 */
#define CONV_TIME_S         0.50f   /* 仅日志参考：连续可信多久算"收敛"（已不参与质量分级） */
/*
 * 质量分级去抖（只影响顶栏那个字，不影响融合权重）。
 *
 * trust 是"这一帧的加速度能不能用来修姿态"，本来就是逐帧的：手一碰设备、路上
 * 一个坑，gerr/vib 立刻越限，trust 掉到 0。早先直接用 conv_s < 0.5s 判 DEGRADED，
 * 而 conv_s 是**单个样本不可信就清零**、恢复又要 0.5 s，于是一次 1 s 的轻晃
 * 等于 1.7 s 不可信，顶栏就闪一下 —— 实测标定完站着挪一下手就闪。
 *
 * 现在只看"距离上一次可信的加速度修正过去多久"：4 s 内有过一次就认为正常。
 * 这样手抖、过减速带、短暂晃设备都不会变字；而没标定、装错方向、传感器读坏
 * （重力对不上→trust 一直低）会让这项一直超时，仍然会报 DEGRADED。
 */
#define QUALITY_STALE_US      4000000   /* 4 s 没有一次可信修正 -> DEGRADED */
#define QUALITY_GOOD_DWELL_US  800000   /* 恢复要连续可信 0.8 s 才翻回 IMU OK */
/* 顶栏判"这一帧算不算修正过"的门槛比融合低：残余 4% 的逐轴差异不该让字变灰 */
#define QUALITY_TRUST_MIN      0.25f
/*
 * 播种用几帧均值。绝不能用第一帧：传感器使能后的头几帧还没准备好，
 * 拿它播种会把初始姿态播偏几十度，然后要 2~3 秒才收敛回来 ——
 * 屏幕上就是"开机时 G 球自己甩一下"（实测 0.27 G）。
 * 8 帧 = 40 ms，代价可以忽略。
 */
#define FUSION_SEED_N       8

/* -------------------------------------------------------------------------- */
/*  NVS 里的安装标定                                                            */
/* -------------------------------------------------------------------------- */

#define CAL_NVS_NAMESPACE   "dash_imu"
#define CAL_NVS_KEY         "mount"
#define CAL_MAGIC           0x44494D55u  /* "DIMU" */
/*
 * v1：横向轴用了 up x fwd（算出的是"左"），ay 符号是反的。
 * v2：改成 fwd x up。旧标定直接作废，重新短按一次即可。
 * v3：加加速度计标度修正 acc_gain —— 实测竖直放置时 |f|≈1.043、平放 1.003，
 *     不补这一项竖直静置的 trust 就卡在信任斜坡中段，一有手抖就 DEGRADED。
 * v4：acc_gain 由"逐轴、把误差全记在主导轴"改成**统一标度**。逐轴版在 49° 倾斜
 *     标定时把 4% 误差全记到 Z（0.933），平放时 |f| 被压到 0.935、trust 恒 0、
 *     融合停止修正、姿态漂到 28°。统一标度最多只摊到真实逐轴差异（约 4%），
 *     且只改模长不改方向。结构语义变了，v3 的标定必须重做。
 */
#define CAL_VERSION         4u

typedef struct {
    uint32_t magic;
    uint32_t version;
    /* 行 = 车辆轴在设备系里的表达：row0 车头、row1 车身右、row2 向上 */
    float mount[9];
    float gyro_bias[3];      /* dps */
    /* v4 起三个元素都是同一个统一标度系数（保留数组只为结构布局不变），
     * 标定姿态下把 |f| 归一到 1.000 G */
    float acc_gain[3];
    float screen_tilt_deg;   /* 屏幕相对竖直的倾角，只用于日志 */
} cal_blob_t;

/* -------------------------------------------------------------------------- */
/*  状态                                                                       */
/* -------------------------------------------------------------------------- */

static const uint8_t s_addr_candidates[] = {0x6B, 0x6A};

static qmi8658_dev_t s_dev;
static uint8_t s_addr_used = 0;
static bool s_started = false;

/* 采样任务写、其它任务读的一份快照（同 plane_imu.c 的单写单读） */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static dash_imu_frame_t s_snap;
static bool s_snap_valid = false;

static volatile bool s_calib_req = false;
static volatile dash_imu_calib_t s_calib_state = DASH_IMU_CALIB_IDLE;
static volatile dash_imu_fail_t s_calib_fail = DASH_IMU_FAIL_NONE;
static bool s_mount_ready = false;
/* 标定失败后 5 s 自动收回状态，免得顶栏永远挂着 "CAL FAILED" */
#define CALIB_FAIL_HOLD_US  (5 * 1000 * 1000)
static int64_t s_calib_fail_us = 0;

/* 以下几组只被采样任务访问 */
static cal_blob_t s_cal;
static bool s_cal_loaded = false;

static struct {
    float mount[9];      /* 行优先：行 = 车辆轴在设备系里的表达 */
    bool ready;
} s_mount;

static struct {
    float q[4];          /* 设备系 -> 世界系 */
    float err_int[3];
    bool seeded;
    float conv_s;
    float err_deg;       /* |f̂ x ĝ| 对应的姿态误差角，只为日志/自检 */
    float err_persist_s; /* err 持续超过 INT_LEARN_ERR_DEG 的时长（s） */
    float yaw_bias_dps;  /* 静止学到的竖直轴陀螺零偏（dps，等价 raw_yaw） */
    float seed[3];       /* 播种用的比力累加 */
    int seed_n;
} s_att;

static struct {
    bool init;
    float ax, ay, az, yaw;
    float norm_lp;
    float vib_lp;
    float gerr_lp;       /* 平滑后的 |f|/mag_ref 偏离 */
    float f_lp[3];       /* 低通后的比力向量（设备系，G）：滤掉高频振动 */
    float mag_ref;       /* 当前姿态下的静态 |f| 基线（支架上 = 1.000） */
    bool in_mount_pose;  /* f̂ 与标定 up 夹角 < 15° */
} s_out;

static struct {
    double m_x, m_y;     /* Σ sign(yaw)·a_h */
    double wsum;         /* Σ |a_h| */
    uint32_t n;
    float psi_deg;       /* 标定车头相对真实车头向左偏的角度 */
} s_trim;

/* -------------------------------------------------------------------------- */
/*  四元数 / 向量小工具                                                        */
/* -------------------------------------------------------------------------- */

static void quat_mul(const float a[4], const float b[4], float out[4])
{
    const float w = a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3];
    const float x = a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2];
    const float y = a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1];
    const float z = a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0];
    out[0] = w;
    out[1] = x;
    out[2] = y;
    out[3] = z;
}

static void quat_normalize(float q[4])
{
    const float n = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n < 1e-6f) {
        q[0] = 1.0f;
        q[1] = q[2] = q[3] = 0.0f;
        return;
    }
    const float inv = 1.0f / n;
    for (int i = 0; i < 4; i++) {
        q[i] *= inv;
    }
}

/** @brief 四元数 -> 旋转矩阵（机体系 -> 世界系，v_W = R·v_D） */
static void quat_to_matrix(const float q[4], float m[3][3])
{
    const float w = q[0], x = q[1], y = q[2], z = q[3];
    m[0][0] = 1.0f - 2.0f * (y * y + z * z);
    m[0][1] = 2.0f * (x * y - w * z);
    m[0][2] = 2.0f * (x * z + w * y);
    m[1][0] = 2.0f * (x * y + w * z);
    m[1][1] = 1.0f - 2.0f * (x * x + z * z);
    m[1][2] = 2.0f * (y * z - w * x);
    m[2][0] = 2.0f * (x * z - w * y);
    m[2][1] = 2.0f * (y * z + w * x);
    m[2][2] = 1.0f - 2.0f * (x * x + y * y);
}

/** @brief 把单位向量 from 转到 to 的最短弧四元数（航向不定，只保证"上"对齐） */
static void quat_from_two_vectors(const float from[3], const float to[3], float out[4])
{
    const float d = from[0] * to[0] + from[1] * to[1] + from[2] * to[2];
    if (d > 0.99999f) {
        out[0] = 1.0f;
        out[1] = out[2] = out[3] = 0.0f;
        return;
    }
    if (d < -0.99999f) {
        /* 反向：随便取一条与 from 不平行的轴，绕它转 180° */
        float ref[3] = {1.0f, 0.0f, 0.0f};
        if (fabsf(from[0]) > 0.9f) {
            ref[0] = 0.0f;
            ref[1] = 1.0f;
        }
        float axis[3] = {
            ref[1] * from[2] - ref[2] * from[1],
            ref[2] * from[0] - ref[0] * from[2],
            ref[0] * from[1] - ref[1] * from[0],
        };
        const float n = sqrtf(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
        if (n < 1e-6f) {
            out[0] = 1.0f;
            out[1] = out[2] = out[3] = 0.0f;
            return;
        }
        out[0] = 0.0f;
        out[1] = axis[0] / n;
        out[2] = axis[1] / n;
        out[3] = axis[2] / n;
        return;
    }
    out[0] = 1.0f + d;
    out[1] = from[1] * to[2] - from[2] * to[1];
    out[2] = from[2] * to[0] - from[0] * to[2];
    out[3] = from[0] * to[1] - from[1] * to[0];
    quat_normalize(out);
}

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/** @brief 软死区：连续、不产生阶跃，只把小信号压到 0 */
static float soft_deadzone(float v, float dz)
{
    if (v > dz) {
        return v - dz;
    }
    if (v < -dz) {
        return v + dz;
    }
    return 0.0f;
}

/** @brief 四舍五入并饱和到 int16（写行车日志用） */
static int16_t clamp_i16(float v)
{
    if (v > 32767.0f) {
        return 32767;
    }
    if (v < -32768.0f) {
        return -32768;
    }
    return (int16_t)lroundf(v);
}

/** @brief 可信度线性斜坡：<=lo 返回 1，>=hi 返回 0 */
static float ramp_down(float v, float lo, float hi)
{
    if (v <= lo) {
        return 1.0f;
    }
    if (v >= hi) {
        return 0.0f;
    }
    return 1.0f - (v - lo) / (hi - lo);
}

/* -------------------------------------------------------------------------- */
/*  姿态融合                                                                    */
/* -------------------------------------------------------------------------- */

/**
 * @brief Mahony 更新一步。
 *
 * @param f       设备系比力（G），静止时就是"上"
 * @param w_dps   设备系角速度（°/s，已扣零偏）
 * @param dt      秒
 * @param gd_out  输出：世界"上"在设备系里的估计（单位向量）
 * @param trust   输出：本次加速度计修正的可信度 0..1
 */
static void fusion_update(const float f[3], const float w_dps[3], float dt,
                          float gd_out[3], float *trust)
{
    const float fn = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    if (fn < 1e-3f) {
        gd_out[0] = 0.0f;
        gd_out[1] = 0.0f;
        gd_out[2] = 1.0f;
        *trust = 0.0f;
        return;
    }

    /* 振动/冲击检测：|f| 相对它自己的慢均值抖得多厉害（保留原始信号，进日志/门控） */
    if (!s_out.init) {
        s_out.norm_lp = fn;
        s_out.vib_lp = 0.0f;
        s_out.gerr_lp = 0.0f;
        s_out.mag_ref = 1.0f;   /* 真正的初值在播种完成时用均值模长给出 */
        s_out.f_lp[0] = f[0];
        s_out.f_lp[1] = f[1];
        s_out.f_lp[2] = f[2];
    }
    const float ka = clampf(dt / 0.050f, 0.0f, 1.0f);
    s_out.norm_lp += (fn - s_out.norm_lp) * ka;
    s_out.vib_lp += (fabsf(fn - s_out.norm_lp) - s_out.vib_lp) * ka;

    /* 比力向量低通：方向与模长判据都用它，高频零均值振动被抵消 */
    const float kf = clampf(dt / F_LP_TAU, 0.0f, 1.0f);
    for (int k = 0; k < 3; k++) {
        s_out.f_lp[k] += (f[k] - s_out.f_lp[k]) * kf;
    }
    const float flpn = sqrtf(s_out.f_lp[0] * s_out.f_lp[0] +
                             s_out.f_lp[1] * s_out.f_lp[1] +
                             s_out.f_lp[2] * s_out.f_lp[2]);
    if (flpn < 1e-3f) {
        gd_out[0] = 0.0f;
        gd_out[1] = 0.0f;
        gd_out[2] = 1.0f;
        *trust = 0.0f;
        return;
    }
    const float fh[3] = {s_out.f_lp[0] / flpn, s_out.f_lp[1] / flpn, s_out.f_lp[2] / flpn};

    const float wmag = sqrtf(w_dps[0] * w_dps[0] + w_dps[1] * w_dps[1] +
                             w_dps[2] * w_dps[2]);

    /*
     * 动态基线 mag_ref：在支架上（实测"上"和标定时一致）静态 |f| 按定义 = 1.000；
     * 离开支架（桌面平放等）逐轴灵敏度差异会让 |f| 差几 %，静止时跟踪当前 fn。
     * 静止门控避免行驶中的持续加速度把基线抬高。
     */
    bool in_mount = false;
    if (s_mount.ready) {
        const float dot = fh[0] * s_mount.mount[6] + fh[1] * s_mount.mount[7] +
                          fh[2] * s_mount.mount[8];
        in_mount = (dot >= MOUNT_POSE_COS);
    }
    s_out.in_mount_pose = in_mount;
    if (in_mount) {
        const float kr = clampf(dt / MAG_REF_TAU_MOUNT, 0.0f, 1.0f);
        s_out.mag_ref += (1.0f - s_out.mag_ref) * kr;
    } else if (wmag < MOUNT_STATIC_WMAX && s_out.vib_lp < MOUNT_STATIC_VIB) {
        const float kr = clampf(dt / MAG_REF_TAU_POSE, 0.0f, 1.0f);
        s_out.mag_ref += (fn - s_out.mag_ref) * kr;
    }
    s_out.mag_ref = clampf(s_out.mag_ref, 0.90f, 1.10f);

    const float gerr = fabsf(flpn / s_out.mag_ref - 1.0f);   /* 低通向量模长偏离 = 持续加速度/冲击 */
    s_out.gerr_lp += (gerr - s_out.gerr_lp) * clampf(dt / TRUST_GERR_TAU, 0.0f, 1.0f);

    float trust_now = ramp_down(s_out.gerr_lp, TRUST_MAG_FULL, TRUST_MAG_ZERO);
    trust_now *= ramp_down(s_out.vib_lp, TRUST_VIB_FULL, TRUST_VIB_ZERO);
    trust_now *= ramp_down(wmag, TRUST_GYRO_FAST, TRUST_GYRO_FAST * 2.0f);
    *trust = trust_now;

    if (!s_att.seeded) {
        /*
         * 用 FUSION_SEED_N 帧均值播种"上"（航向任意，我们只用到"上"）。
         * 单帧 |f| 明显不是 1G 就跳过 —— 多半是刚使能时的垃圾数据或在动。
         * 播种前 gd 直接取实测 f̂，于是 a = f - ĝ ≈ 0，屏幕上是安静的。
         */
        if (s_att.seed_n == 0) {
            s_att.seed[0] = s_att.seed[1] = s_att.seed[2] = 0.0f;
        }
        if (fn > 0.70f && fn < 1.30f) {
            s_att.seed[0] += f[0];
            s_att.seed[1] += f[1];
            s_att.seed[2] += f[2];
            s_att.seed_n++;
        }

        if (s_att.seed_n < FUSION_SEED_N) {
            *trust = 0.0f;                   /* 播种期间不修正、不算收敛 */
            gd_out[0] = fh[0];
            gd_out[1] = fh[1];
            gd_out[2] = fh[2];
            return;
        }

        const float sn = sqrtf(s_att.seed[0] * s_att.seed[0] +
                               s_att.seed[1] * s_att.seed[1] +
                               s_att.seed[2] * s_att.seed[2]);
        const float sm[3] = {
            s_att.seed[0] / sn,
            s_att.seed[1] / sn,
            s_att.seed[2] / sn,
        };
        const float up[3] = {0.0f, 0.0f, 1.0f};
        quat_from_two_vectors(sm, up, s_att.q);
        s_att.err_int[0] = s_att.err_int[1] = s_att.err_int[2] = 0.0f;
        s_att.err_persist_s = 0.0f;
        s_att.seeded = true;
        s_att.conv_s = 0.0f;
        s_att.err_deg = 0.0f;
        /* 播种均值向量的模长 = 当前姿态的静态 |f|：桌面开机直接得 0.954，不用等收敛 */
        s_out.mag_ref = clampf(sn / (float)s_att.seed_n, 0.90f, 1.10f);
        gd_out[0] = sm[0];
        gd_out[1] = sm[1];
        gd_out[2] = sm[2];
        return;
    }

    /* 估计的"上"在设备系里 = R_WD 的第三行 */
    float r[3][3];
    quat_to_matrix(s_att.q, r);
    float gd[3] = {r[2][0], r[2][1], r[2][2]};
    gd_out[0] = gd[0];
    gd_out[1] = gd[1];
    gd_out[2] = gd[2];

    /*
     * 误差 = 实测"上" x 估计"上"（标准 Mahony：e = a x v）。
     *
     * 方向是这样定的：机体按 ω 转 dt 后，世界"上"在机体系里的表达
     * g_D 会反过来转 -ω·dt，所以要让 g_D 从 ĝ 转向 f̂，就要求
     * ω ∝ f̂ x ĝ（叉积方向恰好是"把 ĝ 拧向 f̂"的转轴）。反过来写
     * （ĝ x f̂）就是正反馈，姿态会被自己推到 180° 翻过来，别改。
     */
    const float e[3] = {
        fh[1] * gd[2] - fh[2] * gd[1],
        fh[2] * gd[0] - fh[0] * gd[2],
        fh[0] * gd[1] - fh[1] * gd[0],
    };
    /* |e| = sin(夹角)：静止时应该 <1°，一路涨到 180° 就是符号/积分出了问题 */
    s_att.err_deg = asinf(clampf(sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]),
                                 -1.0f, 1.0f)) * IMU_RAD2DEG;

    float w[3] = {
        w_dps[0] * IMU_DEG2RAD,
        w_dps[1] * IMU_DEG2RAD,
        w_dps[2] * IMU_DEG2RAD,
    };
    /*
     * 静止时在线学习竖直轴陀螺零偏：加速度计观测不到绕重力轴的旋转，
     * 标定后的 wx 温漂会一直表现为"车停着 yaw 也有 0.8 dps"。只在停稳、
     * 已连续可信且 err 很小时慢跟踪，避免把过弯角速度当成零偏。
     */
    const float raw_yaw_dps = -(gd[0] * w_dps[0] + gd[1] * w_dps[1] + gd[2] * w_dps[2]);
    if (trust_now > INT_LEARN_TRUST && s_att.conv_s > YAW_BIAS_SETTLE_S &&
        s_out.vib_lp < YAW_BIAS_STATIC_VIB && s_out.gerr_lp < YAW_BIAS_STATIC_GERR &&
        wmag < YAW_BIAS_STATIC_WMAX && s_att.err_deg < YAW_BIAS_STATIC_ERR) {
        const float ky = clampf(dt / YAW_BIAS_TAU, 0.0f, 1.0f);
        s_att.yaw_bias_dps += (raw_yaw_dps - s_att.yaw_bias_dps) * ky;
        s_att.yaw_bias_dps = clampf(s_att.yaw_bias_dps, -YAW_BIAS_LIMIT_DPS, YAW_BIAS_LIMIT_DPS);
    }
    const float yaw_bias_rad = s_att.yaw_bias_dps * IMU_DEG2RAD;
    /*
     * 零偏学习门控：误差小且 trust 够才积分；误差大且持续超过 INT_PERSIST_S
     * 说明是残余零偏而不是一次机动，解锁继续学（见常量处说明）。
     */
    if (trust_now > INT_LEARN_TRUST && s_att.err_deg >= INT_LEARN_ERR_DEG) {
        s_att.err_persist_s += dt;
    } else {
        s_att.err_persist_s = 0.0f;
    }
    const bool int_learn = (trust_now > INT_LEARN_TRUST) &&
                           (s_att.err_deg < INT_LEARN_ERR_DEG ||
                            s_att.err_persist_s > INT_PERSIST_S);
    for (int i = 0; i < 3; i++) {
        /*
         * 零偏积分永远生效：它估计的是陀螺自身的零偏，和这一帧加速度计可不可信
         * 无关。旧版把它也乘 trust，结果高速振动 trust=0 时姿态彻底失去零偏补偿，
         * 只剩温漂陀螺裸积分 —— 行车日志里倾角每几分钟转几十度就是这么来的。
         */
        w[i] += s_att.err_int[i] + yaw_bias_rad * gd[i] + trust_now * FUSION_KP * e[i];
        if (int_learn) {
            s_att.err_int[i] = clampf(s_att.err_int[i] + FUSION_KI * e[i] * dt,
                                      -FUSION_INT_LIMIT, FUSION_INT_LIMIT);
        }
    }

    /* 姿态积分：q <- q ⊗ Δq(机体轴 w·dt) */
    const float wnorm = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    const float ang = wnorm * dt;
    if (ang > 1e-6f) {
        const float s = sinf(ang * 0.5f) / wnorm;
        const float dq[4] = {cosf(ang * 0.5f), w[0] * s, w[1] * s, w[2] * s};
        quat_mul(s_att.q, dq, s_att.q);
        quat_normalize(s_att.q);
    }

    /* 收敛计时：仅用于质量分级 */
    if (trust_now >= CONV_TRUST_MIN) {
        s_att.conv_s += dt;
    } else {
        s_att.conv_s = 0.0f;
    }
}

/* -------------------------------------------------------------------------- */
/*  安装标定                                                                    */
/* -------------------------------------------------------------------------- */

static bool mount_matrix_sane(const float m[9])
{
    for (int i = 0; i < 3; i++) {
        const float n = sqrtf(m[i * 3 + 0] * m[i * 3 + 0] + m[i * 3 + 1] * m[i * 3 + 1] +
                              m[i * 3 + 2] * m[i * 3 + 2]);
        if (fabsf(n - 1.0f) > 0.05f) {
            return false;
        }
    }
    for (int i = 0; i < 3; i++) {
        for (int j = i + 1; j < 3; j++) {
            const float d = m[i * 3 + 0] * m[j * 3 + 0] + m[i * 3 + 1] * m[j * 3 + 1] +
                            m[i * 3 + 2] * m[j * 3 + 2];
            if (fabsf(d) > 0.05f) {
                return false;
            }
        }
    }
    return true;
}

static void calib_load(void)
{
    s_cal_loaded = false;
    s_mount.ready = false;
    /* 未标定时也必须让比力原样通过，所以增益先置 1 */
    s_cal.acc_gain[0] = 1.0f;
    s_cal.acc_gain[1] = 1.0f;
    s_cal.acc_gain[2] = 1.0f;

    nvs_handle_t h;
    if (nvs_open(CAL_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "no mount calibration in NVS (short-press BOOT to calibrate)");
        return;
    }
    cal_blob_t blob;
    size_t len = sizeof(blob);
    const esp_err_t err = nvs_get_blob(h, CAL_NVS_KEY, &blob, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(blob)) {
        ESP_LOGW(TAG, "mount calibration missing/short (%s)", esp_err_to_name(err));
        return;
    }
    if (blob.magic != CAL_MAGIC || blob.version != CAL_VERSION) {
        ESP_LOGW(TAG, "mount calibration magic/version mismatch, ignored");
        return;
    }
    if (!mount_matrix_sane(blob.mount)) {
        ESP_LOGW(TAG, "mount calibration is not orthonormal, ignored");
        return;
    }

    memcpy(&s_cal, &blob, sizeof(blob));
    memcpy(s_mount.mount, blob.mount, sizeof(blob.mount));
    s_mount.ready = true;
    s_cal_loaded = true;
    s_mount_ready = true;

    ESP_LOGI(TAG, "mount calibration loaded: screen_tilt=%.1f deg, gyro bias=[%.2f %.2f %.2f] dps, "
                  "acc_gain=[%.3f %.3f %.3f]",
             blob.screen_tilt_deg, blob.gyro_bias[0], blob.gyro_bias[1], blob.gyro_bias[2],
             blob.acc_gain[0], blob.acc_gain[1], blob.acc_gain[2]);
}

static bool calib_save(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(CAL_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return false;
    }
    err = nvs_set_blob(h, CAL_NVS_KEY, &s_cal, sizeof(s_cal));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs save failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

/**
 * @brief 采 3 s 静止样本，算陀螺零偏 + 安装矩阵。
 *
 * 车轴约定（固定支架，屏幕朝驾驶员）：
 *   上   = 实测重力方向（施密特正交化的基准）
 *   车头 = 屏幕法线取反（-Z_D）在水平面上的投影
 *   车右 = 上 x 车头
 * 屏幕几乎朝上/朝下时 -Z_D 的投影退化，拒绝标定。
 */
static void run_calib(void)
{
    s_calib_state = DASH_IMU_CALIB_RUNNING;
    s_calib_fail = DASH_IMU_FAIL_NONE;
    ESP_LOGW(TAG, "mount calibration: keep the car still (%.1f s) ...",
             (CALIB_SETTLE_MS + CALIB_SAMPLE_N * IMU_PERIOD_MS) / 1000.0f);

    vTaskDelay(pdMS_TO_TICKS(CALIB_SETTLE_MS));

    float sum_f[3] = {0};
    float sum_w[3] = {0};
    float sum_w2[3] = {0};
    int n = 0;

    for (int i = 0; i < CALIB_SAMPLE_N; i++) {
        qmi8658_data_t d = {0};
        if (qmi8658_read_sensor_data(&s_dev, &d) == ESP_OK) {
            const float f[3] = {d.accelX / IMU_G, d.accelY / IMU_G, d.accelZ / IMU_G};
            for (int k = 0; k < 3; k++) {
                sum_f[k] += f[k];
            }
            const float w[3] = {d.gyroX, d.gyroY, d.gyroZ};
            for (int k = 0; k < 3; k++) {
                sum_w[k] += w[k];
                sum_w2[k] += w[k] * w[k];
            }
            n++;
        }
        vTaskDelay(pdMS_TO_TICKS(IMU_PERIOD_MS));
    }

    if (n < CALIB_SAMPLE_N / 2) {
        ESP_LOGE(TAG, "calibration failed: only %d/%d samples", n, CALIB_SAMPLE_N);
        s_calib_fail = DASH_IMU_FAIL_SENSOR;
        s_calib_state = DASH_IMU_CALIB_FAILED;
        return;
    }

    float fm[3];
    for (int k = 0; k < 3; k++) {
        fm[k] = sum_f[k] / (float)n;
    }
    const float fmag = sqrtf(fm[0] * fm[0] + fm[1] * fm[1] + fm[2] * fm[2]);
    if (fabsf(fmag - 1.0f) > CALIB_MAG_TOL) {
        ESP_LOGE(TAG, "calibration failed: |f|=%.3f G (device was moving)", fmag);
        s_calib_fail = DASH_IMU_FAIL_MOVING;
        s_calib_state = DASH_IMU_CALIB_FAILED;
        return;
    }

    float gm[3];
    float wstd_max = 0.0f;
    for (int k = 0; k < 3; k++) {
        gm[k] = sum_w[k] / (float)n;
        const float var = sum_w2[k] / (float)n - gm[k] * gm[k];
        const float sd = sqrtf(var > 0.0f ? var : 0.0f);
        if (sd > wstd_max) {
            wstd_max = sd;
        }
    }
    if (wstd_max > CALIB_GYRO_STD_TOL) {
        ESP_LOGE(TAG, "calibration failed: gyro std %.2f dps (device was moving)", wstd_max);
        s_calib_fail = DASH_IMU_FAIL_MOVING;
        s_calib_state = DASH_IMU_CALIB_FAILED;
        return;
    }

    /* 1) 上 */
    float up[3] = {fm[0] / fmag, fm[1] / fmag, fm[2] / fmag};

    /* 2) 车头 = -Z_D 去掉"上"分量后的水平投影 */
    float fwd[3] = {0.0f, 0.0f, -1.0f};
    const float proj = fwd[0] * up[0] + fwd[1] * up[1] + fwd[2] * up[2];
    for (int k = 0; k < 3; k++) {
        fwd[k] -= proj * up[k];
    }
    const float flen = sqrtf(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
    if (flen < CALIB_FWD_MIN) {
        ESP_LOGE(TAG, "calibration failed: screen faces up/down (proj=%.2f), "
                      "mount it facing the driver first", flen);
        s_calib_fail = DASH_IMU_FAIL_FLAT;
        s_calib_state = DASH_IMU_CALIB_FAILED;
        return;
    }
    for (int k = 0; k < 3; k++) {
        fwd[k] /= flen;
    }

    /*
     * 3) 车右 = 车头 x 上
     *
     * 注意这里必须是 fwd x up，不是 up x fwd —— 后者算出的是"左"。
     * 原因：X 前、Y 右、Z 上 这组轴是**左手系**（右手系的标准写法是
     * X 前、Y 左、Z 上，即 ISO 8855）。用 up x fwd 会让整份安装矩阵变成
     * 反射，纵/垂两轴仍然正确、只有横向取反 —— 表现就是"左转时路面向右弯、
     * 右转时向左弯"，而前后加速和上颠完全正常。0.1.8 初版就踩了这个坑。
     */
    const float right[3] = {
        fwd[1] * up[2] - fwd[2] * up[1],
        fwd[2] * up[0] - fwd[0] * up[2],
        fwd[0] * up[1] - fwd[1] * up[0],
    };

    /*
     * 4) 加速度计标度修正：静止时 |f| 必须是 1.000 G。
     *
     * 实测这颗 QMI8658：竖直放置（重力落在 X 上）读 1.043 G，平放（重力落在 Z 上）
     * 读 1.003 G。不补这一项，竖直静置的 gerr 就常年 4%，trust 卡在信任斜坡中段，
     * 一有手抖就掉到阈值以下 —— 顶栏忽明忽暗。
     *
     * 这里用**统一标度**（三轴同一个系数 = 1/|f|），不用逐轴修正。教训：早先按
     * "把误差全记在与重力最对齐的那根轴"做，结果标定姿态一换就翻车 —— 49° 倾斜时
     * 重力主要落在 Z，4% 的误差被全记到 Z（gain_Z=0.933），平放时 |f| 被压到 0.935，
     * gerr 6.5% 直接打满信任斜坡，trust 恒 0、融合停止修正、姿态自己漂到 28°。
     * 统一标度最多把误差摊到"真实逐轴差异"那么多（这里约 4%），任何姿态都不会
     * 出现 6% 以上的失配；而且统一标度只改模长、不改重力方向，姿态角不受影响。
     */
    const float acc_gain = clampf(1.0f / fmag, 0.85f, 1.15f);

    cal_blob_t blob;
    memset(&blob, 0, sizeof(blob));
    blob.magic = CAL_MAGIC;
    blob.version = CAL_VERSION;
    for (int k = 0; k < 3; k++) {
        blob.mount[0 * 3 + k] = fwd[k];
        blob.mount[1 * 3 + k] = right[k];
        blob.mount[2 * 3 + k] = up[k];
        blob.gyro_bias[k] = gm[k];
        blob.acc_gain[k] = acc_gain;
    }
    blob.screen_tilt_deg = acosf(clampf(flen, -1.0f, 1.0f)) * IMU_RAD2DEG;

    if (!mount_matrix_sane(blob.mount)) {
        ESP_LOGE(TAG, "calibration failed: matrix not orthonormal");
        s_calib_fail = DASH_IMU_FAIL_SENSOR;
        s_calib_state = DASH_IMU_CALIB_FAILED;
        return;
    }

    memcpy(&s_cal, &blob, sizeof(blob));
    memcpy(s_mount.mount, blob.mount, sizeof(blob.mount));
    s_mount.ready = true;
    s_mount_ready = true;
    /* 存不进去也照样用（本次上电有效），只是掉电就回到"未标定" */
    s_cal_loaded = true;
    const bool saved = calib_save();

    /* 换了安装基准：姿态用新的重力重新对齐，输出滤波器清零，偏航/零偏估计作废 */
    s_att.seeded = false;
    s_att.seed_n = 0;
    s_att.conv_s = 0.0f;
    s_att.err_persist_s = 0.0f;
    s_att.err_int[0] = s_att.err_int[1] = s_att.err_int[2] = 0.0f;
    s_att.yaw_bias_dps = 0.0f;
    s_out.init = false;
    s_out.ax = s_out.ay = s_out.az = s_out.yaw = 0.0f;
    memset(&s_trim, 0, sizeof(s_trim));

    s_calib_state = DASH_IMU_CALIB_DONE;
    ESP_LOGW(TAG, "mount calibration %s: |f|=%.3f, gyro_std=%.2f, screen_tilt=%.1f deg, "
                  "fwd_D=[%.2f %.2f %.2f] up_D=[%.2f %.2f %.2f], gyro_bias=[%.2f %.2f %.2f] dps, "
                  "acc_gain=%.3f (统一标度)",
             saved ? "OK" : "OK (NVS SAVE FAILED, lost on reboot)", fmag, wstd_max,
             blob.screen_tilt_deg,
             fwd[0], fwd[1], fwd[2], up[0], up[1], up[2],
             gm[0], gm[1], gm[2],
             (double)blob.acc_gain[0]);
}

/* -------------------------------------------------------------------------- */
/*  采样任务                                                                    */
/* -------------------------------------------------------------------------- */

static void publish(const dash_imu_frame_t *f)
{
    portENTER_CRITICAL(&s_lock);
    s_snap = *f;
    s_snap_valid = true;
    portEXIT_CRITICAL(&s_lock);
}

static void imu_task(void *arg)
{
    (void)arg;

    int64_t last_us = esp_timer_get_time();
    int64_t next_log_us = last_us + 1000000;
    int64_t next_rec_us = last_us + (int64_t)LOG_PERIOD_MS * 1000;
    TickType_t last_wake = xTaskGetTickCount();
    uint32_t ok_cnt = 0;
    uint32_t err_cnt = 0;
    uint32_t seq = 0;
    uint32_t q_last = 0xFF;
    /* 顶栏状态去抖：上电先按 DEGRADED 显示，稳定一段时间后才翻 IMU OK */
    int64_t last_good_us = last_us;   /* 上一次"可信的加速度修正"的时刻 */
    int64_t q_good_us = 0;
    bool q_degraded = true;

    while (true) {
        const int64_t now_us = esp_timer_get_time();
        float dt = (now_us - last_us) * 1e-6f;
        last_us = now_us;
        if (dt <= 0.0f || dt > 0.2f) {
            dt = IMU_PERIOD_MS / 1000.0f;
        }

        if (s_calib_req) {
            s_calib_req = false;
            run_calib();
            if (s_calib_state == DASH_IMU_CALIB_FAILED) {
                s_calib_fail_us = esp_timer_get_time();
            }
            last_us = esp_timer_get_time();
            last_wake = xTaskGetTickCount();   /* 标定期间睡了几秒，重新对齐节拍 */
        }

        if (s_calib_state == DASH_IMU_CALIB_FAILED && s_calib_fail_us != 0 &&
            now_us - s_calib_fail_us > CALIB_FAIL_HOLD_US) {
            s_calib_fail_us = 0;
            s_calib_state = s_mount_ready ? DASH_IMU_CALIB_DONE : DASH_IMU_CALIB_IDLE;
        }

        dash_imu_frame_t frame = {0};
        qmi8658_data_t d = {0};
        const esp_err_t err = qmi8658_read_sensor_data(&s_dev, &d);

        if (err != ESP_OK) {
            err_cnt++;
            if (err_cnt == 1 || (err_cnt % 200u) == 0u) {
                ESP_LOGW(TAG, "sensor read failed x%lu: %s", (unsigned long)err_cnt,
                         esp_err_to_name(err));
            }
            if (err_cnt >= 5) {
                /* 连续读失败：熔断，输出全 0 + INVALID，别让渲染层拿旧值乱动 */
                frame.quality = DASH_IMU_QUALITY_INVALID;
                frame.seq = seq;
                frame.t_us = now_us;
                publish(&frame);
            }
            vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(IMU_PERIOD_MS));
            continue;
        }
        if (err_cnt != 0) {
            ESP_LOGI(TAG, "sensor read recovered after %lu failures", (unsigned long)err_cnt);
            err_cnt = 0;
        }
        ok_cnt++;

        /* 1) 物理单位：m/s² -> G（再乘标定得到的逐轴标度修正），角速度扣零偏 */
        const float f[3] = {
            d.accelX / IMU_G * s_cal.acc_gain[0],
            d.accelY / IMU_G * s_cal.acc_gain[1],
            d.accelZ / IMU_G * s_cal.acc_gain[2],
        };
        const float w[3] = {
            d.gyroX - (s_cal_loaded ? s_cal.gyro_bias[0] : 0.0f),
            d.gyroY - (s_cal_loaded ? s_cal.gyro_bias[1] : 0.0f),
            d.gyroZ - (s_cal_loaded ? s_cal.gyro_bias[2] : 0.0f),
        };

        /* 2) 姿态：拿到"上"在设备系里的估计，以及本次加速度计的可信度 */
        float gd[3];
        float trust = 0.0f;
        fusion_update(f, w, dt, gd, &trust);

        /* 3) 运动加速度 = 比力 - 重力；再转到车辆系 */
        float ax = 0.0f, ay = 0.0f, az = 0.0f, yaw = 0.0f;
        if (s_mount.ready) {
            /* 重力的模长取当前姿态的静态基线 mag_ref（支架上恒为 1）：离开支架时
             * 逐轴灵敏度差异让 |f| 差几 %，用单位 gd 会留下常量残差（桌面 ACCEL 常亮）。 */
            const float g = s_out.mag_ref;
            const float a[3] = {f[0] - gd[0] * g, f[1] - gd[1] * g, f[2] - gd[2] * g};
            ax = s_mount.mount[0] * a[0] + s_mount.mount[1] * a[1] + s_mount.mount[2] * a[2];
            ay = s_mount.mount[3] * a[0] + s_mount.mount[4] * a[1] + s_mount.mount[5] * a[2];
            az = s_mount.mount[6] * a[0] + s_mount.mount[7] * a[1] + s_mount.mount[8] * a[2];
            /*
             * 横摆 = 绕"竖直方向"的角速度分量。
             * 右手定律绕 +up 转是逆时针（俯视）= 左转，而接口约定是"右转取正"
             * （见 dash_imu.h），所以这里必须取负 —— 少了这个负号，路面会反着掰。
             *
             * 这里用当次融合出来的"上"（gd）而不是安装矩阵里那行固定的 up：
             * 设备被手持歪了 / 车身过坎俯仰时，gd 才是真正的竖直方向。用固定安装轴
             * 会让身体的摇摆（俯仰/侧倾角速度）按 sin(倾角) 漏进横摆，手持时表现为
             * "稍微一动路面就满舵"，所以必须换算到当前竖轴上再投影。
             */
            const float yw[3] = {
                w[0] + s_att.err_int[0] * IMU_RAD2DEG + s_att.yaw_bias_dps * gd[0],
                w[1] + s_att.err_int[1] * IMU_RAD2DEG + s_att.yaw_bias_dps * gd[1],
                w[2] + s_att.err_int[2] * IMU_RAD2DEG + s_att.yaw_bias_dps * gd[2],
            };
            yaw = -(gd[0] * yw[0] + gd[1] * yw[1] + gd[2] * yw[2]);
        }

        /* 4) 低通 + 软死区（时间常数 << 9.2 的 100ms，动画只用这一路） */
        if (!s_out.init) {
            s_out.ax = ax;
            s_out.ay = ay;
            s_out.az = az;
            s_out.yaw = yaw;
            s_out.init = true;
        } else {
            const float k = clampf(dt / OUT_TAU, 0.0f, 1.0f);
            s_out.ax += (ax - s_out.ax) * k;
            s_out.ay += (ay - s_out.ay) * k;
            s_out.az += (az - s_out.az) * k;
            s_out.yaw += (yaw - s_out.yaw) * k;
        }

        /*
         * 4b) 安装偏航自动估计（只估计+打日志，本版不改输出）。
         * 过弯时横向加速度指向弯心：右转 yaw>0 → a 向右；左转反号。乘 sign(yaw)
         * 累加后方向就是真实"右轴"；ψ = atan2(-m_x, m_y)：ψ>0 表示标定出来的
         * 车头在真实车头左侧 ψ 度。启用时按 a_F = a_x cosψ + a_y sinψ、
         * a_R = -a_x sinψ + a_y cosψ 旋转水平输出即可（yaw 不变）。
         */
        if (s_mount.ready && s_att.seeded && trust > TRIM_TRUST_MIN) {
            const float ah = sqrtf(s_out.ax * s_out.ax + s_out.ay * s_out.ay);
            if (fabsf(s_out.yaw) > TRIM_YAW_MIN && ah > TRIM_AH_MIN && ah < TRIM_AH_MAX &&
                s_out.vib_lp < TRIM_VIB_MAX) {
                const float sgn = s_out.yaw > 0.0f ? 1.0f : -1.0f;
                const float wgt = ah;
                s_trim.m_x += (double)(sgn * s_out.ax * wgt);
                s_trim.m_y += (double)(sgn * s_out.ay * wgt);
                s_trim.wsum += (double)wgt;
                s_trim.n++;
                if (s_trim.wsum > TRIM_WSUM_MIN) {
                    s_trim.psi_deg = atan2f((float)(-s_trim.m_x), (float)(s_trim.m_y)) * IMU_RAD2DEG;
                }
            }
        }

        frame.ax_g = soft_deadzone(s_out.ax, OUT_DEADZONE);
        frame.ay_g = soft_deadzone(s_out.ay, OUT_DEADZONE);
        frame.az_g = soft_deadzone(s_out.az, OUT_DEADZONE);
        frame.yaw_dps = soft_deadzone(s_out.yaw, YAW_DEADZONE);

        /* 5) 姿态角（只给日志/后续阶段用） */
        {
            float r[3][3];
            quat_to_matrix(s_att.q, r);
            const float fwd_w[3] = {
                r[0][0] * s_mount.mount[0] + r[0][1] * s_mount.mount[1] + r[0][2] * s_mount.mount[2],
                r[1][0] * s_mount.mount[0] + r[1][1] * s_mount.mount[1] + r[1][2] * s_mount.mount[2],
                r[2][0] * s_mount.mount[0] + r[2][1] * s_mount.mount[1] + r[2][2] * s_mount.mount[2],
            };
            const float right_w[3] = {
                r[0][0] * s_mount.mount[3] + r[0][1] * s_mount.mount[4] + r[0][2] * s_mount.mount[5],
                r[1][0] * s_mount.mount[3] + r[1][1] * s_mount.mount[4] + r[1][2] * s_mount.mount[5],
                r[2][0] * s_mount.mount[3] + r[2][1] * s_mount.mount[4] + r[2][2] * s_mount.mount[5],
            };
            frame.pitch_deg = asinf(clampf(fwd_w[2], -1.0f, 1.0f)) * IMU_RAD2DEG;
            frame.roll_deg = -asinf(clampf(right_w[2], -1.0f, 1.0f)) * IMU_RAD2DEG;
        }

        /*
         * 6) 质量分级：未标定 / 未播种 / 长时间拿不到可信修正都算 DEGRADED，
         *    但数据仍然给出去。判据是"距离上一次可信修正多久"，不是逐帧状态，
         *    见 QUALITY_STALE_US 那段说明 —— 否则站着挪一下手顶栏就闪一下。
         */
        if (trust >= QUALITY_TRUST_MIN) {
            last_good_us = now_us;
        }
        const bool q_bad_now = (!s_mount.ready || !s_att.seeded ||
                                (now_us - last_good_us) > QUALITY_STALE_US);
        if (q_bad_now) {
            q_good_us = 0;
            q_degraded = true;
        } else {
            if (q_good_us == 0) {
                q_good_us = now_us;
            }
            if (q_degraded && (now_us - q_good_us) >= QUALITY_GOOD_DWELL_US) {
                q_degraded = false;
            }
        }
        frame.quality = q_degraded ? DASH_IMU_QUALITY_DEGRADED : DASH_IMU_QUALITY_VALID;

        frame.seq = ++seq;
        frame.t_us = now_us;
        publish(&frame);

        /*
         * 6b) 行车日志落盘（5 Hz）：把融合内部状态也记下来，停车后用
         *     tools/dash_log.py 读出。重点字段：err（姿态误差角）、ei（零偏积分，
         *     看有没有风车）、w（抽零偏后的角速度，看温漂）、trust/vib（是否被
         *     振动压死）、f（比力方向）、bits（是否在支架上）。
         */
        if (now_us >= next_rec_us) {
            next_rec_us += (int64_t)LOG_PERIOD_MS * 1000;
            if (next_rec_us < now_us) {
                next_rec_us = now_us + (int64_t)LOG_PERIOD_MS * 1000;
            }
            dash_log_rec_t rec;
            rec.magic = DASH_LOG_REC_MAGIC;
            rec.flags = (uint16_t)((uint32_t)frame.quality & 0x3u);
            if (s_out.in_mount_pose) {
                rec.flags |= DASH_LOG_FLAG_IN_MOUNT;
            }
            if (s_att.seeded) {
                rec.flags |= DASH_LOG_FLAG_SEEDED;
            }
            if (s_mount.ready) {
                rec.flags |= DASH_LOG_FLAG_MOUNT_READY;
            }
            rec.t_ms = (uint32_t)(now_us / 1000);
            rec.f_mg[0] = clamp_i16(f[0] * 1000.0f);
            rec.f_mg[1] = clamp_i16(f[1] * 1000.0f);
            rec.f_mg[2] = clamp_i16(f[2] * 1000.0f);
            rec.w_dps10[0] = clamp_i16(w[0] * 10.0f);
            rec.w_dps10[1] = clamp_i16(w[1] * 10.0f);
            rec.w_dps10[2] = clamp_i16(w[2] * 10.0f);
            rec.a_mg[0] = clamp_i16(s_out.ax * 1000.0f);
            rec.a_mg[1] = clamp_i16(s_out.ay * 1000.0f);
            rec.a_mg[2] = clamp_i16(s_out.az * 1000.0f);
            rec.yaw_cds = clamp_i16(s_out.yaw * 100.0f);
            rec.pitch_cds = clamp_i16(frame.pitch_deg * 100.0f);
            rec.roll_cds = clamp_i16(frame.roll_deg * 100.0f);
            rec.err_cds = (uint16_t)clamp_i16(s_att.err_deg * 100.0f);
            rec.trust_u16 = (uint16_t)clamp_i16(trust * 10000.0f);
            rec.vib_mg = clamp_i16(s_out.vib_lp * 1000.0f);
            rec.magref_mg = (uint16_t)clamp_i16(s_out.mag_ref * 1000.0f);
            for (int k = 0; k < 3; k++) {
                rec.ei_dps100[k] = clamp_i16(s_att.err_int[k] * IMU_RAD2DEG * 100.0f);
            }
            rec.rsv = 0;
            dash_log_append(&rec);
        }

        /* 7) 每秒一行：现场验收就看这一行（静止 ax/ay≈0、右转 ay>0 & yaw>0） */
        if (now_us >= next_log_us) {
            next_log_us += 1000000;
            if ((uint32_t)frame.quality != q_last) {
                q_last = (uint32_t)frame.quality;
                ESP_LOGI(TAG, "quality -> %s (mount=%s conv=%.1fs)",
                         frame.quality == DASH_IMU_QUALITY_VALID ? "VALID" :
                         frame.quality == DASH_IMU_QUALITY_DEGRADED ? "DEGRADED" : "INVALID",
                         s_mount.ready ? "yes" : "no", (double)s_att.conv_s);
            }
            /*
             * 一行包含三组信息：
             *   f / w   —— 原始比力与角速度（扣零偏后）。验收靠它：
             *              竖直握持、屏幕朝自己时 f≈(0,-1,0)；
             *   ax/ay/yaw —— 车辆系输出，静止应严格≈0；
             *   pitch/roll —— 车辆姿态（安装角是否合理就看这两个）。
             */
            ESP_LOGI(TAG, "q=%u f=[%+.2f %+.2f %+.2f] w=[%+.1f %+.1f %+.1f] | "
                          "ax=%+.3f ay=%+.3f az=%+.3f yaw=%+.1f pitch=%+.1f roll=%+.1f | "
                          "err=%.1f trust=%.2f vib=%.3f (ok=%lu err=%lu) | "
                          "trim=%+.1f w=%.0f mref=%.3f mnt=%u",
                     (unsigned)frame.quality,
                     (double)d.accelX / IMU_G, (double)d.accelY / IMU_G, (double)d.accelZ / IMU_G,
                     (double)w[0], (double)w[1], (double)w[2],
                     (double)frame.ax_g, (double)frame.ay_g, (double)frame.az_g,
                     (double)frame.yaw_dps, (double)frame.pitch_deg, (double)frame.roll_deg,
                     (double)s_att.err_deg, (double)trust, (double)s_out.vib_lp,
                     (unsigned long)ok_cnt, (unsigned long)err_cnt,
                     (double)s_trim.psi_deg, (double)s_trim.wsum,
                     (double)s_out.mag_ref, (unsigned)(s_out.in_mount_pose ? 1 : 0));
            ok_cnt = 0;
        }

#ifdef DASH_IMU_CSV
        /* 50 Hz CSV：现场用串口录一段，拿回来看符号/噪声，平时编译不到 */
        if ((seq % 4u) == 0u) {
            printf("CSV,%lld,%.4f,%.4f,%.4f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.3f,%u\n",
                   (long long)now_us, (double)frame.ax_g, (double)frame.ay_g,
                   (double)frame.az_g, (double)frame.yaw_dps, (double)frame.pitch_deg,
                   (double)frame.roll_deg, (double)w[0], (double)w[1], (double)w[2],
                   (double)trust, (unsigned)frame.quality);
        }
#endif

        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(IMU_PERIOD_MS));
    }
}

/* -------------------------------------------------------------------------- */
/*  驱动初始化                                                                  */
/* -------------------------------------------------------------------------- */

static esp_err_t sensor_init(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_FAIL, TAG, "I2C bus is not available");

    esp_err_t err = ESP_FAIL;
    /*
     * 上电/复位后 QMI8658 偶尔来不及应答（0.1.15 实测约 1/5 次复位会
     * ESP_ERR_INVALID_RESPONSE），旧代码只探测一次就退回合成演示画面。
     * 这里先 probe 等到地址 ACK，再初始化，最多 5 次、每次间隔 60 ms；
     * 每次失败都复位 I2C 总线并移除半初始化的设备句柄。
     */
    for (int attempt = 0; attempt < 5 && err != ESP_OK; attempt++) {
        for (size_t i = 0; i < sizeof(s_addr_candidates); i++) {
            const uint8_t addr = s_addr_candidates[i];
            if (i2c_master_probe(bus, addr, 50) != ESP_OK) {
                err = ESP_ERR_INVALID_RESPONSE;
                continue;
            }
            err = qmi8658_init(&s_dev, bus, addr);
            if (err == ESP_OK) {
                s_addr_used = addr;
                if (attempt > 0 || i > 0) {
                    ESP_LOGW(TAG, "QMI8658 ready at 0x%02X after retry %d", addr, attempt);
                }
                break;
            }
            if (s_dev.dev_handle != NULL) {
                i2c_master_bus_rm_device(s_dev.dev_handle);
                s_dev.dev_handle = NULL;
            }
        }
        if (err != ESP_OK && attempt < 4) {
            ESP_LOGW(TAG, "QMI8658 probe failed (%s), retry %d/5", esp_err_to_name(err),
                     attempt + 1);
            i2c_master_bus_reset(bus);
            vTaskDelay(pdMS_TO_TICKS(60));
        }
    }
    ESP_RETURN_ON_ERROR(err, TAG, "qmi8658 not found at 0x6B/0x6A, check I2C (SDA=15 SCL=14)");

    uint8_t who = 0;
    if (qmi8658_get_who_am_i(&s_dev, &who) == ESP_OK) {
        ESP_LOGI(TAG, "QMI8658 detected at 0x%02X, WHO_AM_I=0x%02X", s_addr_used, who);
    }

    ESP_RETURN_ON_ERROR(qmi8658_set_accel_range(&s_dev, QMI8658_ACCEL_RANGE_8G), TAG,
                        "set accel range failed");
    ESP_RETURN_ON_ERROR(qmi8658_set_accel_odr(&s_dev, QMI8658_ACCEL_ODR_500HZ), TAG,
                        "set accel odr failed");
    qmi8658_set_accel_unit_mps2(&s_dev, true);

    /* 256dps：民用车横摆很少超过 120°/s，量程小分辨率高 */
    ESP_RETURN_ON_ERROR(qmi8658_set_gyro_range(&s_dev, QMI8658_GYRO_RANGE_256DPS), TAG,
                        "set gyro range failed");
    ESP_RETURN_ON_ERROR(qmi8658_set_gyro_odr(&s_dev, QMI8658_GYRO_ODR_500HZ), TAG,
                        "set gyro odr failed");
    qmi8658_set_gyro_unit_dps(&s_dev, true);

    ESP_RETURN_ON_ERROR(qmi8658_enable_sensors(&s_dev, QMI8658_ENABLE_ACCEL | QMI8658_ENABLE_GYRO),
                        TAG, "enable sensors failed");

    ESP_LOGI(TAG, "IMU ready @0x%02X: accel 8G/500Hz, gyro 256dps/500Hz", s_addr_used);
    return ESP_OK;
}

esp_err_t dash_imu_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    const esp_err_t err = sensor_init();
    if (err != ESP_OK) {
        return err;
    }

    calib_load();
    dash_log_start();

    s_att.seeded = false;
    s_att.seed_n = 0;
    s_att.conv_s = 0.0f;
    s_att.err_persist_s = 0.0f;
    s_att.err_int[0] = s_att.err_int[1] = s_att.err_int[2] = 0.0f;
    s_att.yaw_bias_dps = 0.0f;
    s_out.init = false;
    memset(&s_trim, 0, sizeof(s_trim));
    memset(&s_snap, 0, sizeof(s_snap));
    s_snap_valid = false;

    BaseType_t ret = xTaskCreatePinnedToCore(imu_task, "dash_imu", IMU_TASK_STACK, NULL,
                                             IMU_TASK_PRIO, NULL, IMU_TASK_CORE);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "create imu task failed");
        return ESP_ERR_NO_MEM;
    }

    s_started = true;
    s_calib_state = s_mount_ready ? DASH_IMU_CALIB_DONE : DASH_IMU_CALIB_IDLE;
    ESP_LOGI(TAG, "sense layer started: 200 Hz on core %d, mount=%s", IMU_TASK_CORE,
             s_mount_ready ? "ready" : "NOT calibrated");
    return ESP_OK;
}

bool dash_imu_read(dash_imu_frame_t *out)
{
    if (out == NULL || !s_started) {
        return false;
    }
    taskENTER_CRITICAL(&s_lock);
    const bool valid = s_snap_valid;
    *out = s_snap;
    taskEXIT_CRITICAL(&s_lock);
    return valid;
}

void dash_imu_request_calib(void)
{
    if (!s_started) {
        return;
    }
    ESP_LOGW(TAG, "mount calibration requested (short press)");
    s_calib_req = true;
}

dash_imu_calib_t dash_imu_calib_state(void)
{
    return s_calib_state;
}

dash_imu_fail_t dash_imu_calib_fail(void)
{
    return s_calib_fail;
}

bool dash_imu_mount_ready(void)
{
    return s_mount_ready;
}
