#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

"""shot.py - 从设备抓一帧屏幕截图，存成 PNG。

两种取数方式：
  1) --from-log: 先抓日志再解码（推荐，Windows 上最稳）
         .\\tools\\capture_log.ps1 -Send s -Seconds 20 -OutFile build\\dump.log
         python tools/shot.py --from-log build\\dump.log --out apps/dash/screenshot.png
  2) --port: 直接开串口发 's' 并读回（依赖 pyserial）

固件侧需要链接 components/screen_dump 并打开 CONFIG_LV_USE_SNAPSHOT，
协议见 components/screen_dump/README.md。

只依赖标准库；--port 模式额外需要 pyserial，--from-log 模式不需要。
"""

import argparse
import base64
import os
import re
import struct
import sys
import time
import zlib

B64 = set("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=")
B64_RUN = re.compile(r"[A-Za-z0-9+/=]{16,}")
HDR = re.compile(r"@@SHOT w=(\d+) h=(\d+) stride=(\d+) cf=(\d+) len=(\d+) crc=([0-9a-fA-F]+)")


def pick_payload(line):
    """从一行里取出 base64 载荷。

    正常情况整行都是 base64；但 app 自己的日志（ESP_LOGI/printf）可能恰好插进
    这一行中间或末尾，整行就不"纯"了。直接丢掉会少一块数据，于是取行里最长的
    一段 base64：无论是"日志粘在载荷后面"还是"日志插在载荷前面"都能救回来。
    """
    if line and all(ch in B64 for ch in line):
        return line
    best = ""
    for run in B64_RUN.findall(line):
        if len(run) > len(best):
            best = run
    # base64 每 4 个字符一个量子，长度不是 4 的倍数说明这一行被截断了，
    # 收进来只会让整条流错位，宁可丢掉
    if len(best) >= 64 and len(best) % 4 == 0:
        return best
    return ""


def open_port(port, baud):
    try:
        import serial
    except ImportError:
        sys.exit("[E_DEPS] 需要 pyserial：python -m pip install pyserial")

    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = 0.2
    # USB-Serial-JTAG：DTR/RTS 别动，否则会把板子复位（同 tools/capture_log.ps1）
    for setter in ("dtr", "rts"):
        try:
            setattr(ser, setter, False)
        except Exception:
            pass
    ser.open()
    for setter in ("dtr", "rts"):
        try:
            setattr(ser, setter, False)
        except Exception:
            pass
    return ser


def decode_frame(header, chunks):
    """把 base64 行拼起来，校验长度与 crc。"""
    data = base64.b64decode("".join(chunks))
    if len(data) != header["len"]:
        sys.exit("[E_TRUNC] 数据长度 %d != 头里的 %d（串口被日志插花？重试）"
                 % (len(data), header["len"]))
    crc = zlib.crc32(data) & 0xFFFFFFFF
    if crc != header["crc"]:
        sys.exit("[E_TRUNC] crc 不符：%08x != %08x（重试）" % (crc, header["crc"]))
    return data


def capture_from_log(path):
    """从 capture_log.ps1 抓下来的日志里解出一帧。"""
    header = None
    chunks = []
    with open(path, "r", encoding="utf-8", errors="replace") as fp:
        for raw in fp:
            line = raw.strip()
            if header is None:
                m = HDR.search(line)
                if m:
                    header = {
                        "w": int(m.group(1)), "h": int(m.group(2)),
                        "stride": int(m.group(3)), "cf": int(m.group(4)),
                        "len": int(m.group(5)), "crc": int(m.group(6), 16),
                    }
                elif "@@SHOT_ERR" in line:
                    sys.exit("[E_TRUNC] 固件报错：%s" % line)
                continue
            if line.startswith("@@SHOT_END"):
                break
            payload = pick_payload(line)
            if payload:
                chunks.append(payload)
    if header is None:
        sys.exit("[E_TRUNC] %s 里没有 @@SHOT 头。确认固件链接了 screen_dump、"
                 "已打开 CONFIG_LV_USE_SNAPSHOT，并且抓日志时发送了 's'。" % path)
    return header, decode_frame(header, chunks)


