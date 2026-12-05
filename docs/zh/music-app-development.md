# music app 开发过程记录（DLNA 投屏 + 圆周律动）
>
> **目录对照**：本仓库把 selector 放在 `platform/selector`，各 app 放在 `apps/<id>`，
> 镜像库素材在 `assets/`（原 `storage_src`）。未纳入 v1 发布矩阵的 `music` / `xiaozhi-ui`
> 在 `labs/` 下，本文中出现的 `music/...`、`storage_src/...` 旧路径按此对应。

记录 `esp32_apps/music` 从"只放本地 WAV"做到"当 QQ 音乐投屏音箱 + 屏幕圆周律动"的过程，
重点写**每个问题是怎么定位的、为什么这么改、哪些参数不能乱动**。代码细节看
`music/README.md`，这里记录的是决策与踩坑。

当前发布件：`assets/app-music-0.1.0.bin`，1,714,384 B，
sha256 前缀 `c5678e6b3dd2`（2026-11-22）。

---

## 1. 时间线

| 日期 | 阶段 | 结果 |
|---|---|---|
| 11-21 | 本地 WAV 播放器（0.1.0） | storage 扫描 `music-*.wav`、`esp_audio_simple_dec`、48 kHz 写 ES8311、循环播放 |
| 11-21 | 投屏基础可用 | DLNA renderer 接进来，能放 QQ 音乐 SQ（48 kHz/立体声/24 bit FLAC），偶发欠载 |
| 11-21 | 拉流与解码解耦 | reader 独立任务 + 128 KB 压缩流 ring，SQ 欠载基本消失 |
| 11-22 | 圆周律动可视化 | 1024 点 FFT + 48 条对数频带 + 自绘针圈 + 边缘进度弧 |
| 11-22 | 音画同步 | 取样点从"解码出口"改到"即将进 DMA 的那一帧"，延时可感知地变小 |
| 11-22 | 振幅映射 | dB 窗口收窄 + 指数曲线，解决"所有针都贴着上限" |
| 11-22 | 字体内嵌 | 小字也走 CJK 子集，消除「口口」 |
| 11-22 | 定位收敛为投屏音箱 | 镜像库去掉试音曲，没投屏时显示「未投屏」；设备名改「乐乐酱的吧唧」 |
| 11-22 | 专辑封面 | `components/remote_image` 异步拉图 + JPEG 解码；界面做"色雾 + 封面盘"两层（详见第 11 节） |

---

## 2. 阶段一：投屏链路（为什么是现在这个结构）

### 2.1 现象
QQ 音乐推 SQ 曲目时，日志里周期性 `underrun`，听感是每 10 秒左右一次 0.6 s 断音；
`pos` 增速只有 0.965x。

### 2.2 定位
剖析日志（每 5 s 打印一次平均耗时）显示：

| 环节 | 耗时 |
|---|---|
| `read` 8 KB | 20~30 ms，尖峰 57~70 ms |
| 解码 | ~12 ms |
| 写 I2S | 阻塞在有空间为止 |

`read → decode → write` 串行时只有约 14% 余量，一次 70 ms 网络尖峰就把 I2S DMA 打空。

### 2.3 做法
拆成三段流水，各自一个任务：

```
music.net (prio 6, core 0)   独占 http handle，Range 拖动 / 重连只由它做
   └─ 128 KB 压缩流 ring（PSRAM）
music.play (prio 5, core 0)  解码 + 命令队列 + 状态机
   └─ 512 KB PCM ring（PSRAM）
music.i2s (prio 7, core 0)   只做 esp_codec_dev_write
```

- **PCM 环 512 KB**：48 kHz 立体声约 2.7 s 余量，PSRAM 便宜，先给足。
- **开流预填充 320 KB / 最多 2.5 s**：QQ 音乐切歌后 CDN 前 10~20 s 吞吐只有
  ~180 KB/s，边放边攒会连续欠载。用"晚 1.7 s 出声"换掉这段最差网络期。
- **格式跟随解码器**：投屏流常见 44.1 kHz / 立体声，本地是 48 kHz / 单声道。
  解码器首次给出 PCM 信息时 `close + open` 重配 codec，I2S 时钟一起改。
- **24 bit 收窄**：FLAC 出来是 3 字节打包，`pcm24_to_s16()` 原地收窄（输出比输入短，
  原地安全）。
