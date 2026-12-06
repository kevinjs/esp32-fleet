# music（DLNA 投屏音箱 + 圆周律动可视化）

一个独立的原生 ESP-IDF app：既能播 `storage` 里的本地 WAV，也能当 DLNA 投屏接收端
（手机推 MP3/FLAC），用 `esp_audio_simple_dec` 解码后把 PCM 写进 ES8311 出声；
界面中央一圈 48 根针跟着频谱跳动，边缘是圆弧播放进度。与
`watch` / `ride-gmeter` / `xiaozhi` 平级，由 `selector` 装进 `ota_0` 启动，
长按 BOOT 3 秒回到选择界面。

现在是**双音源投屏音箱 + 圆周律动**：既能放 `storage` 里的本地 WAV，也能当
QQ 音乐/网易云的 DLNA 投屏接收端（MP3/FLAC，含 24 bit SQ），播放时屏幕中央一圈
48 根针跟着频谱跳动、屏幕边缘是圆弧进度条。

当前发布版：**0.1.0**（`assets/app-music-0.1.0.bin`，1,870,048 B，
sha256 前缀 `36364e6cac6f`）。版本号只体现在镜像库文件名里，代码里没有版本宏。
手机上投屏列表里的设备名是 **「乐乐酱的吧唧」**（`MUSIC_DLNA_NAME`）。
投屏时会把 DIDL 里的 `albumArtURI` 抓下来当专辑封面（见下方「界面」）。

> 开发过程（问题定位、取样点为什么搬到 I2S、振幅映射怎么调）记录在
> [`docs/zh/music-app-development.md`](../../docs/zh/music-app-development.md)。

## 结构

```
music/
├─ CMakeLists.txt          # 挂 ../components（boot_switch / cjk_font / ui_bg / app_settings / dlna_renderer / remote_image）
├─ partitions.csv          # fleet.csv 副本，方案 A 不改分区表
├─ sdkconfig.defaults      # 解码器裁剪 + esp-dsp 1024 点 + TCP 窗口
├─ flash_dev.ps1           # 调试用：写 ota_0 + 切启动分区（正式发布走镜像库）
├─ tools/
│  └─ gen_test_assets.py   # 生成 48 kHz 测试 WAV + selector 磁贴图标
└─ main/
   ├─ idf_component.yml    # BSP + esp_audio_codec + esp-dsp
   ├─ music_config.h       # 采样率 / 缓冲区 / 律动刷新周期 / 颜色 / BOOT GPIO
   ├─ main.c               # NVS + boot_switch + 界面 + 播放器 + DLNA
   ├─ music_player.c       # 双音源播放任务、FFT 频谱、I2S 喂数据任务
   ├─ music_dlna.c         # DLNA 胶水层（SOAP 回调 → 播放器命令队列）+ SNTP 校时
   └─ music_ui.c           # 渐变背景 + 圆周律动 + 专辑封面 + 曲目/状态 + 进度弧 + 播放键
```

## 音频通路

```
本地  storage:/music-*.wav                    DLNA 投屏 http://...（MP3/FLAC，含 24 bit）
          └─ fread 8 KB ─┐                        └─ esp_http_client_read 8 KB（支持 Range 拖动）
                         │                                      │
        music.net (prio 6, core 0) ── 128 KB 压缩流 ring ────────┘
                         └─► music.play (prio 5, core 0)：esp_audio_simple_dec_process
                                    └─ PCM（内部 RAM）── 512 KB PCM ring（PSRAM）
                                            └─► music.i2s (prio 7, core 0)：esp_codec_dev_write
                                                        └─ I2S ─► ES8311
```

read 与 decode 分两个任务，是因为 SQ 曲目读 8 KB 要 20~30 ms、解码 12 ms，
串行只剩 14% 余量，一次 70 ms 网络尖峰就打空 I2S；拆开后两者重叠。

