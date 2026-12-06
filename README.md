# esp32-fleet

**app 不再是"刷进板子的固件"，而是"装进板子的一个包"。**

English: [`docs/en/README.md`](docs/en/README.md)

一块 ESP32-S3 圆屏（Waveshare ESP32-S3-Touch-AMOLED-1.75C，466×466）上跑：

- **一个常驻启动器**（selector，写在 `factory` 分区，永远不被覆盖）——斜向渐变界面、顶部状态栏（Wi-Fi / 时间 / 电量）、设置页；
- **任意数量、任意大小的 app**——每个 app 是独立的 ESP-IDF 工程，编译产物放进 21MB 的 SPIFFS **镜像库**（`storage` 分区），在 selector 里点一下，装完就启动（700KB 的 app 约 2~3 秒）；
- **A/B 双运行槽**——来回切最近用过的两个 app 只重写 otadata（几个字节），不产生擦写；
- **长按 BOOT 3 秒**永远能回到 selector，坏固件还有连续启动失败自动回退。

换 app 不用重新编译、不用连电脑、不用 `idf.py flash`。

<img src="platform/selector/screenshot-device.jpg" width="340">

上电第一屏就是 selector：顶部状态栏（Wi-Fi / 时间 / 电量）+ 镜像库里的 app 磁贴（右下角是设置）。

## 硬件

| 项 | 值 |
| --- | --- |
| 板卡 id | `esp32s3-amoled175` |
| 型号 | Waveshare ESP32-S3-Touch-AMOLED-1.75C |
| 芯片 | ESP32-S3R8（8MB PSRAM Octal / 32MB Flash） |
| 屏幕 | CO5300 AMOLED 466×466 圆屏，QSPI |
| 触摸 | CST9217（I2C 0x5A） |
| IMU | QMI8658（I2C 0x6B） |
| 音频 | ES8311 输出 + ES7210 麦克风 |

这些是**事实**，只写在 [`boards/esp32s3-amoled175/board.json`](boards/esp32s3-amoled175/board.json) 里，
其余地方（文档、脚本、技能）一律引用它，不重复写数字。

## 目录

```
platform/selector/        常驻启动器（写 factory，2MB）
apps/<id>/                每个 app 一个独立 ESP-IDF 工程 + app.json
boards/<board-id>/        board.json：芯片/屏幕/按键/BSP 组件等事实
components/               共享组件（boot_switch / cjk_font / ui_bg / audio_player ...）
partitions/fleet.csv      唯一分区表（32MB 布局）
assets/                   镜像库素材：app-*.bin、图标、字库、表情
tools/aictl.py            工具链唯一入口（Python，跨平台）
tools/*.ps1               Windows 便捷封装（烧录/打包/抓日志）
docs/contract/            app 与 board 的 JSON Schema
docs/zh/ docs/en/         设计文档与踩坑记录
examples/hello-app/       最小可安装 app（aictl new 的模板）
labs/                     未纳入 v1 的历史工程（music）
```

## 上手

前提：装好 ESP-IDF **6.1**（组件声明要求 `idf >= 5.5`），并 source 过它的环境脚本。

```bash
git clone https://github.com/kevinjs/esp32-fleet.git
cd esp32-fleet
python tools/aictl.py doctor          # 环境自检：IDF_PATH / esptool / 分区表一致性
python tools/aictl.py apps            # 看有哪些 app
```

构建并直接写运行槽（**调试用，不进镜像库**）：

```bash
python tools/aictl.py build dash
python tools/aictl.py deploy dash --slot 0 --port COM3     # Linux: /dev/ttyACM0
```

发布进镜像库（**用户视角的安装流程**）：

```bash
cp build/esp32s3-amoled175/dash.bin assets/app-dash-0.1.10.bin
python tools/aictl.py pack --flash --port COM3
# 然后在设备上从 selector 点选安装
```

Windows 用户可以用 `tools\pack_storage.ps1 -Flash`、`tools\flash_app.ps1`，两者与 `aictl` 行为一致
（`aictl` 的偏移和上限都从 `partitions/fleet.csv` 解析，不写死）。

## 应用

下面每张预览里**屏幕上显示的画面都是设备真实渲染的**：固件把 LVGL 渲染出的这一帧从串口吐出来，
`tools/shot.py` 解成 466×466 PNG（见 [`components/screen_dump`](components/screen_dump)），
再由 `tools/device_mock.py` 取内切圆贴进设备外观照——截图画布是正方形，四角在圆屏上不存在。