- **失败格式缓存**：打不开的 采样率/声道/位宽 记下来只试一次，否则每帧 close/open。
- **Wi-Fi 省电关掉**：`esp_wifi_set_ps(WIFI_PS_NONE)`，modem sleep 会带来
  50~150 ms 收包尖峰，对这种实时流是致命的。

流控靠"环形缓冲满时阻塞"，天然形成背压；只有超时才丢块（日志 `pcm fifo full`）。

---

## 3. 阶段二：圆周律动可视化

### 3.1 素材来源不用麦克风
PCM 是现成的，直接从播放通路复制一份给 FFT 即可，投屏和本地都能律动，
也不受扬声器回授影响。

### 3.2 画法（内部 RAM 是硬约束）
这块板子内部 RAM 很紧（刷屏要一块 466×50×2 ≈ 46 KB 的连续 DMA 缓冲），所以：

- 48 根针 + 边缘进度弧**画在同一个自绘对象里**（`LV_EVENT_DRAW_MAIN`），
  不是 48 个 LVGL 对象——对象本身吃内部 RAM。
- 只标脏"长度变化的那一段"（Δ 套筒），失效面积比整根针小 3~6 倍。
- FFT 工作缓冲（`s_fft_buf` / 窗 / 取窗 PCM，共约 20 KB）全部走 PSRAM 堆。
- `esp-dsp` 三角表按 `CONFIG_DSP_MAX_FFT_SIZE` 静态吃内部 RAM，默认 4096（32 KB），
  这里降到 1024（8 KB）：`CONFIG_DSP_MAX_FFT_SIZE_1024=y`。

### 3.3 组件坑
CMake 里组件名必须写 `esp-dsp`（清单名），写成 `esp_dsp` 直接解析失败。

---

## 4. 阶段三：音画同步（本轮的重点）

### 4.1 现象
律动比声音慢半拍，节拍点上看得最明显。

### 4.2 原因
最初把频谱取样放在**解码出口**（`spec_feed(frame.buffer, ...)` 紧跟解码之后）。
解码出口和"耳朵听到"之间隔着 512 KB PCM 环（最多 2.7 s 的积压），
积压多少，波形就领先/滞后多少——这是个随网络状况漂移的量，任何固定补偿都治不了。

### 4.3 做法
1. **取样点搬到"即将进 DMA 的那一帧"**：`audio_feed_task` 里 `spec_feed()` 紧挨着
   `esp_codec_dev_write()`（直写兜底路径同样处理）。波形和喇叭拿到的是同一段 PCM，
   缓冲积压多少都不影响对齐。
2. **FFT 只分析最新一窗**：以前从 ring 头部往后吃，LVGL 刷屏把 FFT 抢住时，
   ring 里攒的旧数据会让画面一直落后；而且在积压过半时整段 reset，画面会跳。
   现在每轮把攒下的整窗直接丢掉，只留最后 `FFT_N` 个采样，延迟恒定 ≤ 一窗。
3. **FFT 优先级 2 → 4**（仍在 LVGL 6 之下）：prio 2 谁都能压它，被压住的时间
   直接变成可视化滞后。
4. **轮询 10 ms → 5 ms**（能量衰减系数 0.90 → 0.95 保持时间常数）。
5. **界面刷新 40 ms → 30 ms**（`MUSIC_SPEC_TICK_MS`）。

### 4.4 剩余延迟分解（每项都是可算的）

| 环节 | 量级 | 方向 |
|---|---|---|
| I2S DMA 队列（写入即取样，声音还在队列里） | ~33 ms | 画面略超前 |
| 汉宁窗重心（1024 点 ≈ 21 ms 窗） | ~11 ms | 滞后 |
| FFT 轮询 + 处理 | 5~10 ms | 滞后 |
| 界面 tick 30 ms | 平均 15 ms | 滞后 |
| LVGL 任务延迟（`task_max_delay_ms` 15） | ≤15 ms | 滞后 |

合计在 ±30 ms 量级，且大部分互相抵消，实际看着是同拍。想再压只能缩 `FFT_N`
（牺牲低频分辨率）或把 tick 降到 20 ms（用 CPU 换平滑度），性价比低。

### 4.5 关于"要不要缓冲一定量再播放"
预填充 320 KB 解决的是**欠载**（咔声），和**音画同步**无关：同步只取决于取样点。
所以这一轮没有再加缓冲，反而把取样点挪到了最靠近喇叭的位置。

---

## 5. 阶段四：振幅映射（"所有针都到顶"）

