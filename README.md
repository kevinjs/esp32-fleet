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

## 架构

一句话：**没有容器，只有"换固件"**。selector 是一个常驻的小固件，负责列出镜像库里的 app、
把它们写进运行槽、然后重启；每个 app 是完整的 ESP-IDF 工程，运行时不与任何东西共享地址空间。

<img src="docs/diagrams/layers.svg" width="100%">

三层职责很清楚：

| 层 | 是什么 | 谁负责 |
| --- | --- | --- |
| 应用层 | 7 个 app，各自一个 ESP-IDF 工程、一个 `.bin` | `apps/<id>/` |
| 平台层 | selector：扫描镜像库、装 app、切槽、设置页 | `platform/selector/` |
| 数据层 | 21MB SPIFFS 镜像库：app 镜像、图标、中文字库、表情、音频 | `assets/` → `storage` 分区 |

共享组件（`components/`）是**源码级**共享，不是运行时插件：每个 app 编译时各自把需要的组件
链接进自己的固件。所以 app 之间唯一的运行期耦合面就是 `storage` 里的数据（同一份 2MB 中文字库
只存一次，不用每个固件各带一份）。

### Flash 布局

<img src="docs/diagrams/flash-map.svg" width="100%">

| 分区 | 偏移 | 大小 | 用途 |
| --- | --- | --- | --- |
| `nvs` | `0x9000` | 24KB | 标定零偏、Wi-Fi 凭证、音量/亮度（selector 与 app 共用） |
| `phy_init` | `0xF000` | 4KB | 射频校准 |
| `otadata` | `0x10000` | 8KB | 启动槽选择（**只有 `aictl setboot` 会写**） |
| `factory` | `0x20000` | 2MB | selector，永远不被覆盖 |
| `ota_0` | `0x220000` | 3MB | 运行槽 A |
| `ota_1` | `0x520000` | 3MB | 运行槽 B |
| `storage` | `0x820000` | 21MB | SPIFFS 镜像库 |

表尾还有 1MB 未分配。`nvs` 的偏移和大小与历史布局一致，所以换分区表不会丢标定数据。
2MB / 3MB / 21MB 这三个数不是拍脑袋：selector 自己 1.3MB（2MB 够且留余量），最大的 app
（xiaozhi 2.1MB）留 30% 余量放进 3MB 槽，剩下的全给镜像库（按 0.7MB 一个 app 能放约 25 个）。

### 启动决策

<img src="docs/diagrams/boot-flow.svg" width="100%">

bootloader 只看 `otadata` 里的 `ota_seq`：`index = (seq - 1) % 2`，**奇数 → `ota_0`，偶数 → `ota_1`**，
空或 CRC 无效就回落到 `factory`。注意它**不经过 `factory`**——直接跳槽，所以"回选择器"的能力
不能指望 selector，必须在 app 内部，这就是 `components/boot_switch` 存在的原因：

- 每次启动 `tries++`，UI 首帧出来后 `boot_switch_mark_boot_ok()` 清零；
- 连续失败达到上限 → 擦 `otadata` → 重启回 selector（不会变砖）；
- 运行中长按 BOOT 3 秒 → 同样擦 `otadata` 重启。
- 上电时按住 BOOT 不行：GPIO0 是 download strap，会直接进 ROM 下载模式。

### 装一个 app 的过程

<img src="docs/diagrams/install-flow.svg" width="100%">

关键实现（`platform/selector/main/image_install.c`）：

- 先读镜像头的 `esp_app_desc_t`，校验 `magic_word`，不是合法 app 就原地报错；
- 拿**编译期写进描述符的 `app_elf_sha256`** 跟两个槽里已有的镜像比对：命中就只切启动分区
  （< 1 秒），不命中才整包写（1.7~2.1MB，10~20 秒）。用 elf 摘要而不是版本号，是因为
  同一版本重编译两次 sha 会变、手动烧过别的 app 也能正确识别；
- 目标槽选"当前没在启动"的那个，保留 A/B 语义；写入按 32KB 一块（每次 `esp_ota_write` 都会
  关闭 flash cache，4KB 一块会让 CPU 一直停摆）；
- 大小超过槽容量直接报错，不会写到一半失败；中途失败 `esp_ota_abort`，槽里的旧镜像不受影响。

### 一个 app 的结构

