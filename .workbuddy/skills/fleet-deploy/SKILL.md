---
name: fleet-deploy
description: 把这套工程的固件烧进 ESP32 设备（用户说"烧录/刷机/部署/装到板子上/更新镜像库"时使用）。所有烧录用 aictl deploy，禁止 idf.py flash。
---

# 烧录 / 部署

## 三条铁律

1. **永远不要 `idf.py flash`。** 它固定写 `0x20000`，那里是 selector，覆盖后长按 BOOT 也回不到选择器。
2. **不要手写 esptool 命令。** 偏移、上限、白名单都在 `tools/aictl.py` 里，手写的地址早晚会和
   `partitions/fleet.csv` 对不上。
3. **板卡必须由用户指定**，不要根据 USB VID/PID 猜是哪块板子。用户没说就看 `apps/<id>/app.json`
   的 `board` 字段；仍然无法确定时直接问。

## 判断用户到底要哪一种

| 用户说的话 | 实际动作 | 命令 |
| --- | --- | --- |
| "烧一下 / 刷进去 / 看看效果" | 只写运行槽，调试用 | `python tools/aictl.py deploy <id> --slot 0 --port <口>` |
| "装到 selector 里 / 发布 / 进镜像库" | 打镜像库 + 写 storage | 见下面「发布」 |
| "刷坏了 / 回不到 selector" | 重烧 selector | `python tools/aictl.py deploy --bin platform/selector/build/selector.bin --slot selector --port <口>` |
| "设备起不来了" | 先看槽位，再决定 | `python tools/aictl.py verify --port <口>` |
| "换了分区表" | 先烧布局 | `deploy --slot layout`，再烧 selector |

串口：不要硬编码 `COM3`。Windows 常见 `COM3~COM8`，Linux `/dev/ttyACM0`，macOS `/dev/cu.usbmodem*`。
`board.json` 的 `tools.port_default` 只是提示，实际以用户设备为准。

## 发布进镜像库

```bash
python tools/aictl.py check <id>                     # 必须 0 error，否则不许发布
python tools/aictl.py build <id>
cp build/<board>/<id>.bin assets/app-<id>-<version>.bin
python tools/aictl.py pack --flash --port <口>
```

- 同 id 只能有一份 `.bin`；旧版本移到 `assets/_archive/`（打包不递归子目录，归档件不会进镜像）。
- 版本号只在 `apps/<id>/app.json` 改，**不要**顺手改 `CMakeLists.txt` 的 VERSION——两边不一致
  `aictl check` 会直接报错。
- `pack` 会重新生成 `manifest.json`（含每个 app 的 sha256），所以打包日志就是发布记录。

## 失败怎么读

| 错误码 | 含义 | 下一步 |
| --- | --- | --- |
| `E_FLASH` | 镜像超过分区、端口打不开、esptool 失败 | 先看提示里的字节数；端口占用就拔插 USB |
| `E_BOOT` | 烧完起不来 | `aictl verify --port` 看 otadata 选了哪个槽、槽里是什么版本 |
| `E_CONTRACT` | 契约不合规 | `aictl check <id>` 逐条看，别跳过 |
| `E_DEPS` | IDF_PATH / esptool / Pillow 缺失 | 先 source ESP-IDF 的 export 脚本 |

**最坑的一种"成功"**：烧录退出码 0、设备毫无变化。原因是 `otadata` 指向另一个槽
（`ota_seq` 奇→`ota_0`，偶→`ota_1`）。先 `aictl verify` 确认当前启动槽，再决定写哪一个，
或者两个槽都写。

## 验收

烧完不要只说"完成了"。要给出：
- 烧到了哪个分区、多少字节；
- 设备上看到的现象（若用户在设备旁，请其确认）；
- 如果抓了日志：`fps` / `error` 计数 / 关键状态行（用 `tools/capture_log.ps1`，**不要**拉 DTR/RTS）。