### 5.1 现象
音乐一开始，几乎所有针都贴着最长，只有很小的抖动；想看到的是 360° 明显高低差。

### 5.2 原因
归一化窗口铺的是 `-78..0 dB`，而正常音乐各频带的峰值集中在 `-35..-10 dB`，
归一化后齐刷刷 0.5~0.9；界面又开了个 `sqrtf`（把数值继续往上抬），
结果全挤在 74 px 附近。

### 5.3 做法
两处一起改，缺一不可：

| 位置 | 改动 |
|---|---|
| `music_player.c` | dB 先裁到 `-50..-6` 再归一化，然后 `powf(n, 1.8)` 指数映射 |
| `music_ui.c` | 去掉 `sqrtf`，只做线性拉伸（两条曲线叠加会把低位又推回"全满"） |

新曲线下针长（5~74 px）大致是：

| 频带峰值 | 归一化 | ^1.8 | 针长 |
|---|---|---|---|
| -12 dB（鼓 / 贝斯） | 0.86 | 0.77 | ~58 px |
| -30 dB（中频人声） | 0.45 | 0.24 | ~21 px |
| -40 dB（高频弱） | 0.23 | 0.07 | ~10 px |

### 5.4 调参旋钮
- 差异还不够大 → `SPEC_CURVE_GAMMA` 提到 2.2，或 `SPEC_DB_FLOOR` 抬到 -44
- 太死、弱歌几乎不动 → gamma 降到 1.5，或 floor 降到 -56
- 顶端老是顶满 → `SPEC_DB_CEIL` 抬到 -3
- 平滑（`prev*0.6 + n*0.4`）只管下落，上升立刻跟；改大 0.6 会更"黏"

---

## 6. 阶段五：字体（"口口"）

- 中文必须走 `components/cjk_font`（`storage:/font-cjk.ttf` 子集），
  Montserrat 没有中文字形，一旦某行换成 Montserrat 就整行变「口口」。
- 教训：**小字也必须是 CJK 字体**（`cjk_font_or(SMALL_PX, ...)`），
  「投屏播放中 / 立体声」这类小字最容易被顺手换成 `lv_font_montserrat_14`。
- 只有纯数字的时间行可以用 Montserrat，字宽更稳、不会跳。
- 字库是镜像库里的共享资源（`font-cjk.ttf`，约 2.1 MB），改字库只重跑
  `pack_storage.ps1`，不用重编 app。

---

## 7. 参数总表（改之前先看）

| 参数 | 值 | 位置 | 为什么 |
|---|---|---|---|
| `MUSIC_SAMPLE_RATE` | 48000 | `music_config.h` | 本地 WAV 固定格式；投屏按解码器信息动态跟随 |
| `MUSIC_OUT_CHUNK` | 32 KB | `music_config.h` | FLAC 一帧实测要 24576 B，16 KB 会 `BUFF_NOT_ENOUGH` |
| `MUSIC_PCM_FIFO_BYTES` | 512 KB | `music_player.c` | 约 2.7 s 抖动余量 |
| `MUSIC_PREFILL_BYTES` / `_MS` | 320 KB / 2500 | `music_player.c` | 躲开 CDN 切歌预热期 |
| `MUSIC_RAW_FIFO_BYTES` | 128 KB | `music_player.c` | read 与 decode 之间的压缩流 ring |
| `MUSIC_FEED_CHUNK` | 4 KB | `music_player.c` | 写 DMA 的分块 |
| `FFT_N` | 1024 | `music_player.c` | 48 kHz 约 21 ms；再小低频分辨率不够（48 kHz/512 = 93 Hz） |
| `CONFIG_DSP_MAX_FFT_SIZE` | 1024 | `sdkconfig.defaults` | 三角表占内部 RAM，默认 4096 = 32 KB |
| `MUSIC_SPEC_BANDS` | 48 | `music_player.h` | 圆周等分数；自绘，不额外吃对象 |
| `MUSIC_SPEC_TICK_MS` | 30 | `music_config.h` | 界面取样周期，约 33 Hz |
| `SPEC_DB_FLOOR/CEIL` | -50 / -6 dB | `music_player.c` | 映射窗口，决定"差异感" |
| `SPEC_CURVE_GAMMA` | 1.8 | `music_player.c` | >1 拉开高低差 |
| `SPEC_RING_R0` | 66 | `music_ui.c` | 针根半径：120 px 封面盘（r=60）外留 6 px |
| `SPEC_BAR_MIN/MAX` | 5 / 66 | `music_ui.c` | 静音几乎缩成点，满幅摆幅 61 px；66+66=132，不压文字 |
| `SPEC_ARC_R/W` | 220 / 4 | `music_ui.c` | 边缘进度弧，屏幕半径 233 |
| `ART_COVER_PX` | 120 | `music_ui.c` | 封面盘直径；也是 `remote_image_init()` 的解码上限 |
| `ART_WASH_PX` / `ART_WASH_SRC` | 240 / 24 | `music_ui.c` | 色雾边长 / 模糊用的降采样尺寸 |
| `ART_BTN_PX` | 64 | `music_ui.c` | 有封面时播放键直径（没封面 80） |
| `RI_JPEG_MAX` / `RI_FULL_MAX` | 512 KB / 2 MB | `remote_image.c` | 原始图与 1:1 解码缓冲上限，超了放弃封面 |

