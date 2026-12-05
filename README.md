# ESP32 Apps

ESP32 平台上跑的应用、UI 前端与配套资源集合。每个应用一个子目录，自带独立 README。

## 应用列表

| 目录 | 说明 | 目标硬件 | 状态 |
| --- | --- | --- | --- |
| [`selector`](./selector) | 多 app 启动器（常驻 `factory`）：斜向渐变界面 + 顶部状态栏（Wi-Fi / SNTP 时间 / AXP2101 电量）、设置页（Wi-Fi + 存储用量）、拖动/点击手势判定、选中镜像写入 `ota_0` | Waveshare ESP32-S3-Touch-AMOLED-1.75C | 可用 |
| [`xiaozhi`](./xiaozhi) | 小智语音助手（ESP-IDF 原生 C，`esp_xiaozhi` + 板级 BSP）：会话状态机、共享表情包（storage 里的图片表情 + 播报换帧/眨眼）、共享 CJK 字库、selector 同款渐变背景、长按 BOOT 回 selector | Waveshare ESP32-S3-Touch-AMOLED-1.75C | **0.1.8 已进镜像库** |
| [`xiaozhi-ui`](./xiaozhi-ui) | ESP-Brookesia **v0.8** 运行时（JavaScript）应用的"小智"语音助手前端：状态显示、Start/Stop、对话文本、BOOT 键手势 | ESP32-S3 + CO5300 AMOLED 466×466（Waveshare ESP32-S3-Touch-AMOLED-1.75C 实测） | 可用，临时适配 v0.8（被上面的原生版取代） |
| [`ride-gmeter`](./ride-gmeter) | 骑行加速度指示器（ESP-IDF 原生 C）：QMI8658 去重力 + 滤波 + 零偏标定，圆形屏幕气泡界面 + 串口数据流 | Waveshare ESP32-S3-Touch-AMOLED-1.75C（板载 QMI8658） | 阶段二可用（气泡界面） |
| [`watch`](./watch) | 多功能怀表（ESP-IDF 原生 C）：圆形表盘 + 秒表（圈速），NVS 恢复 + SNTP 校时，滑动翻页与 BOOT 键双操作 | Waveshare ESP32-S3-Touch-AMOLED-1.75C | 可用（表盘 + 秒表） |
| [`music`](./music) | 音乐播放器 / DLNA 投屏音箱（ESP-IDF 原生 C）：本地 WAV + 手机投屏（MP3/FLAC/SQ），三段流水（net → decode → i2s）+ 512 KB 抖动缓冲；界面为圆周 48 针律动（1024 点 FFT）+ 边缘进度弧 | Waveshare ESP32-S3-Touch-AMOLED-1.75C | **0.1.0 已进镜像库** |
| [`plane`](./plane) | 长空 · 体感避障飞机（ESP-IDF 原生 C）：QMI8658 互补滤波取俯仰/滚转（相对姿态 + 握姿校准，200 Hz 采样 / 60 Hz 逻辑），飞机在圆屏内移动，障碍只从前半圆落下、互撞销毁，越过后半圆计分；单透明层自绘 + 整页宽纵向窄带脏区 | Waveshare ESP32-S3-Touch-AMOLED-1.75C | **0.1.0 已进镜像库（60 fps 版），待手感与拖影确认**（[设计文档](./docs/plane-game-design.md)） |

## 目录约定

- 一个应用一个子目录，目录名用小写加连字符
- 子目录内必须有 `README.md`，写明构建方式、集成方式和已知问题
- `build/` 是否入库由各应用决定：`xiaozhi-ui` 刻意入库，因为 ESP-Brookesia 在 CMake 配置阶段直接 `file(COPY)` 该目录，不会自动调用 `npm run build`
- 不提交 `node_modules/`、`dist/`、`*.bpk`
- 所有应用共用 `partitions/fleet.csv`（镜像切换方案的唯一分区表），不要各自维护
- 应用必须链接 `components/boot_switch`，否则进入应用后无法回到启动选择器
- **背景渐变一律用 `components/ui_bg`**（`ui_bg_apply(obj)`）：30° 斜向渐变图，
  selector 与各 app 共用同一份实现，别在 app 里再写一套
- **中文字库一律用 `components/cjk_font`**（字库文件在 storage 分区，
  由 `tools/pack_storage.ps1` 打包）：`cjk_font_init()` +
  `cjk_font_or(px, &lv_font_montserrat_XX)`。不要在 app 里再 `EMBED_FILES`
  一份 2 MB 字库，也不要依赖 LVGL 内置的 1195 字 CJK 字库（缺字会显示方块）
- **拟人形象/表情一律用 `components/face_avatar`**（素材在 `storage_src/faces/`，
  由 `tools/pack_storage.ps1` 转成 `face-*.bin` 进 storage）：
  `face_avatar_init()` + `face_avatar_get(FACE_AVATAR_XXX)`。别在 app 里各存一套
  表情图，也别为它启用 PNG 解码器（转换在 PC 上做，固件只读裸像素）
- **网络图片一律用 `components/remote_image`**（DLNA 专辑封面就靠它）：
  `remote_image_init(96)` + `remote_image_load(url)` 异步拉取，自己低优先级任务里
  `esp_http_client` 下载 + JPEG 解码成 RGB565，界面侧只 `remote_image_get()` 取快照。
  别在 app 里同步下载/解码（会顶住音频与界面），也别另外引 PNG 解码器
- **应用固件必须进 selector 镜像库，禁止用 `idf.py flash` 直接烧**：
  `idf.py flash` 固定写 `0x20000`，那里是 selector，覆盖后长按 BOOT 回不到选择器
  （旧 app 跑在 factory 上还会被 `boot_switch` 误判为「已在 selector」而忽略按键）。
  正确流程见 [`docs/multi-app-image-management.md`](./docs/multi-app-image-management.md)：
  `storage_src/app-<id>-<版本>.bin` → `tools/pack_storage.ps1 -Flash` → 从 selector 启动

## 设计文档

- [多 app 镜像管理方案](./docs/multi-app-image-management.md)：为什么不做 Brookesia 融合、分区表布局、镜像库结构、启动切换流程
- [music app 开发过程](./docs/music-app-development.md)：DLNA 投屏链路拆解、圆周律动实现、音画同步的取样点问题、振幅映射调参
- [plane 体感避障飞机方案](./docs/plane-game-design.md)：倾斜控制（相对姿态 + 握姿校准）、障碍生成与计分的几何证明、圆屏逐帧脏区预算、里程碑与调参表

## 相关仓库

- ESP-Brookesia 固件工程（提供 `super` 系统、运行时与 `System::dispatch_app_action()` 等原生能力）
- 固件侧的踩坑记录：`examples/system/super/DEVELOPMENT_NOTES.md`
