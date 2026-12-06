# 长空（plane）· 体感避障飞机

圆屏（466×466）上的俯视躲避小游戏：**倾斜屏幕**让飞机在圆内移动，躲开从
机头方向（屏幕上半圆）落下的障碍；障碍从机尾方向离开就算躲过一个，撞上即结束。

- 目标硬件：Waveshare ESP32-S3-Touch-AMOLED-1.75C
- 镜像 id：`plane`，版本 `0.1.0`
- 设计文档：[`docs/zh/plane-game-design.md`](../../docs/zh/plane-game-design.md)

| 准备开始 | 校准 | 游戏中 | 结束 |
| --- | --- | --- | --- |
| <img src="screenshot-device.jpg" width="185"> | <img src="screenshot-2-device.jpg" width="185"> | <img src="screenshot-3-device.jpg" width="185"> | <img src="screenshot-4-device.jpg" width="185"> |

## 玩法

| 阶段 | 说明 |
|---|---|
| 校准 | 开局采 700 ms 均值定中性点；`pitch` 不在 20°~70° 会提示调整握姿，不开始 |
| 倒计时 | 3、2、1 |
| 游戏中 | 机头永远指屏幕 12 点；障碍只从上半圆进、速度方向 90°±30°，同屏最多 5 个 |
| 计分 | 障碍从下半圆离场 +1；与另一个障碍互撞则双方消失、**不计分** |
| 结束 | 撞机后冻结场景，点一下屏幕重开（400 ms 防抖） |

- 倾斜方向：**屏幕压平 → 飞机向前（上）**，**右边缘压低 → 飞机向右**。
  如果实机方向相反，翻 `plane_config.h` 里的 `PLANE_ROLL_SIGN` / `PLANE_PITCH_SIGN`。
- 长按 BOOT 3 s 回 selector（任何状态都有效）。
- IMU 不可用时自动降级为**手指拖动**，方便在没有 IMU 的板子上调参数。

## 目录

```
plane/
├── CMakeLists.txt          project(plane VERSION 0.1.0)
├── partitions.csv          与 partitions/fleet.csv 一致（各 app 各存一份）
├── sdkconfig.defaults      32MB Flash / Octal PSRAM / 16 行 flush / LVGL 60fps
└── main/
    ├── main.c              NVS → boot_switch → IMU → 显示 → 字库 → 界面
    ├── plane_config.h      所有可调参数（手感先改这里）
    ├── plane_imu.c/.h      QMI8658 200 Hz 采样 + 互补滤波 → {roll, pitch}
    ├── plane_game.c/.h     纯逻辑：状态机 / 生成 / 碰撞 / 计分（不碰 LVGL）
    └── plane_ui.c/.h       LVGL 自绘 + 整页宽窄带脏区 + 结束面板 + 触摸兜底
```

## 构建与发布

命令都在**仓库根目录**执行：

```powershell
cd apps\plane
idf.py build
```

**不要 `idf.py flash`**（会覆盖 0x20000 的 selector）。发布走镜像库：

```powershell
copy build\plane.bin ..\..\assets\app-plane-0.1.0.bin
..\..\tools\pack_storage.ps1 -Flash -Port COM3
```

图标流水线：`assets/_source/icon-plane.png`（1254² 原图）
→ `tools/prep_tiles.ps1` → `assets/icon-plane@132.png`（396²）
→ `pack_storage.ps1` → storage 分区里的 `icon-plane.bin`。

## 手感调参（`plane_config.h`）

| 现象 | 先动哪个 |
|---|---|
| 不动时飞机自己飘 | 加大 `PLANE_TILT_DEAD_DEG`（1.5 → 2.0） |
| 要倾很多才动 / 一动就飞出去 | 调 `PLANE_TILT_FULL_ROLL/PITCH`（16/18）或 `PLANE_TILT_GAMMA`（1.3） |
| 跟手还是有延迟 | 降 `PLANE_TILT_GAMMA`（1.3 → 1.1）或提 `PLANE_V_MAX`；再不行把 `PLANE_TICK_MS` 降到 8（125 Hz） |
| 前后太费手腕 | 降 `PLANE_V_MAX`（260）或收 `PLANE_TILT_FULL_PITCH`（18 → 16），不要加深死区 |
| 太难 / 太闲 | 调 `PLANE_SPAWN_MS_START/STEP`、`PLANE_OBS_SPEED_START/STEP` |

串口每秒一行 `att pitch=.. roll=..`，用来确认轴向与正负号。

## 渲染上的两条硬规矩

这块屏（CO5300 + QSPI + partial 模式）对**局部窗口写入**很挑，顺序错了就是拖影/失真，改绘制或脏区代码时先看这两条：

1. 脏区只用**整页宽 × 纵向窄带**，绝不用贴着实体的小矩形；判重要带上横向位置，否则纯横向平移会被判成"没变"而不重绘。
2. 改任何文本（分数、倒计时、提示）都要走 `label_set_str()`：**先按整页宽标带，再改文本**。顺序反了窄框会独立成一次窄窗口写入，数字就会被写成半新半旧的"扯动"样子。

细节与踩坑过程见 [设计文档 6.2 节](../../docs/zh/plane-game-design.md)。