---

## 8. 踩坑清单

1. **不要 `idf.py flash`**：它写 `0x20000`（factory）= selector 本体，覆盖后长按 BOOT
   回不到选择器。app 一律走镜像库：`pack_storage.ps1 -Flash`。
2. **SPIFFS 平铺**：文件名单个 ≤31 字符（`CONFIG_SPIFFS_OBJ_NAME_LEN=32`），不支持子目录。
3. **LVGL 绘制缓冲**：组件 `waveshare__esp32_s3_touch_amoled_1_75c` 里 `buffer_height`
   由上游 50 改成本地 16。50 行要 46.6 KB 内部 DMA 连续块，播 24 bit FLAC 时挤不出来，
   会刷 `Failed to allocate priv TX buffer` + 屏幕整块刷不出来。升级组件要重做这个改动。
4. **内部 RAM 是全局瓶颈**：FFT 工作缓冲、环形缓冲统统放 PSRAM；
   只有 I2S DMA 读得到的 PCM 中转必须在内部 RAM。
5. **`esp_lv_adapter` 任务绑核 1**：LVGL(6) 与解码(5) 同核会互相打断，
   所以播放/拉流/喂 I2S 全在核 0，界面与 FFT 在核 1。
6. **WAV 解码器不会自动注册**，循环播放不能 `esp_audio_simple_dec_reset()`（详见 README）。

---

## 9. 验证与发布

编译与发布（详细步骤见 `music/README.md`）：

```powershell
cd d:\code\esp32_learning\esp32_apps\music
idf.py build
Copy-Item build\music.bin ..\assets\app-music-0.1.0.bin -Force
..\tools\pack_storage.ps1 -Flash -Port COM3     # 21 MB 镜像库，约 80 s
# 重启 → selector → 「音乐」
```

串口关键日志：

| 日志 | 含义 |
|---|---|
| `music.dlna: ready, ip 192.168.x.x:xxxxx` | 投屏就绪，手机应能看到设备 |
| `music.player: prefill 327680 B in xxx ms, start playing` | 预填充完成，开始出声 |
| `music.player: spectrum ready: 1024-point fft, 48 bands` | FFT 任务起来了 |
| `music.player: pos …/… ms, peak …, int=… dma=…` | 每 2 s：位置、PCM 峰值（静音 0，正常 3k~20k）、内存 |
| `underrun N` | 缓冲被抽干的次数，正常应为 0 |

律动相关的主观验收（本轮通过的标准）：

- 节拍点上针的起落与鼓点同拍，没有"慢半拍"；
- 同一瞬间不同角度的针长度差异明显（低频长、高频短），不是一圈齐平；
- 暂停后针缩到最短并停住，恢复播放立刻跟上。

---

## 10. 已知限制 / 后续可做

- 频率轴 40 Hz~0.45×采样率对数分布，低频只有约 3 个 bin（48 kHz/1024），
  想更细的低频分辨率要加长窗口（牺牲响应速度）。
- 投屏和本地切换时播放位置按解码字节估算，不是精确到采样点。
- 暂停时 I2S 时钟空转，没有做停时钟省电。
- 频谱曲线是固定参数，没有做"整首歌电平自适应"（会牺牲频带间的差异感，
  所以这一轮没有做 AGC）。

---

## 11. 专辑封面（已实现，含实测数字）

需求：投屏时把 DIDL 里的 `albumArtURI` 下载下来、解码成图片显示在屏幕上。
协议侧**没有工作量**：`dlna_renderer` 已经把 `info.album_art` 解析出来了，
`music_dlna.c` 里就有 `s_album_art[192]`（日志 `album art: http://...`）。

