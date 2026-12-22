/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * dash_log：把 dash 感知层的运行遥测按 5 Hz 记录到 flash 末尾的未分配区域，
 * 供停车后用 tools/dash_log.py 读出分析（行驶中不能接 USB）。
 *
 * 地址：fleet.csv 的 storage 分区结束于 0x1D20000（0x820000 + 21 MB），
 * 32 MB flash 的 0x1D20000..0x2000000 没有被任何分区占用。这里用其中前 2.5 MB
 * （640 个 4 KB 扇区）做环形日志区：不动分区表、不动 storage 镜像库，
 * 整片刷机（fleet-full.bin 只写到 0x1D20000）和 pack --flash 都不会覆盖它。
 *
 * 格式：每个扇区开头 16 字节头（magic 'DLOG' / seq / version），后面紧跟 85 条
 * 48 字节记录（16 + 85×48 = 4096）。环形写，扇区 seq 单调递增，覆盖最旧的扇区；
 * 空槽保持 0xFF，记录自带 magic，掉电时最多丢当前一条。
 */

#define DASH_LOG_BASE_ADDR    0x1D20000u
#define DASH_LOG_SECTOR_SIZE  4096u
#define DASH_LOG_SECTORS      640u        /* 2.5 MB，5 Hz 约 3 小时 */
#define DASH_LOG_REC_SLOTS    85u         /* (4096 - 16) / 48 */
#define DASH_LOG_REC_MAGIC    0x4C44u     /* 'D''L' */

#define DASH_LOG_FLAG_VALID       0x0001u
#define DASH_LOG_FLAG_DEGRADED    0x0002u
#define DASH_LOG_FLAG_IN_MOUNT    0x0004u
#define DASH_LOG_FLAG_SEEDED      0x0008u
#define DASH_LOG_FLAG_MOUNT_READY 0x0010u

typedef struct __attribute__((packed)) {
    uint16_t magic;        /* DASH_LOG_REC_MAGIC */
    uint16_t flags;        /* DASH_LOG_FLAG_* */
    uint32_t t_ms;         /* 开机毫秒（uint32，约 49 天回绕） */
    int16_t f_mg[3];       /* 比力（已乘 acc_gain），mG */
    int16_t w_dps10[3];    /* 扣零偏后的角速度，0.1 dps */
    int16_t a_mg[3];       /* 车辆系运动加速度（滤波后、死区前），mG */
    int16_t yaw_cds;       /* 横摆角速度，0.01 dps */
    int16_t pitch_cds;     /* 车头抬起为正，0.01 deg */
    int16_t roll_cds;      /* 右侧下沉为正，0.01 deg */
    uint16_t err_cds;      /* 姿态误差角 |f̂ x ĝ|，0.01 deg */
    uint16_t trust_u16;    /* 本帧加速度计可信度，×10000 */
    int16_t vib_mg;        /* 振动低通 vib_lp，mG */
    uint16_t magref_mg;    /* 当前姿态静态 |f| 基线 mag_ref，mG */
    int16_t ei_dps100[3];  /* 零偏积分 err_int（等效角速度），0.01 dps */
    int16_t rsv;           /* 保留，写 0 */
} dash_log_rec_t;

_Static_assert(sizeof(dash_log_rec_t) == 48, "dash_log_rec_t must stay 48 bytes");

/** @brief 扫描环形区找最新扇区、擦除并写入下一个扇区头。失败只打印一次，不影响主功能。 */
void dash_log_start(void);

/** @brief 追加一条记录（200 ms 一次）。缓冲区满时推进到下一个扇区。 */
void dash_log_append(const dash_log_rec_t *rec);

/** @brief 当前日志区状态（调试/日志用）：ok=是否可写、seq=当前扇区序号、slot=当前槽位。 */
void dash_log_stats(bool *ok, uint32_t *seq, uint32_t *slot);