| 项 | 值 |
| --- | --- |
| 本地格式 | 48000 Hz / 单声道 / 16 bit WAV（固定） |
| 投屏格式 | 跟随解码器（QQ 音乐 SQ 实测 48 kHz / 立体声 / 24 bit FLAC，44.1 kHz 也支持） |
| I2S | 标准模式，MCLK 12.288 MHz（256 × 48 kHz），与 xiaozhi 同一套 BSP 引脚 |
| 解码输出缓冲 | 32 KB，`MALLOC_CAP_INTERNAL`（FLAC 一帧实测要 24576 B） |
| PCM 抖动缓冲 | 512 KB，PSRAM，约 2.7 s 余量 |
| 开流预填充 | 320 KB / 最多 2.5 s，躲开 CDN 切歌预热期 |
| 任务 | `music.net` 6 / `music.play` 5 / `music.i2s` 7 在核 0；LVGL 6 与 `music.fft` 4 在核 1 |
| 音量 | 读 `components/app_settings`（selector 设置页写的 NVS，各 app 共享） |
| 循环 | 播到文件尾 → `fseek(0)` + **关掉重开解码器**（见下方踩坑） |

本地曲目格式不符合时界面直接显示「仅支持 48000 Hz/16 bit/单声道」，不会放出变调的声音；
投屏流则由解码器决定格式，格式变化时 `close + open` 重配 codec。

### 三个必须知道的坑

1. **解码器不会自动注册**：`esp_audio_simple_dec_open()` 之前必须先调
   `esp_audio_dec_register_default()` + `esp_audio_simple_dec_register_default()`，
   否则 `esp_audio_simple_check_audio_type(WAV)` 直接返回 `NOT_SUPPORT`
   （日志 `WAV simple decoder not registered`）。
2. **循环播放不能用 `esp_audio_simple_dec_reset()`**：WAV 容器解析器被 reset 后
   不会回头重新解析 RIFF/WAVE 头，喂进去的数据全被吃掉——表现是 `pos` 一直 0、
   `peak` 0、文件瞬间读完、日志刷屏 `track end, loop`，最后把任务看门狗喂爆重启。
   现在每次循环都 `close` + `open`，只在换曲时发生，代价可忽略。
3. 解码器要按需裁剪：`sdkconfig.defaults` 里只留 WAV/MP3/FLAC，把 AAC/M4A/OGG/TS
   关掉。全开时整个 codec 库都链进镜像，实测 0.87 MB → 1.42 MB。

## 素材

音频是**数据**，不进 app 镜像（见 `assets/README.md` 的容量规划）。

**默认不带本地曲目**：镜库里没有 `music-*.wav` 时，进 app 就是「未投屏」待机态
（曲目行显示设备名「乐乐酱的吧唧」，下面一行提示在手机上选择本机投屏）。

需要本地试音曲时才生成（脚本会写两个文件到 `assets/`）：

```powershell
cd labs\music
python tools\gen_test_assets.py      # music-test48k.wav + icon-music.png
```

放到本地歌：命名成 `music-<名字>.wav`（48 kHz / 16 bit / 单声道，文件名 ≤31 字符）
丢进 `assets/`，重跑 `..\..\tools\pack_storage.ps1 -Flash` 即可，**不用重编 app**。
app 启动时按文件名排序取第一首，播放中在曲目行显示文件名；按播放键才出声。

## 构建与发布

命令都在**仓库根目录**执行（工程内 `EXTRA_COMPONENT_DIRS` 仍是搬迁前布局，真要构建得先改成 `../../components`）：

```powershell
cd labs\music
. $env:IDF_PATH\export.ps1           # 或已导出的 IDF 终端
idf.py build                          # 产物 build/music.bin（1,870,048 B）

# 调试：直接写 ota_0 并切启动分区（不经过 selector）
.\flash_dev.ps1 -Port COM3
# 注意：只要再从 selector 点「音乐」，selector 会把镜像库里的 app-music-*.bin
# 重新装进 ota_0，调试镜像就被覆盖了——所以"要看真效果"必须走下面的正式流程。

# 正式流程（进镜像库，selector 列表里出现「音乐」）：
Copy-Item build\music.bin ..\..\assets\app-music-0.1.0.bin -Force
..\..\tools\pack_storage.ps1 -Flash   # 21 MB 镜像库 + 测试 WAV，约 70s
# 从 selector 里点「音乐」启动
```