### 11.1 实际体积与耗时（都是 2026-11-22 上机量出来的）

先把"预估"纠正一下：原来估 +8~15 KB，实际是 **+155 KB**。原因是 ROM 里虽然有
`jd_prepare` 符号，但 `espressif/esp_new_jpeg` 用的是**自带解码核**（预编译库，70 KB），
另外 https 一被真正用到，mbedtls 的 TLS 也被链进来了（~100 KB）。

| 项 | 实测 | 说明 |
|---|---|---|
| 固件总量 | 1,714,816 → **1,870,048 B** | app 分区还剩 227 KB（11%） |
| ├ `libesp_new_jpeg.a` | 70,599 B | 预编译库，没有可选裁剪项（无 Kconfig） |
| ├ mbedtls + 证书包 | ~100 KB | https 下载封面才被链进来（之前只跑 http 没引用） |
| └ 自己的代码 | ~20 KB | `remote_image` + 界面绘制 |
| PSRAM | 下载缓冲 512 KB + 1:1 解码缓冲 800 KB + 两张封面 2×18 KB + 色雾 230 KB | 空闲 PSRAM 从 3.14 MB 降到 1.53 MB |
| storage 分区 | 0 | 封面不落盘 |
| 解码耗时 | 640×640 → 96×95，**~0.9 s**（TLS + 下载 75 KB + 解码 + 缩放） | 全程在核 1 优先级 3 的任务里，音频/界面无感 |

> ROM 里的 `jd_prepare/jd_decomp` 是**用不上**的：想省那 70 KB 只能自己按 ROM TJpgDec
> 的 API 重写一层（输出 RGB888，还要自己转 RGB565），这一轮没做。

### 11.2 组件分层（`components/remote_image`）

```c
esp_err_t remote_image_init(int max_side);          /* 两块输出缓冲 + 任务 */
esp_err_t remote_image_load(const char *url);       /* 异步，队列只留最新一条 */
bool      remote_image_get(remote_image_state_t*);  /* 任意任务读快照 */
void      remote_image_clear(void);                 /* 换曲/停止 */
```

- 任务 `remote.image`：**核 1、优先级 3、栈 6 KB**——低于 LVGL(6)/FFT(4)，
  只在界面空闲时干活；核 0 的音频通路完全不参与，这是"不影响播放器和律动器"的关键；
- 下载：`esp_http_client` + 4 KB 缓冲 + 证书包，**手动跟 30x 跳转**（`open/read` 不会自动跟）；
- 解码：1:1 全尺寸解到 PSRAM，再盒式缩放到 `max_side`（只缩不放）；
- 缓冲：两块输出轮转、**不 free**，换曲时旧图可能还在被 LVGL 画，下次换图才覆盖；
- 界面：每 200 ms 比一次 `generation`，没有新图就零开销。

### 11.3 踩过的四个坑（都值得记住）

1. **`scale` 只认"原图尺寸 ÷ 1..8 且两维都是 8 的倍数"**：500×500、300×300 这类常见
   封面根本凑不出来，`jpeg_dec_process` 直接回 `-4 INVALID_PARAM`。
   现在固定走"1:1 解码 + 自己盒式缩放"，可控且不会按图猜错。
2. **输出缓冲必须 16 字节对齐**：用 `heap_caps_aligned_alloc(16, ...)`；
   普通 `heap_caps_malloc` 会同样报 `-4`。
3. **不能在 `parse_header` 之后重置 `jpeg_dec_io_t`**：头解析会把 io 里的读指针推到
   扫描数据处，重置成"从头读"会让解码器把 marker 当熵编码数据吃，最后报 `-3 NO_MORE_DATA`。
   正确做法是复用同一个 io，只补 `outbuf/out_size`。
4. **https 必须有正确的系统时间**：板子没有 RTC，系统时间在 1970 时 X.509 一律判
   "证书还没生效"，握手失败（`ESP_ERR_HTTP_CONNECT`）。现在联网后起 SNTP
   （`ntp.aliyun.com`），组件在拉 https 前最多等 5 s 让时间落定。
   另外：证书包是 full（200 张），但**百度这种站点的根证书不在里面**（实测
   `No matching trusted root certificate found`），腾讯/QQ 音乐那条链是通的。

### 11.4 为什么封面不铺满整屏（界面设计）

