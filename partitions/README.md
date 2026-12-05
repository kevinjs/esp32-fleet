# 统一分区表

`fleet.csv` 是整块设备的唯一分区表，所有应用（selector、各功能 app）必须使用同一份，否则镜像无法互相切换。

## 布局（32MB Flash）

| 分区 | 偏移 | 大小 | 说明 |
| --- | --- | --- | --- |
| `nvs` | `0x9000` | 24KB | 标定零偏、配网信息。**偏移与大小不可改**，改了会丢数据 |
| `phy_init` | `0xF000` | 4KB | 射频校准数据 |
| `otadata` | `0x10000` | 8KB | 启动槽选择（`esp_ota_set_boot_partition` 写这里） |
| `factory` | `0x20000` | 2MB | selector（启动选择器），常驻，不被 app 覆盖 |
| `ota_0` | `0x220000` | 3MB | 运行槽 A，任一 app 镜像都写这里 |
| `ota_1` | `0x520000` | 3MB | 运行槽 B，两个 app 交替时只改 otadata |
| `storage` | `0x820000` | 21MB | SPIFFS 镜像库（manifest + app bin + 图标 + 字库 + 表情） |

表尾剩余 1MB 未分配。

两个运行槽构成 A/B 缓存：来回切最近用过的两个 app 只重写 otadata（几个字节），
不产生 1~2MB 的擦写。当前最大的 app 是 xiaozhi 2.11MB，3MB 槽位留了约 30% 余量。

**偏移与上限只有一个真源**：`tools/flash_app.ps1`、`tools/pack_storage.ps1` 和
`tools/aictl.py` 都在运行时解析本文件，不在脚本里写死。改表只需要改 `fleet.csv`
＋各 app 里的同名副本（`aictl.py check` 会校验副本与此文件是否一致）。

## 使用方式

在每个应用的工程根目录放一份同名副本：

```powershell
Copy-Item ..\..\partitions\fleet.csv .\partitions.csv
```

对应 `sdkconfig.defaults`：

```
CONFIG_PARTITION_TABLE_CUSTOM=y
CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"
```

## 常见错误

- **不要用 `idf.py flash` 烧应用。** 表里有 `factory`，IDF 会把 app 烧到 `0x20000`，直接覆盖 selector。开发时用 `tools/flash_app.ps1 -Slot 0`。
- **不要改动 `nvs` 的偏移或大小。** 一旦改变，设备会重新初始化 NVS，标定和配网全部丢失。
- **`storage` 是 SPIFFS**，打包参数必须和 selector 的 `sdkconfig` 一致（page 512 / block 4096 / obj-name 32 / meta 4），统一由 `tools/pack_storage.ps1` 处理，不要手写 `spiffsgen.py` 命令。page 512 是 21MB 分区的下限：256B 页会产生 86016 个页，超过 `spiffs_page_ix` 的 65535 上限。
- 改了这张表，`manifest.json` 里的 `partition_table` 指纹会变，镜像库需要重新打包。
