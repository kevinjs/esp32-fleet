# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

"""离线复现 dash 车道线的几何（不参与固件编译）。

三格对比：
  1 old  —— 现行做法：直条精灵 + 中心线弯角（splay 算了两遍）
  2 new  —— 修法：直条精灵 + (该侧切线角 - 该侧直路倾角)
  3 bent —— 文档 8.4 的分段细分（沿路径采样 10 段）
"""
import math
import os
from PIL import Image, ImageDraw

SCALE = 2
W = 466
CX, CY = 233.0, 233.0
HORIZON_Y, ROAD_BOT, ROAD_DRAW_BOT = 150.0, 352.0, 316.0
ROAD_OFF0, ROAD_HALF_BOT = 18.0, 156.0
ROAD_LB, HX_MAX = 3.0, 170.0
DASH_N, DASH_UMIN, DASH_DU, TAU = 8, 0.10, 0.058, 0.55


def road_y(u):
    return HORIZON_Y + (ROAD_BOT - HORIZON_Y) * (u ** 2.2)


def road_off(u):
    return ROAD_OFF0 + (ROAD_HALF_BOT - ROAD_OFF0) * (u ** 2.2)


def road_cx(u, sc):
    z = 1.0 / (u ** 2.2)
    return CX + sc * HX_MAX * (1.0 - (ROAD_LB / z) * (1.0 - math.exp(-z / ROAD_LB)))


def half_w(u):
    return 0.034 * road_off(u) + 1.2


def dash_us(scroll):
    out = []
    for i in range(DASH_N):
        u = scroll + i / DASH_N
        u -= math.floor(u)
        if u < DASH_UMIN or road_y(u + DASH_DU * 0.5) > ROAD_DRAW_BOT:
            continue
        out.append(u)
    return out


def poly(img, pts, color):
    ImageDraw.Draw(img).polygon([(x * SCALE, y * SCALE) for x, y in pts], fill=color)


