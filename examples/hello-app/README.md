# hello-app：最小可安装 app（模板）

一个能进镜像库、能长按 BOOT 回 selector、能显示一行字的最小工程。
`python tools/aictl.py new my-app` 就是把它复制到 `apps/my-app` 并改好 id。

## 包含什么

| 文件 | 作用 |
| --- | --- |
| `CMakeLists.txt` | `EXTRA_COMPONENT_DIRS` 指向仓库根 `components/`，`project(<id> VERSION <x.y.z>)` |
| `main/main.c` | `boot_switch_init()` → `bsp_display_start()` → 建一个 label |
| `main/idf_component.yml` | 板级支持包依赖（版本要与 `boards/<id>/board.json` 的 `bsp.version` 一致） |
| `app.json` | 契约：id / 版本 / 需要的板级能力 |
| `partitions.csv` | 必须是 `partitions/fleet.csv` 的逐字节副本 |
| `sdkconfig.defaults` | 目标芯片、32MB flash、8MB PSRAM、分区表指向 `partitions.csv` |

## 两条必须遵守的规则

1. **必须调用 `boot_switch_init()`**，而且要在最前面（NVS 之后、显示之前）。
   不链接它，进了 app 就再也回不到 selector——bootloader 直接跳 otadata 指向的槽，
   不会经过 factory。
2. **首帧出来之后调用 `boot_switch_mark_boot_ok()`**。不调用，连续启动
   `max_boot_attempts` 次就会自动回 selector（这是故意的：坏固件不该把设备锁死）。

## 怎么用

```powershell
python tools\aictl.py new my-app          # 复制成 apps/my-app
python tools\aictl.py check my-app        # 契约校验
python tools\aictl.py build my-app
python tools\aictl.py deploy my-app --slot 0 --port COM3
```

要进镜像库（在 selector 里点选安装）：

```powershell
Copy-Item build\esp32s3-amoled175\my-app.bin assets\app-my-app-0.1.0.bin
python tools\aictl.py pack --flash --port COM3
```
