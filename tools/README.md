# 工具

**入口只有一个**：[`aictl.py`](aictl.py)（Python 3.8+，只依赖标准库 + 可选 Pillow）。
PowerShell 脚本是 Windows 上的便捷封装，两者行为一致——偏移和大小上限都从
[`../partitions/fleet.csv`](../partitions/fleet.csv) 解析，脚本里不写死。

方案说明见 [`../docs/zh/multi-app-image-management.md`](../docs/zh/multi-app-image-management.md)。

## aictl 命令

| 命令 | 用途 |
| --- | --- |
| `aictl doctor` | 环境自检：`IDF_PATH`、`idf.py`、`spiffsgen.py`、esptool、Pillow、分区表副本一致性 |
| `aictl boards` | 列出板卡（来自 `boards/*/board.json`） |
| `aictl apps [--board X]` | 列出 app，并标出该板卡缺哪个能力 |
| `aictl matrix` | 板卡 × app 兼容矩阵 |
| `aictl check [id...]` | 契约校验，**失败退出码 1**，可直接当 CI 门禁 |
| `aictl new <id>` | 从 `examples/hello-app` 脚手架一个新 app |
| `aictl build <id>\|all` | 构建（内部先跑 check），产物落到 `build/<board>/<id>.bin` |
| `aictl deploy <id> --slot 0\|1\|selector\|layout` | **唯一烧录路径**，写入前按分区表校验大小 |
| `aictl pack [--flash]` | 打包镜像库；`--flash` 顺带写入 `storage` |
| `aictl verify --port COM3` | 回读 otadata 与三个槽的 app 描述，告诉你设备实际会启动谁 |

所有命令都支持 `--json`，输出统一信封：

```json
{ "ok": true, "code": "OK", "command": "check", "data": {}, "errors": [], "warnings": [] }
```

错误码：`E_USAGE` `E_DEPS` `E_BOARD_UNKNOWN` `E_BOARD_MISSING_CAP` `E_CONTRACT`
`E_BUILD` `E_FLASH` `E_PACK` `E_HEALTH`。

`deploy` 只认白名单里的偏移（`0x0` / `0x8000` / `0x20000` / `0x220000` / `0x520000` / `0x820000`）。
`0x10000`（otadata）故意不在里面——那是 bootloader 自己写的，手改只会把设备搞成砖。

## 固定偏移

| 目标 | 分区 | 偏移 | 大小 | 写入方式 |
| --- | --- | --- | --- | --- |
| bootloader + 分区表 | — | `0x0` / `0x8000` | — | `deploy --slot layout` |
| selector | `factory` | `0x20000` | 2MB | `deploy --slot selector` |
| 运行槽 A | `ota_0` | `0x220000` | 3MB | `deploy --slot 0` |
| 运行槽 B | `ota_1` | `0x520000` | 3MB | `deploy --slot 1` |
| 镜像库 | `storage` | `0x820000` | 21MB | `aictl pack --flash` |

**换分区表后必须重烧 `--slot layout`。** 只烧 app 不烧分区表，bootloader 会按旧布局找 app，
表现为 `Factory app partition is not bootable`。

## 日常流程

```bash
# 环境
python tools/aictl.py doctor

# 构建 + 写运行槽（调试）
python tools/aictl.py build dash
python tools/aictl.py deploy dash --slot 0 --port COM3

# 发布进镜像库（用户视角）
python tools/aictl.py check dash
cp build/esp32s3-amoled175/dash.bin assets/app-dash-0.1.10.bin
python tools/aictl.py pack --flash --port COM3

# 设备起不来时：看 otadata 选了哪个槽、槽里是什么版本
python tools/aictl.py verify --port COM3
```

Windows 等价命令：

```powershell
.\tools\flash_app.ps1 -Bin .\build\esp32s3-amoled175\dash.bin -Slot 0 -Port COM3
.\tools\pack_storage.ps1 -Flash -Port COM3
```

## PowerShell 脚本

| 脚本 | 用途 |
| --- | --- |
| [`flash_app.ps1`](flash_app.ps1) | 按槽位烧录（`ota_0` / `ota_1` / `factory` / 布局），不动 nvs；偏移从分区表解析 |
| [`pack_storage.ps1`](pack_storage.ps1) | 收集 app / 图标 / 字库 / 表情 / 音频 → 生成 manifest → `spiffsgen.py` 打包 → 可选烧录。图标与表情的 PNG→LVGL 转换用 `System.Drawing`，**不需要 Pillow** |
| [`make_app_icon.ps1`](make_app_icon.ps1) | 把透明底卡通形象做成 selector 磁贴图标；`-SubjectCover` 铺满卡片、`-NoCard` 只留圆角裁切 |
| [`prep_tiles.ps1`](prep_tiles.ps1) | 设计原图 → 396² 满幅磁贴（裁包围盒 → 分级降采样 → 清噪点 → 底部压暗） |
| [`capture_log.ps1`](capture_log.ps1) | 抓串口日志到 `logs/`，实时高亮 E/W，结束打印统计（**不拉 DTR/RTS**，否则会复位设备） |
| [`log_summary.ps1`](log_summary.ps1) | 汇总一份日志：级别 / tag 统计、关键字命中、`trace` 探针结论 |

Linux / macOS 上没有 PowerShell 也能全流程跑：`aictl pack` 用 Pillow 做同样的 PNG 转换
（`pip install pillow`），`aictl deploy` 自己调 esptool。