def path_dots(img, sc, color=(64, 72, 84)):
    d = ImageDraw.Draw(img)
    for sd in (-1, 1):
        prev = None
        for i in range(1400):
            u = DASH_UMIN + (1.0 - DASH_UMIN) * i / 1399.0
            x, y = road_cx(u, sc) + sd * road_off(u), road_y(u)
            if prev is not None and (i // 7) % 2 == 0:
                d.line([prev[0] * SCALE, prev[1] * SCALE, x * SCALE, y * SCALE], fill=color)
            prev = (x, y)


def sprite_local(u, sd):
    """精灵内部（直路空间）的四个角 + 拖尾方向，原点取锚点。"""
    du = DASH_DU * 0.5
    u0, u1 = u - du, u + du
    xa, xb = CX + sd * road_off(u0), CX + sd * road_off(u1)
    ya, yb = road_y(u0), road_y(u1)
    w = half_w(u)
    ax, ay = CX + sd * road_off(u), road_y(u)
    corners = [(xa - w, ya), (xa + w, ya), (xb + w, yb), (xb - w, yb)]
    tx, ty = CX - xa, HORIZON_Y - ya
    ln = math.hypot(tx, ty) or 1.0
    return corners, (tx / ln, ty / ln), (yb - ya) * TAU, ax, ay


def draw_rigid(img, u, sd, sc, fix):
    corners, (tx, ty), tail, ax, ay = sprite_local(u, sd)
    du = DASH_DU * 0.5
    yc, xc, hw = road_y(u), road_cx(u, sc), road_off(u)
    dx = road_cx(u + du, sc) - road_cx(u - du, sc)
    dy = road_y(u + du) - road_y(u - du)
    dhw = road_off(u + du) - road_off(u - du)
    if fix:      # 只补"弯"比"直"多出来的那一段
        rot = math.atan2(-(dx + sd * dhw), dy) - math.atan2(-(sd * dhw), dy)
    else:        # 旧：直接套中心线弯角
        rot = math.atan2(-dx, dy)
    ct, st = math.cos(rot), math.sin(rot)
    ox, oy = xc + sd * hw, yc

    def xf(p):
        ux, vy = p[0] - ax, p[1] - ay
        return (ox + ux * ct - vy * st, oy + ux * st + vy * ct)

    mx = (corners[0][0] + corners[1][0]) * 0.5
    my = (corners[0][1] + corners[1][1]) * 0.5
    ex = corners[0][0] - corners[1][0]
    ey = corners[0][1] - corners[1][1]
    for i in range(0):
        t0, t1 = i / 6.0, (i + 1) / 6.0
        s0, s1 = 1.0 - 0.55 * t0, 1.0 - 0.55 * t1
        p0 = (mx + tx * tail * t0 - ex * 0.5 * s0, my + ty * tail * t0 - ey * 0.5 * s0)
        p1 = (mx + tx * tail * t0 + ex * 0.5 * s0, my + ty * tail * t0 + ey * 0.5 * s0)
        p2 = (mx + tx * tail * t1 + ex * 0.5 * s1, my + ty * tail * t1 + ey * 0.5 * s1)
        p3 = (mx + tx * tail * t1 - ex * 0.5 * s1, my + ty * tail * t1 - ey * 0.5 * s1)
        a = int(10 + 90 * (1.0 - t1) ** 2)
        poly(img, [xf(p) for p in (p0, p1, p2, p3)], (184, 199, 216, a))
    poly(img, [xf(p) for p in corners], (245, 247, 250, 255))


def draw_bent(img, u, sd, sc, seg=10):
    du = DASH_DU * 0.5
    u0, u1 = u - du, u + du
    left, right = [], []
    for i in range(seg + 1):
        uu = u0 + (u1 - u0) * i / seg
        x, y = road_cx(uu, sc) + sd * road_off(uu), road_y(uu)
        x2 = road_cx(min(1.0, uu + 0.008), sc) + sd * road_off(min(1.0, uu + 0.008))
        y2 = road_y(min(1.0, uu + 0.008))
        tl_ = math.hypot(x2 - x, y2 - y) or 1.0
        nx, ny = (y2 - y) / tl_, -(x2 - x) / tl_
        ww = half_w(uu)
        left.append((x + nx * ww, y + ny * ww))
        right.append((x - nx * ww, y - ny * ww))
    poly(img, left + right[::-1], (245, 247, 250, 255))
    # 拖尾：从远端沿路径继续往外铺
    for i in range(0):
        t1 = (i + 1) / 6.0
        uu = max(DASH_UMIN, u0 - 0.022 * t1)
        x, y = road_cx(uu, sc) + sd * road_off(uu), road_y(uu)
        x2 = road_cx(min(1.0, uu + 0.008), sc) + sd * road_off(min(1.0, uu + 0.008))
        y2 = road_y(min(1.0, uu + 0.008))
        tl_ = math.hypot(x2 - x, y2 - y) or 1.0
        nx, ny = (y2 - y) / tl_, -(x2 - x) / tl_
        ww = half_w(uu) * (1.0 - 0.55 * (i / 6.0))
        a = int(10 + 90 * (1.0 - t1) ** 2)
        px, py = road_cx(u0, sc) + sd * road_off(u0), road_y(u0)
        poly(img, [(x + nx * ww, y + ny * ww), (x - nx * ww, y - ny * ww),
                   (px - nx * ww, py - ny * ww), (px + nx * ww, py + ny * ww)],
             (184, 199, 216, a))


def frame(sc, scroll, mode):
    img = Image.new("RGBA", (W * SCALE, W * SCALE), (6, 6, 8, 255))
    path_dots(img, sc)
    for u in dash_us(scroll):
        for sd in (-1, 1):
            if mode == "old":
                draw_rigid(img, u, sd, sc, fix=False)
            elif mode == "new":
                draw_rigid(img, u, sd, sc, fix=True)
            else:
                draw_bent(img, u, sd, sc)
    hx = CX + sc * HX_MAX
    glow = Image.new("RGBA", img.size, (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    for ww, hh, col in ((75, 9, (255, 24, 40, 70)), (55, 5, (255, 24, 40, 130)),
                        (26, 2, (255, 240, 245, 235))):
        gd.ellipse([(hx - ww) * SCALE, (HORIZON_Y - hh) * SCALE,
                    (hx + ww) * SCALE, (HORIZON_Y + hh) * SCALE], fill=col)
    img = Image.alpha_composite(img, glow).convert("RGB").resize((W, W), Image.LANCZOS)
    ImageDraw.Draw(img).text((10, 8), {"old": "1 old", "new": "2 new", "bent": "3 bent 10seg"}[mode],
                             fill=(150, 160, 175))
    return img


if __name__ == "__main__":
    outs = [frame(1.0, 0.42, m) for m in ("old", "new", "bent")]
    sheet = Image.new("RGB", (W * 3, W), (0, 0, 0))
    for i, im in enumerate(outs):
        sheet.paste(im, (i * W, 0))
    out_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build")
    os.makedirs(out_dir, exist_ok=True)
    out = os.path.join(out_dir, "road_sim.png")
    sheet.resize((W * 6, W * 2), Image.LANCZOS).save(out)
    print("saved " + out)