```
apps/watch/
├── CMakeLists.txt          project(watch VERSION 0.2.4) + EXTRA_COMPONENT_DIRS → ../../components
├── app.json                id / version / 需要的板级能力（aictl 用它做契约校验与打包）
├── partitions.csv          与 partitions/fleet.csv 逐字节一致（aictl check 用 sha256 卡住）
├── sdkconfig.defaults      CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv" + 组件开关
├── main/
│   ├── CMakeLists.txt      idf_component_register(... REQUIRES boot_switch cjk_font ui_bg ...)
│   ├── idf_component.yml   waveshare/esp32_s3_touch_amoled_1_75c（BSP，含 LVGL 9）
│   └── main.c              app_main()：boot_switch_init → UI → mark_boot_ok → 空闲循环
└── README.md               截图、参数、踩坑
```

三个硬要求（`aictl check` 会逐一验证）：

1. **`app.json`** 与目录名、`CMakeLists.txt` 里的 `project()`、分区表副本三者自洽；
2. **链接 `components/boot_switch`** 并在 UI 首帧后调 `boot_switch_mark_boot_ok()`，否则这个 app
   进去就出不来（没有 PC 的情况下）；
3. **`partitions.csv` 必须与 `partitions/fleet.csv` 完全一致** —— 一份事实来源，靠哈希守住漂移。

启动顺序（以 watch 为例）：`nvs_flash_init` → `boot_switch_init`（尽早，保证 UI 挂了也能长按返回）
→ `wifi_config_autoconnect`（共享 NVS 里的凭证）→ 各 app 自己的初始化 → 建 UI →
套用 selector 里存的亮度 → `boot_switch_mark_boot_ok()` → 空闲循环。

### 从源码到设备

| 阶段 | 命令 | 产物 |
| --- | --- | --- |
| 建工程 | `aictl new my-app` | `apps/my-app/`（从 `examples/hello-app` 生成） |
| 校验 | `aictl check` | 契约与分区表一致性，失败退出码 1，可当 CI 门禁 |
| 编译 | `aictl build all` | `build/esp32s3-amoled175/<id>.bin` |
| 调试烧录 | `aictl deploy <id> --slot 0` + `setboot 0` | 直接写运行槽，绕过镜像库 |
| 发布打包 | `cp <id>.bin assets/app-<id>-<ver>.bin` → `aictl pack --flash` | 21MB SPIFFS 镜像写进 `storage`（约 80s） |
| 上机安装 | 设备上点磁贴 | selector 写槽 + 切 otadata |
| 排查 | `aictl verify --port COM3` | 回读 otadata 与每个槽的 project/版本/编译时间/elf 摘要 |

`aictl` 每次运行都重新解析 `partitions/fleet.csv`，偏移和上限不写死在脚本里——改布局不会
悄悄让工具和固件对不上。

### 为什么不是 Brookesia 的 app 容器

见 [`platform/selector/README.md`](platform/selector/README.md#为什么是-selector而不是基于-brookesia-扩-app)：
整包 8.5MB 装不进 2MB 的 factory、binding 异步多 2~10ms、声明式 arc 没有起止角、
实时仪表需要独占时基。完整论证在 [`docs/zh/multi-app-image-management.md`](docs/zh/multi-app-image-management.md) 第 2 节。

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
| [`kodictl`](apps/kodictl) | — | Kodi 遥控器：mDNS 发现局域网 Kodi，JSON-RPC 控制播放、音量与导航 | 实验 |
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

**架构图**（`docs/diagrams/`，SVG 手写，可改）：[分层结构](docs/diagrams/layers.svg)、
[Flash 布局](docs/diagrams/flash-map.svg)、[启动决策](docs/diagrams/boot-flow.svg)、
[安装时序](docs/diagrams/install-flow.svg)。项目海报：[SVG](docs/poster.svg) / [PNG](docs/poster.png)。

- [多 app 镜像管理方案](docs/zh/multi-app-image-management.md)：分区布局、镜像库结构、启动切换流程、
  为什么没走 Brookesia 融合（短版本在 [`platform/selector/README.md`](platform/selector/README.md)）
- [plane 体感避障飞机](docs/zh/plane-game-design.md)：倾斜控制、障碍与计分的几何证明、逐帧脏区预算
- [music app 开发记录](docs/zh/music-app-development.md)：DLNA 投屏链路、圆周律动、音画同步
- [发版规则](docs/zh/release.md)：版本号怎么加、产物清单、哪些 bin 刷完就能用、上传流程
- [English overview](docs/en/README.md)：同一套东西的英文简介
- 契约：[`docs/contract/app.schema.json`](docs/contract/app.schema.json)、[`board.schema.json`](docs/contract/board.schema.json)

## 许可

[MIT](LICENSE)。`components/` 下的托管依赖（LVGL、Waveshare BSP 等）按各自许可。