直接铺原图的问题：466 圆屏上那层 30° 渐变是整套 UI 的底子，一张高对比照片会让
白字、青色针、边缘弧全部失去对比度；每张封面的配色还都可能跟主色打架。

最终方案是**同一张图分三层用**：

| 层 | 做法 | 目的 |
|---|---|---|
| 色雾 240×240 | 降到 24×24 再放大（=模糊）→ 去饱和 40% → 压暗 42% → 径向淡出 | 只借"色调"，不借细节；边缘仍是原渐变，文字/弧的对比度不变 |
| 封面盘 120 px | 圆形裁切 + 2 px 主色描边 | 能认出专辑；正好落在针圈（r=66）与按钮之间 |
| 播放键 | 有封面时缩到 64 px、半透明黑底 + 白图标 | 图标在任何封面上都读得清；没封面自动回到 80 px 主色圆键 |

层次（建对象顺序）：渐变 → 色雾 → 律动层 → 封面盘 → 文字/按钮。
色雾换一次算一次（36k~58k 像素的双线性 + 径向 alpha），只在封面到来时跑一次。

### 11.5 唱片旋转：试过，放弃了（有实测数据）

想要"唱片转起来"，最先想到 `lv_image_set_rotation()`（每帧 +6°，33 Hz ≈ 33⅓ rpm）。
实测结论是**不行**，原因是渲染预算，不是算法：

| 场景 | 一帧的渲染+刷屏 |
|---|---|
| 一根针的脏区（当前律动每帧的工作量） | **3.0 ms** |
| 136 px 唱片盘旋转一帧（18,496 px，LVGL 软件变换 + 圆形 clip） | **35~46 ms** |
| 律动帧预算（`MUSIC_SPEC_TICK_MS`） | 30 ms |

也就是说转一帧比整个帧预算还长，律动会从 33 fps 掉到 20 fps 以下并抖动——这正是
"不能接受"的判据，所以这一版保留**固定朝向**的封面。

顺带记下这条路径上真正的瓶颈：LVGL 的软件变换在 PSRAM 上是 ~2 μs/px（球面采样 +
圆形遮罩 + 混合），比普通 blit 慢一个数量级。如果以后真要做，只剩两条路：

1. **自己转**：UI 侧把 136² 的图按最近邻转进另一块缓冲（顺序写，约 1~2 ms），
   再当普通图 blit（~3 ms），总共约 5 ms/帧；代价是多一块 36 KB 缓冲和 40 行旋转代码；
2. **预生成角度**：按 15° 一档预转 24 张（24 × 36 KB ≈ 880 KB PSRAM），每帧只做
   blit；但 24 档 = 15° 步进，转起来是"跳格"的，而且 PSRAM 吃紧。

另外同一轮还试过"去掉色雾、把封面盘放大到 140 px"：视觉上封面确实更有存在感，但
和针圈挤在一起、且没了那层色调过渡，最后按体验回退成"色雾 + 120 px 盘"。这一版就是
**色雾 240 + 封面盘 120 + 针根 66 + 针长 66**。

### 11.6 接入点与验证方法

music 侧只有三处调用，业务代码完全不知道"网络/解码"的存在：

| 位置 | 调用 |
|---|---|
| `music_dlna.c` `DLNA_CMD_SET_URI` | `remote_image_load(info.album_art)`（空串等于清空） |
| `music_dlna.c` `DLNA_CMD_STOP` | `remote_image_clear()` |
| `music_ui.c` 200 ms 刷新 | `remote_image_get()` 比 `generation`，变了才换图 |

端到端验证不必等手机：往设备的 AVTransport 控制端点 POST 一条带
`<upnp:albumArtURI>` 的 `SetAVTransportURI`（DIDL 要 XML 转义），再抓串口日志，
正常应看到：

```
I (5926) remote.image: fetch: https://...jpg
I (6941) remote.image: cover ready: 96x95 from 75 KB in 1014 ms
I (7133) music.ui: album art on: 96x95
I (16000) music.ui: album art off        ← 发 Stop 之后
```

同时观察 `[heap]` 行：内部 RAM 在解码时会短暂降到 70 KB 左右（解码库要内部缓冲），
解码结束回到 110 KB；PSRAM 会多占约 1.5 MB（下载缓冲 512 KB + 1:1 解码缓冲 800 KB
都被复用，不反复申请）。**播放/律动侧的 `underrun` 不增加**——这就是"不影响播放器"的判据。