> **不要用 `idf.py flash`**：它固定写 `0x20000`（factory），会覆盖 selector。
> 恢复：`..\..\tools\flash_app.ps1 -Bin ..\..\platform\selector\build\selector.bin -Slot selector`，
> 再擦 otadata 让 bootloader 回落 factory。

> **组件本地改动（升级组件要重做）**：
> `managed_components/waveshare__esp32_s3_touch_amoled_1_75c/` 里 LVGL 绘制缓冲
> `buffer_height` 从上游默认 **50 改成 16**。缓冲在 PSRAM，每次刷屏 SPI 驱动都要
> 临时拷进一块 `466 × N × 2` 的内部 DMA 缓冲：50 行 = 46.6 KB，播放 24 bit FLAC
> 时内部 RAM 挤不出这么大连块，就会刷 `spicommon_dma_setup_priv_buffer: Failed to
> allocate priv TX buffer` + `Draw bitmap failed: ESP_ERR_NO_MEM`，屏幕整块刷不出来。

上机验证（串口日志）：

| 日志 | 含义 |
| --- | --- |
| `music: wav: 48000 Hz / 1 ch / 16 bit, 8000 ms, data=768000 B @44` | WAV 头解析结果 |
| `music.player: speaker ready: 48000 Hz / 1 ch / 16 bit, volume 60%` | ES8311 打开成功 |
| `music.player: spectrum ready: 1024-point fft, 48 bands` | 频谱任务起来了，圆周的针会跟着音乐律动 |
| `remote.image: cover ready: 96x95 from 75 KB in 875 ms` | 封面下载 + 解码完成（异步，不影响播放） |
| `music.ui: album art on/off` | 界面换上了封面 / 回到纯渐变 |
| `music.player: prefill 327680 B in 1500 ms, start playing` | 预填充到水位（或超时）后开始出声 |
| `music.player: pos 2000/8000 ms, peak 8123, int=... dma=... underrun 0` | 每 2 s 一行：播放位置、PCM 峰值（静音 0，正常 3000~20000）、内存余量、欠载次数 |
| `music.player: track end, loop` | 播完一轮，回到文件头 |
| `music.player: decode failed: N` | 解码失败，界面转「播放失败」 |
| `eof` 卡住 / `peak 0` | I2S/ES8311 没出声，先看 `speaker open failed` 与音量 |

0.1.0 在 COM3 上实测（音量 100%）：

```
I (4148) music.player: [heap] start  internal=261591 dma=253803 dma_max=139264 psram=4841428
I (4221) music.player: pos 80/8000 ms, peak 17227
I (6271) music.player: pos 2128/8000 ms, peak 18020
I (12141) music.player: track end, loop        # 8 s 一轮，循环无 crackle、无重启
I (20416) music.player: track end, loop        # 连续 5 轮，内存曲线持平
```

PCM 峰值 17000~18000（满量程 32767）说明数据完整送到 I2S；内部 RAM 261 KB、
DMA 最大连续块 139 KB，离刷屏需要的 46 KB 有充足余量。

## 界面

- 背景：共享组件 `components/ui_bg`，与 selector 相同的 30° 斜向渐变（PSRAM，434 KB）
- **圆周律动**：屏幕正中一圈 48 根细针（针根 r=58，从 80 px 播放键外留 18 px 空隙长出，
  长度 5~74 px），能量来自 1024 点 FFT 的 48 条对数频带
