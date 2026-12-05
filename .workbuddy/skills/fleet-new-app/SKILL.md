---
name: fleet-new-app
description: 在这套工程里新建一个能进镜像库的 ESP32 app（用户说"加个应用/写个新 app/新增功能页"时使用），或用 aictl 校验、构建某个 app。
---

# 新建 app

## 别从零手写

```bash
python tools/aictl.py new <id> --name "显示名"
python tools/aictl.py check <id>
```

`new` 把 `examples/hello-app` 复制成 `apps/<id>/`，并改好 `app.json`、`project(<id> VERSION x.y.z)`、
日志 TAG、`partitions.csv` 副本。手工创建时必须保证这四件事一致，否则 `check` 会失败：

1. `app.json.id` == 目录名 == `CMakeLists.txt` 的 `project(...)`；
2. `partitions.csv` 是 `partitions/fleet.csv` 的逐字节副本（`cp partitions/fleet.csv apps/<id>/partitions.csv`）；
3. `main/idf_component.yml` 依赖 `board.json` 里的 `bsp.component`（版本用 `bsp.version`）；
4. `app.json.requires` 里的每一项都在板卡 `capabilities` 里（用 `aictl matrix` 先看）。

## 代码必须遵守的运行时约定

- **`boot_switch_init()` 放在最前面**（NVS 之后、显示之前）。不链接 `components/boot_switch`，
  进了 app 就回不到 selector。
- 首帧出来之后调 **`boot_switch_mark_boot_ok()`**，否则连续 3 次冷启动会被自动踢回 selector。
- 中文字库用 `components/cjk_font`（`cjk_font_or(px, &lv_font_montserrat_XX)`），**不要**自己
  `EMBED_FILES` 一份 2MB 字库，也**不要**依赖 LVGL 内置的 1195 字 CJK 字库（缺字显示方块）。
- 背景渐变用 `components/ui_bg`，表情用 `components/face_avatar`，网络图用 `components/remote_image`。
  这些组件存在的唯一理由就是"别再写第二份"。

## 界面尺寸

屏幕是 **466×466 圆屏**，不是方的。安全区按半径 233 算，四角是切掉的；
可点区域别贴边（触摸在边缘容易丢）。具体尺寸从 `boards/<id>/board.json` 的
`display.resolution` 与 `geometry` 取，不要抄数字。

## 脏区预算（踩过的坑）

LVGL 一次 flush 的脏区数超过 `LV_INV_BUF_SIZE`（默认 32）时会退化成逐块写入，
表现为整屏元素重影/抽动。动画元素多的时候**合并脏区**：整页宽 × 纵向窄带，
并把纵向端点对齐 `UI_FLUSH_LINES`（48）的整数倍——`y1` 一变，所有窗口边界平移，
固定元素会上下抽 1~2px。

## 构建与验证

```bash
python tools/aictl.py build <id>        # 内部会先跑 check，失败直接不进编译
python tools/aictl.py deploy <id> --slot 0 --port <口>
```

构建成功标志只有一条：输出里出现 `Project build complete`。
ldgen 偶发 `IndexError` 时 `aictl build` 会自动重试（最多 5 次），连续失败才报 `E_BUILD`。
