# 工具

多 app 镜像方案配套脚本。分区表见 [`../partitions/fleet.csv`](../partitions/fleet.csv)，方案说明见 [`../docs/multi-app-image-management.md`](../docs/multi-app-image-management.md)。

| 脚本 | 用途 |
| --- | --- |
| `flash_app.ps1` | 按槽位烧录 app（`ota_0` 或 `factory`/selector），不动 nvs |
| `pack_storage.ps1` | 收集 app / 图标 / 字库 / 表情 / 音频素材 → 生成 manifest → `spiffsgen.py` 打包 → 可选烧录 storage（图标支持 `icon-<id>@<px>.png` 满幅输出，表情来自 `assets/faces/`，`music-*.wav` 原样进镜像） |
| `make_app_icon.ps1` | 把透明底卡通形象做成 selector 磁贴图标（256×256 源图）；`-SubjectCover` 头像铺满卡片、`-NoCard` 去掉卡片底只留圆角裁切头像 |
| `capture_log.ps1` | 抓串口日志到 `logs/`，实时高亮 E/W，结束打印统计 |
| `log_summary.ps1` | 汇总一份日志：级别 / tag 统计、关键字命中、`trace` 探针结论 |

## 固定偏移

下表由 `partitions/fleet.csv` 解析得出（脚本运行时读取，不写死）：

| 目标 | 分区 | 偏移 | 大小 | 写入方式 |
| --- | --- | --- | --- | --- |
| bootloader + 分区表 | — | `0x0` / `0x8000` | — | `flash_app.ps1 -Slot layout` |
| selector | `factory` | `0x20000` | 2MB | `flash_app.ps1 -Slot selector` |
| 运行槽 A | `ota_0` | `0x220000` | 3MB | `flash_app.ps1 -Slot 0` |
| 运行槽 B | `ota_1` | `0x520000` | 3MB | `flash_app.ps1 -Slot 1` |
| 镜像库 | `storage` | `0x820000` | 21MB | `pack_storage.ps1 -Flash` |

**换分区表后必须重烧 `-Slot layout`。** 只烧 app 不烧分区表，bootloader 会按旧布局找 app，表现为 `Factory app partition is not bootable`。

> selector 还没写出来之前，应用先烧到 `-Slot selector`（otadata 为空时 bootloader 会启动 factory）。selector 落地后，应用改烧 `-Slot 0`，由 selector 选启动。

## 日常流程

```powershell
# 0. 首次 / 换过分区表：写 bootloader 与分区表
cd ..\platform\selector
idf.py build
..\tools\flash_app.ps1 -Bin build\selector.bin -Slot layout -Port COM3

# 1. 构建 selector（首次）
cd ..\platform\selector
idf.py build
..\tools\flash_app.ps1 -Bin build\selector.bin -Slot selector -Port COM3

# 2. 构建 app（不要 idf.py flash）
cd ..\apps\gmeter
idf.py build

# 3. 写到运行槽，直接启动
cd ..\tools
.\flash_app.ps1 -Bin ..\gmeter\build\gmeter.bin -Slot 0 -Port COM3

# 4. 更新镜像库：复制进 assets，打包并烧录
Copy-Item ..\gmeter\build\gmeter.bin ..\assets\app-gmeter-1.0.0.bin
.\pack_storage.ps1 -Flash -Port COM3
```

## 抓日志

```powershell
cd ..\tools
# 先跑脚本，再从 selector 里点选安装 app —— 连启动日志一起抓到
.\capture_log.ps1 -Seconds 40
# 抓完直接看结论，不用逐行翻
.\log_summary.ps1 -Path ..\logs\game-20261129-101500.log
```

- 设备是 USB-Serial-JTAG，波特率只是占位（CDC 不看）；脚本不动 DTR/RTS，这两根线在 S3 上会触发复位/进下载模式。
- 端口被 `idf.py monitor`、串口助手占用时打不开，先关掉。
- `game` 里挂了个临时 flush 探针（`main/ui_trace.c`），每秒打一行
  `trace: covered=.. miss=.. white=.. reject=..`；`log_summary.ps1` 会把最后一行翻译成结论
  （`miss` → 旧位置没进 flush 列表；`white` → 刷过了但像素里还有旧内容；都 0 → 问题在面板侧）。
  定位完删掉 `ui_trace.c` / `ui_trace.h`，以及 `CMakeLists.txt` 和 `game_ui.c` 里的调用。

## 注意

- **永远不要用 `idf.py flash`**：分区表里有 `factory`，IDF 会把 app 烧到 `0x20000`，覆盖 selector。
- `pack_storage.ps1` 用 IDF 自带的 `spiffsgen.py`，不需要额外安装 `mklittlefs`；但必须在 ESP-IDF 环境里跑（需要 `IDF_PATH` 和 `python`）。
- SPIFFS 参数（page 512 / block 4096 / obj-name 32 / meta 4）必须和 selector 的 `sdkconfig` 一致，脚本里已固定，不要单独改。page 用 512 是因为 21MB 分区在 256B 页下会超过 `spiffs_page_ix` 的 65535 上限。
- `manifest.json` 里的 `partition_table` 是 `partitions/fleet.csv` 的 SHA256 前 8 位；改了分区表要重新打包。
- `assets/` 里**一个 app id 只能有一份** `.bin`，否则脚本报「存在重复 app id」；换版本时旧的挪进 `assets/_archive/`（脚本不递归子目录，归档件不会被打进镜像）。
