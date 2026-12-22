# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

"""把 dash 存在 flash 尾部的行车日志读出来，解析成 CSV。

dash 0.1.15 起每 200 ms 往 flash 0x1D20000 起的 2.5 MB 环形区写一条 48 字节记录
（结构见 apps/dash/main/dash_log.h）。行驶中不用接 USB，停车后运行：

    python tools/dash_log.py --port COM3

会把 0x1D20000 起的 2.5 MB 读出来，按扇区 seq 排序，写到 logs/dashlog-<时间>.csv。
已经导出过原始 bin 时可以离线解析：

    python tools/dash_log.py --from-bin logs/dashlog.bin --out logs/trip.csv

CSV 列：seq 是扇区序号（跨重启单调递增，排序用它）、t_ms 是开机毫秒；
ax/ay/az_g 是车辆系运动加速度（滤波后、软死区前），f 是设备系比力（已乘 acc_gain），
w 是扣零偏后的角速度，ei 是零偏积分 err_int 的等效角速度（正负大数 = 风车），
err_deg 是姿态误差角；flags 里 in_mount=1 表示还在支架姿态。
"""

import argparse
import os
import struct
import subprocess
import sys
import tempfile
import time

BASE_ADDR = 0x1D20000
REGION_SIZE = 0x280000          # 640 扇区 × 4 KB
SECTOR_SIZE = 4096
SECTOR_HDR = 16
REC_SLOTS = 85
SECTOR_MAGIC = 0x474F4C44       # 'DLOG'
SECTOR_VERSION = 1
REC_MAGIC = 0x4C44              # 'DL'
REC_FMT = "<HHI3h3h3h3hHHhH3hh"  # 48 字节
REC_SIZE = struct.calcsize(REC_FMT)
assert REC_SIZE == 48

COLUMNS = [
    "seq", "t_ms", "quality", "degraded", "in_mount", "seeded", "mount_ready",
    "ax_g", "ay_g", "az_g", "yaw_dps", "pitch_deg", "roll_deg",
    "err_deg", "trust", "vib_g", "mref_g",
    "fx_g", "fy_g", "fz_g", "wx_dps", "wy_dps", "wz_dps",
    "ei_x_dps", "ei_y_dps", "ei_z_dps",
]


def idf_python():
    env_path = os.environ.get("IDF_PYTHON_ENV_PATH")
    if env_path:
        cand = (os.path.join(env_path, "Scripts", "python.exe") if os.name == "nt"
                else os.path.join(env_path, "bin", "python"))
        if os.path.isfile(cand):
            return cand
    return sys.executable


def fetch(port, baud):
    tmp = tempfile.mktemp(suffix=".bin")
    cmd = [
        idf_python(), "-m", "esptool", "--chip", "esp32s3", "-p", port, "-b", str(baud),
        "--before", "default-reset", "--after", "hard-reset",
        "read-flash", "0x%x" % BASE_ADDR, "0x%x" % REGION_SIZE, tmp,
    ]
    print("读取 flash 0x%x..0x%x ..." % (BASE_ADDR, BASE_ADDR + REGION_SIZE))
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0 or not os.path.isfile(tmp):
        tail = "\n".join(proc.stdout.splitlines()[-12:])
        raise SystemExit("读 flash 失败（退出码 %d）：\n%s" % (proc.returncode, tail))
    with open(tmp, "rb") as fp:
        blob = fp.read()
    os.unlink(tmp)
    return blob


def parse(blob):
    recs = []
    sectors = 0
    for idx in range(REGION_SIZE // SECTOR_SIZE):
        off = idx * SECTOR_SIZE
        hdr = blob[off:off + SECTOR_HDR]
        if len(hdr) < SECTOR_HDR:
            break
        magic, seq, ver, _ = struct.unpack("<IIII", hdr)
        if magic != SECTOR_MAGIC or ver != SECTOR_VERSION:
            continue
        sectors += 1
        for slot in range(REC_SLOTS):
            roff = off + SECTOR_HDR + slot * REC_SIZE
            vals = struct.unpack_from(REC_FMT, blob, roff)
            if vals[0] != REC_MAGIC:
                break
            recs.append((seq, slot, vals))
    recs.sort(key=lambda x: (x[0], x[1]))
    return sectors, recs


def fmt_row(seq, slot, v):
    (magic, flags, t_ms, f0, f1, f2, w0, w1, w2, a0, a1, a2,
     yaw, pitch, roll, err, trust, vib, mref, ei0, ei1, ei2, _rsv) = v
    return [
        seq, t_ms, flags & 0x3, (flags >> 1) & 1, (flags >> 2) & 1,
        (flags >> 3) & 1, (flags >> 4) & 1,
        "%.3f" % (a0 / 1000.0), "%.3f" % (a1 / 1000.0), "%.3f" % (a2 / 1000.0),
        "%.2f" % (yaw / 100.0), "%.2f" % (pitch / 100.0), "%.2f" % (roll / 100.0),
        "%.2f" % (err / 100.0), "%.4f" % (trust / 10000.0),
        "%.3f" % (vib / 1000.0), "%.3f" % (mref / 1000.0),
        "%.3f" % (f0 / 1000.0), "%.3f" % (f1 / 1000.0), "%.3f" % (f2 / 1000.0),
        "%.1f" % (w0 / 10.0), "%.1f" % (w1 / 10.0), "%.1f" % (w2 / 10.0),
        "%.2f" % (ei0 / 100.0), "%.2f" % (ei1 / 100.0), "%.2f" % (ei2 / 100.0),
    ]


def main():
    ap = argparse.ArgumentParser(description="读取并解析 dash 行车日志（flash 0x1D20000）")
    ap.add_argument("--port", default="COM3")
    ap.add_argument("--baud", type=int, default=921600)
    ap.add_argument("--from-bin", help="不连设备，直接解析之前导出的原始 bin")
    ap.add_argument("--out", help="输出 CSV，默认 logs/dashlog-<时间>.csv")
    ap.add_argument("--keep-raw", help="同时保存原始 2.5 MB bin 到该路径")
    args = ap.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    if args.from_bin:
        with open(args.from_bin, "rb") as fp:
            blob = fp.read()
    else:
        blob = fetch(args.port, args.baud)
    if len(blob) < REGION_SIZE:
        print("警告：读到的数据不足 2.5 MB（%d），按实际长度解析" % len(blob))

    sectors, recs = parse(blob)
    if not recs:
        raise SystemExit("没有找到有效记录（扇区=%d）：设备可能还没跑过带日志的版本" % sectors)

    out = args.out or os.path.join(root, "logs", "dashlog-%s.csv" % time.strftime("%Y%m%d-%H%M%S"))
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, "w", encoding="utf-8", newline="") as fp:
        fp.write(",".join(COLUMNS) + "\n")
        for seq, slot, v in recs:
            fp.write(",".join(str(x) for x in fmt_row(seq, slot, v)) + "\n")
    if args.keep_raw:
        with open(args.keep_raw, "wb") as fp:
            fp.write(blob)

    t0, t1 = recs[0][2][2], recs[-1][2][2]
    span = (t1 - t0) / 1000.0
    print("扇区 %d，记录 %d 条，时间 %.1f s（t_ms %d..%d），CSV -> %s"
          % (sectors, len(recs), span, t0, t1, out))
    if args.keep_raw:
        print("原始 bin -> %s" % args.keep_raw)


if __name__ == "__main__":
    main()