def capture_once(ser, timeout):
    """发一次触发字符，读一帧。返回 (w, h, stride, cf, data)。"""
    ser.reset_input_buffer()
    ser.write(b"s")
    ser.flush()

    deadline = time.time() + timeout
    header = None
    chunks = []

    while time.time() < deadline:
        raw = ser.readline()
        if not raw:
            continue
        line = raw.decode("ascii", "replace").strip()
        if header is None:
            m = HDR.search(line)
            if m:
                header = {
                    "w": int(m.group(1)), "h": int(m.group(2)),
                    "stride": int(m.group(3)), "cf": int(m.group(4)),
                    "len": int(m.group(5)), "crc": int(m.group(6), 16),
                }
            elif "@@SHOT_ERR" in line:
                sys.exit("[E_TRUNC] 固件报错：%s" % line)
            continue

        if line.startswith("@@SHOT_END"):
            break
        payload = pick_payload(line)
        if payload:
            chunks.append(payload)

    if header is None:
        sys.exit("[E_TRUNC] 没收到 @@SHOT 头。确认固件链接了 screen_dump、"
                 "已打开 CONFIG_LV_USE_SNAPSHOT，并且 app 已经启动完成。")

    return header, decode_frame(header, chunks)


def rgb565_to_rgb888(data, w, h, stride):
    """LVGL RGB565 小端：低 5 位是蓝，高 5 位是红。stride 可能大于 w*2。"""
    out = bytearray(w * h * 3)
    o = 0
    for y in range(h):
        row = y * stride
        for x in range(w):
            p = row + x * 2
            v = data[p] | (data[p + 1] << 8)
            out[o] = ((v >> 11) & 0x1F) * 255 // 31
            out[o + 1] = ((v >> 5) & 0x3F) * 255 // 63
            out[o + 2] = (v & 0x1F) * 255 // 31
            o += 3
    return bytes(out)


def write_png(path, w, h, rgb):
    raw = bytearray()
    for y in range(h):
        raw.append(0)                       # filter type 0 (None)
        raw += rgb[y * w * 3:(y + 1) * w * 3]

    def chunk(tag, payload):
        return (struct.pack(">I", len(payload)) + tag + payload +
                struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    png += chunk(b"IEND", b"")

    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "wb") as fp:
        fp.write(png)


def main():
    ap = argparse.ArgumentParser(description="抓一帧设备屏幕 -> PNG")
    ap.add_argument("--from-log", dest="log", help="从 capture_log.ps1 抓的日志里解码（不需要串口）")
    ap.add_argument("--port", help="直接开串口抓（需要 pyserial）")
    ap.add_argument("--out", required=True, help="输出 PNG 路径")
    ap.add_argument("--baud", type=int, default=115200,
                    help="USB-CDC 忽略这个值，保留给 UART 板子")
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--retries", type=int, default=3)
    ap.add_argument("--raw", help="额外保存原始 RGB565 数据（调试用）")
    args = ap.parse_args()

    if not args.log and not args.port:
        ap.error("要么 --from-log <日志>，要么 --port COM3")

    if args.log:
        header, data = capture_from_log(args.log)
    else:
        ser = open_port(args.port, args.baud)
        try:
            last = None
            for attempt in range(1, args.retries + 1):
                try:
                    header, data = capture_once(ser, args.timeout)
                    break
                except SystemExit as exc:
                    last = exc
                    print("第 %d/%d 次失败：%s" % (attempt, args.retries, exc), file=sys.stderr)
                    time.sleep(0.5)
            else:
                sys.exit(str(last))
        finally:
            ser.close()

    if header["cf"] != 18:
        sys.exit("[E_CONTRACT] 只支持 RGB565（cf=18），固件给的是 cf=%d" % header["cf"])

    rgb = rgb565_to_rgb888(data, header["w"], header["h"], header["stride"])
    write_png(args.out, header["w"], header["h"], rgb)
    if args.raw:
        with open(args.raw, "wb") as fp:
            fp.write(data)

    print("%s  %dx%d  %d B" % (args.out, header["w"], header["h"], os.path.getsize(args.out)))


if __name__ == "__main__":
    main()
