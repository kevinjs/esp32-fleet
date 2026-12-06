#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

"""把正方形截图贴进设备实拍照片的圆形屏幕里。

截图画布是 466×466 的正方形，四角在真机上根本不存在（屏幕是圆的）。README 里直接贴
正方形看不出"这是块圆屏"，所以取截图的内切圆，按设备照片里屏幕内容区的圆做缩放和
抗锯齿贴图，再裁成设备外观照。

用法（仓库根目录）：

    python tools/device_mock.py apps/watch/screenshot.png        # 生成 apps/watch/screenshot-device.jpg
    python tools/device_mock.py apps/watch/screenshot*.png        # 批量
    python tools/device_mock.py --all                            # 所有 app 与 selector 的 screenshot*.png
    python tools/device_mock.py a.png --out build/mock/a.jpg --size 900

只依赖 Pillow。贴图参数是常量，换一张设备照片只需改下面几个数。
"""

from __future__ import annotations

import argparse
import os
import sys

try:
    from PIL import Image, ImageDraw
except ImportError:  # pragma: no cover
    sys.exit("需要 Pillow：pip install pillow")

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PHOTO = os.path.join(ROOT, "assets", "device-1.75c.jpg")

# 设备照片里"屏幕内容区"的圆（原图 1600×1200 像素坐标）。
# 量法：沿过圆心的水平/垂直扫描线找黑环的内边界，四条扫描线都是 373.5 px，
# 圆心取 (800.5, 599.5)，即内容直径 747 px。
SCREEN_CX = 800.5
SCREEN_CY = 599.5
SCREEN_R = 373.5

# 输出裁剪：以屏幕中心为中心的正方形，比设备外框（约 924 px）略大一圈。
CROP = 1060
DEFAULT_SIZE = 600

SS = 4  # 圆边抗锯齿的超采样倍数


def inscribed(img: Image.Image) -> Image.Image:
    """取图像的居中内切正方形。"""
    side = min(img.size)
    left = (img.width - side) // 2
    top = (img.height - side) // 2
    return img.crop((left, top, left + side, top + side))


def disc_mask(d: int) -> Image.Image:
    """直径 d 的圆形 alpha 掩码，边缘 4× 超采样后缩回来。"""
    big = Image.new("L", (d * SS, d * SS), 0)
    ImageDraw.Draw(big).ellipse((0, 0, d * SS - 1, d * SS - 1), fill=255)
    return big.resize((d, d), Image.LANCZOS)


def compose(shot: Image.Image, photo: Image.Image, size: int) -> Image.Image:
    d = int(round(SCREEN_R * 2))
    content = inscribed(shot.convert("RGB")).resize((d, d), Image.LANCZOS)
    out = photo.copy()
    out.paste(content, (int(round(SCREEN_CX - d / 2)), int(round(SCREEN_CY - d / 2))), disc_mask(d))
    box = (
        int(round(SCREEN_CX - CROP / 2)),
        int(round(SCREEN_CY - CROP / 2)),
        int(round(SCREEN_CX + CROP / 2)),
        int(round(SCREEN_CY + CROP / 2)),
    )
    return out.crop(box).resize((size, size), Image.LANCZOS)


def targets() -> list[str]:
    import glob

    found = glob.glob(os.path.join(ROOT, "apps", "*", "screenshot*.png"))
    found += glob.glob(os.path.join(ROOT, "platform", "*", "screenshot*.png"))
    return sorted(found)


def main() -> int:
    ap = argparse.ArgumentParser(description="把 466×466 截图合成到设备外观照里")
    ap.add_argument("inputs", nargs="*", help="截图 PNG（正方形）")
    ap.add_argument("--all", action="store_true", help="处理 apps/* 与 platform/* 的所有 screenshot*.png")
    ap.add_argument("--photo", default=PHOTO, help="设备照片（默认 %(default)s）")
    ap.add_argument("--out", help="单个输入时的输出路径")
    ap.add_argument("--size", type=int, default=DEFAULT_SIZE, help="输出边长（默认 %(default)s）")
    ap.add_argument("--png", action="store_true", help="输出 PNG 而不是 JPEG")
    args = ap.parse_args()

    files = targets() if args.all else args.inputs
    if not files:
        ap.error("没有输入；给文件名或加 --all")
    if args.out and len(files) > 1:
        ap.error("--out 只能配合单个输入")
    if not os.path.isfile(args.photo):
        sys.exit("找不到设备照片：%s" % args.photo)

    photo = Image.open(args.photo).convert("RGB")
    ext = ".png" if args.png else ".jpg"
    for src in files:
        if not os.path.isfile(src):
            print("跳过（不存在）：%s" % src)
            continue
        img = Image.open(src)
        if img.width != img.height:
            print("跳过（不是正方形）：%s %dx%d" % (src, img.width, img.height))
            continue
        out = args.out or os.path.join(
            os.path.dirname(os.path.abspath(src)),
            os.path.splitext(os.path.basename(src))[0] + "-device" + ext,
        )
        dst = compose(img, photo, args.size)
        if args.png:
            dst.save(out, optimize=True)
        else:
            dst.save(out, quality=90, optimize=True, subsampling=0)
        print("%-58s %6.1f KB" % (os.path.relpath(out, ROOT), os.path.getsize(out) / 1024))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