- **边缘进度弧**：屏幕边缘 r=220 的圆弧，已播部分用主色
- 针圈和进度弧画在同一个自绘对象里（`LV_EVENT_DRAW_MAIN`），只标脏变化的区间，
  48 根针不额外增加 LVGL 对象（内部 RAM 紧张）
- 曲目行：文件名 / 投屏时的标题；下面一行是格式或「投屏播放中 / 投屏已暂停」
- 中央圆形按钮：播放 / 暂停；状态行按 播放中 / 已暂停 / 投屏 变色
- 中文用共享字库 `components/cjk_font`（`storage:/font-cjk.ttf`），**小字也走 CJK**，
  只有纯数字的时间行用 Montserrat（缺字会变成「口口」）

### 律动的两个可调点

| 位置 | 作用 |
|---|---|
| `SPEC_DB_FLOOR/CEIL`（-50/-6 dB）+ `SPEC_CURVE_GAMMA`（1.8） | 决定高低频带之间的**差异感**；窗口越窄、gamma 越大，差异越夸张 |
| `SPEC_RING_R0` / `SPEC_BAR_MIN/MAX` | 决定**几何**：针根半径、静止与满幅长度 |

曲线只在播放器侧做一次，界面侧保持线性拉伸——两边都加曲线会把低位又推回"全满"。

### 专辑封面（投屏时才有）

封面**不铺满整屏**：那会把渐变底、白字、青色针、边缘弧的对比度全打乱，而且每张封面的
配色都可能跟主色打架。同一张图分两层用：

| 层 | 做法 | 作用 |
|---|---|---|
| 色雾（`s_art_bg`，240×240） | 降到 24×24 再插值放大（等于模糊）→ 去饱和 40% → 压暗 42% → 径向淡出到透明 | 只在中心一圈贡献「这张专辑的色调」，边缘仍是原渐变；文字/进度弧的对比度完全不变 |
| 封面盘（`s_art_cover`，120 px） | 圆形裁切 + 2 px 主色描边，居中 | 占屏幕 26%；针圈从它外面 6 px（针根 r=66）开始长，能认出是哪张专辑 |
| 播放键 | 有封面时缩成 64 px、底变半透明黑（`LV_OPA_50`），白色图标 | 图标在任何封面上都读得清；停止/换曲没封面时自动变回 80 px 主色圆键 |

层次顺序（建对象的先后）：渐变 → 色雾 → 律动层 → 封面盘 → 文字/按钮。
封面由 `components/remote_image` 异步供图，界面每 200 ms 只做一次快照比较，
没有新图就什么都不做；换曲/停止时组件 `clear()`，界面回到纯渐变。
色雾的 ARGB 缓冲（240×240×4 = 230 KB）和两张封面轮转缓冲都在 PSRAM。

## 变更记录

**2026-11-22（0.1.0，1,870,048 B，sha256 `36364e6cac6f…`）**
- 封面盘 96 → **120 px**，针圈随之外扩（针根 58 → 66）并把针长收到 66
  （外沿仍是 r=132），播放键 56 → 64
- **试过让封面整盘旋转，放弃了**：LVGL 软件变换一张 136 px 唱片帧实测 35~46 ms，
  而律动帧预算只有 30 ms（一根针的脏区只要 3 ms），旋转会直接把律动拖到 20 fps 以下。
  详见 `docs/music-app-development.md` 第 11.6 节
- 专辑封面：投屏时抓 DIDL 的 `albumArtURI` → `components/remote_image` 异步下载 +
  JPEG(RGB565) 解码 → 中央封面盘 + 背后 240 px 低饱和径向色雾；
  播放键在有封面时缩成半透明小圆（详见「界面」）
- `music_dlna.c` 联网后起 SNTP（`ntp.aliyun.com`）：没有 RTC 时系统时间是 1970，
  https 的证书校验必然失败