| id | 预览 | 说明 | 状态 |
| --- | --- | --- | --- |
| [`dash`](apps/dash) | <img src="apps/dash/screenshot-device.jpg" width="112"> | 车载动态仪表：路面/地平线随横摆变化，外环六段随加速度呼吸，IMU 200Hz + Mahony 姿态 | 实验 |
| [`gmeter`](apps/gmeter) | <img src="apps/gmeter/screenshot-device.jpg" width="112"> | 骑行加速度计：去重力 + 滤波 + 零偏标定，圆屏双极性气泡 | 稳定 |
| [`watch`](apps/watch) | <img src="apps/watch/screenshot-device.jpg" width="112"> | 多功能怀表：指针表盘 + 秒表 + 倒计时，SNTP 校时 | 稳定 |
| [`game`](apps/game) | <img src="apps/game/screenshot-device.jpg" width="112"> | 音乐 + 律动弹球：一个进程两页，切页不断音 | 实验 |
| [`plane`](apps/plane) | <img src="apps/plane/screenshot-device.jpg" width="112"> | 长空：IMU 俯仰/滚转控制的竖版躲避小游戏 | 实验 |
| [`xiaozhi`](apps/xiaozhi) | <img src="apps/xiaozhi/screenshot-device.jpg" width="112"> | 小智语音助手：原生 ESP-IDF + WebSocket 对话 + 表情动画 | 稳定 |
| [`selector`](platform/selector) | <img src="platform/selector/screenshot-device.jpg" width="112"> | 常驻启动器（写在 `factory`，永远不被覆盖） | 稳定 |
| [`labs/music`](labs/music) | — | 历史上的独立音乐 app，已被 `game` 的音乐页取代 | 归档 |

多屏的 app 在各自目录下还有 `screenshot-2-device.jpg`、`screenshot-3-device.jpg`…，逐屏都截到了；
翻页靠串口注入真实触摸（`c X Y` 点按、`d X Y DX DY N` 滑动，见 `components/screen_dump`），
不需要给 app 加调试代码。原始的方形截图 `screenshot*.png` 也留在原地。

## 加一个自己的 app

```bash
python tools/aictl.py new my-app --name "我的应用"
python tools/aictl.py check my-app
```

生成的结构见 [`examples/hello-app`](examples/hello-app)。三个硬要求：

1. **`app.json`**——契约（id / 版本 / 需要的板级能力）。`aictl check` 会校验它和目录名、
   `CMakeLists.txt` 的 `project()`、分区表副本、BSP 依赖是否一致，任一项不符直接失败。
2. **必须链接 `components/boot_switch`** 并在最前面 `boot_switch_init()`；
   首帧出来之后 `boot_switch_mark_boot_ok()`。不链接就回不到 selector。
3. **`partitions.csv` 必须是 `partitions/fleet.csv` 的逐字节副本**——分区表只有一份真源，
   `aictl check` 会对比哈希。

## 共享组件：别各写一套

| 组件 | 用途 |
| --- | --- |
| `boot_switch` | 长按 BOOT 回 selector + 连续启动失败回退（**必选**） |
| `ui_bg` | 30° 斜向渐变背景，selector 与各 app 共用同一张 PSRAM 图 |
| `cjk_font` | 中文字库（2MB，放 storage 分区，`cjk_font_or(px, &montserrat_XX)`） |
| `face_avatar` | 拟人表情（PC 上转成裸像素，固件不开 PNG 解码器） |
| `remote_image` | 异步下载 + JPEG 解码（专辑封面） |
| `audio_player` / `music_ui` | 三段流水 + 512KB 抖动缓冲 / 播放器界面 |
| `tap_gesture` | 点击/滑动判定（分页手势） |
| `app_settings` / `wifi_config` | 跨 app 的亮度设置与配网凭证（存同一份 NVS） |

## 必须知道的四个坑

1. **永远不要 `idf.py flash`。** 它固定写 `0x20000`，那里是 selector；覆盖后长按 BOOT 也回不去。
   烧 app 只有 `aictl deploy`（或 `tools/flash_app.ps1`）。
2. **设备从哪个槽启动由 `otadata` 决定。** `ota_seq` 奇→`ota_0`、偶→`ota_1`。
   只写 `ota_0` 而设备当前在 `ota_1`，"刷成功了"却完全不生效——`aictl verify --port` 会直接告诉你
   每个槽里是什么版本、otadata 选了谁。
3. **分区表有三处副本**（`partitions/fleet.csv`、各 app 的 `partitions.csv`、脚本里的偏移）。
   脚本已改成运行时解析，只剩 app 里的副本靠 `aictl check` 卡住漂移。
4. **一次 flush 的脏区数量超过 `LV_INV_BUF_SIZE`（32）会退化成逐块写入**，
   表现为整圈元素重影。要么把脏区合并（整页宽 × 纵向窄带），要么减少每帧脏区数。

## 文档

- [多 app 镜像管理方案](docs/zh/multi-app-image-management.md)：分区布局、镜像库结构、启动切换流程、
  为什么没走 Brookesia 融合（短版本在 [`platform/selector/README.md`](platform/selector/README.md)）
- [plane 体感避障飞机](docs/zh/plane-game-design.md)：倾斜控制、障碍与计分的几何证明、逐帧脏区预算
- [music app 开发记录](docs/zh/music-app-development.md)：DLNA 投屏链路、圆周律动、音画同步
- [English overview](docs/en/README.md)：同一套东西的英文简介
- 契约：[`docs/contract/app.schema.json`](docs/contract/app.schema.json)、[`board.schema.json`](docs/contract/board.schema.json)

## 许可

[MIT](LICENSE)。`components/` 下的托管依赖（LVGL、Waveshare BSP 等）按各自许可。