- 固件 +155 KB（JPEG 解码库 ~70 KB + TLS/cert bundle ~100 KB，量过 `idf.py size-components`）
- 镜像库不再带试音曲 `music-test48k.wav`：进 app 没收到投屏时状态行显示「未投屏」，
  曲目行显示设备名、说明行提示「在手机上选择本机投屏」，不再是红色错误
- 投屏设备名 `MUSIC_DLNA_NAME` 改为 **「乐乐酱的吧唧」**（手机列表里就是这个名字）
- 无本地曲目时 `music_player_init()` 返回 `ESP_ERR_NOT_FOUND` 只打 info 日志
- 音画同步：频谱取样点从解码出口搬到"即将进 DMA 的那一帧"（`audio_feed_task`），
  PCM 缓冲积压多少都不会再让律动跑在声音前面/后面
- FFT 只分析最新一窗（攒下的整窗丢弃），优先级 2 → 4，轮询 10 ms → 5 ms，
  界面刷新 40 ms → 30 ms
- 振幅映射：dB 窗口 -78..0 → **-50..-6**，加指数曲线 `powf(n, 1.8)`，
  去掉界面侧 `sqrtf`——解决"所有针都贴着上限"
- 几何：针根半径 48 → 58（与播放键留 18 px 空隙），静止长度 8 → 5，满幅 64 → 74
- 小字改回 CJK 子集字体，消除「口口」
- 发布件 `assets/app-music-0.1.0.bin`（sha256 `c5678e6b3dd2…`）

**2026-11-21（0.1.0 投屏 + 律动）**
- DLNA 投屏：接 `components/dlna_renderer`，手机推 MP3/FLAC（含 24 bit SQ）直接出声，
  支持 play/pause/stop/seek/volume；`music_dlna.c` 只做命令队列，不在 HTTP 任务里阻塞
- 拉流拆任务：`music.net` 独占 http handle + 128 KB 压缩流 ring，read 与 decode 重叠
- 抖动缓冲 512 KB + 独立 `music.i2s` 任务 + 320 KB 开流预填充
- 24 bit → 16 bit 原地收窄；失败格式只试一次；Wi-Fi 关省电
- 圆周律动：`esp-dsp` 1024 点 FFT、48 条对数频带、自绘针圈 + 边缘进度弧
- 固件 1,714,336 B

**2026-11-21（0.1.0 首个版本）**
- 新建 app：storage 扫描 `music-*.wav`，`esp_audio_simple_dec` 解 WAV，
  48 kHz PCM 写 ES8311，播完自动循环
- 界面：渐变背景 + 曲目/格式/状态 + 进度条 + 播放/暂停按钮
- 新增 `tools/gen_test_assets.py`（48 kHz 8 s 测试音频 + 音符图标），
  `tools/pack_storage.ps1` 支持把 `music-*.wav` 打进镜像库
- selector 磁贴新增「音乐」（`APP_LOOKS` 里 id = `music`）
- 固件 918,496 B

## 已知限制

- 默认不带本地曲目；自己放歌时只认 `music-*.wav` 的第一首（按文件名排序），没有播放列表/切歌
- 本地只支持 48 kHz / 16 bit / 单声道；投屏由解码器决定格式，自适应
- 专辑封面只吃 baseline JPEG：progressive JPEG / PNG 一律当"没有封面"（TJpgDec 不支持），
  解码失败只打一行 warning，不影响播放
- 封面是 1:1 解码后软件缩放的：640×640 一次约 0.9 s（含 TLS + 下载），
  只跑在核 1 的低优先级任务里；超过 1000×1000 的封面直接放弃（PSRAM 解码缓冲上限 2 MB）
- 低频段分辨率受窗口限制（48 kHz/1024 点 = 46.9 Hz/bin，40~100 Hz 只有约 3 个 bin）
- 暂停时 I2S 空转（不出声但时钟还在），没有做真正常停时钟的省电逻辑
- 音量只能在 selector 设置页改（投屏时手机侧音量走 DLNA Volume，两端都生效）
- 时间显示按文件长度/解码字节估算，不是精确到采样点
