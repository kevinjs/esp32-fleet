# 发版规则

一个 **fleet 版本**（`vX.Y.Z`）= 一组能互相配套的镜像 + 一份说明。tag 是唯一入口：
仓库里不存二进制（`assets/*.bin`、`build/`、`dist/` 都在 `.gitignore` 里），
别人要现成的固件就去 GitHub Release 下载。

app 各自有独立版本（`apps/<id>/app.json` 的 `version`），fleet 版本是"这批发出去的是哪一组"。

## 版本号怎么加

| 位 | 什么时候加 | 老设备怎么升 |
| --- | --- | --- |
| **MAJOR** | `partitions/fleet.csv` 改了；镜像头/`manifest.json`/`app.json` 契约改了；启动链语义改了（otadata 怎么选槽、镜像写到哪） | 必须整机重刷：`selector.bin` → `storage.bin`，旧的 storage 不能复用 |
| **MINOR** | 加 app、删 app、某个 app 升主版本、selector 加功能但不动布局 | 重刷 `selector.bin`（要新功能的话）+ 重打 storage |
| **PATCH** | 单 app 修 bug、文案、素材、构建脚本 | 只更新该 app 的 bin，重新 pack 一次 storage |

另外两条硬约束：

- `platform/selector/CMakeLists.txt` 里的 `project(selector VERSION X.Y.Z)` **必须等于** fleet 版本号。
  这样 `aictl verify` 读出来的 selector 版本就是 fleet 版本，一眼能对上设备跑的是哪批固件。
  `tools/release.py stage` 会校验，不一致直接报错。
- app 版本只在 `app.json` 里改。`CMakeLists.txt` 的 `VERSION` 由 `aictl check` 卡住必须一致，
  不要手改其中一边。

## 发版前必须过的检查

```bash
python tools/aictl.py check            # 契约：0 error 才允许发
python tools/aictl.py build all        # 7 个 app，每个都要 Project build complete
idf.py -C platform/selector build      # selector 不在 apps/ 下，单独编
python tools/aictl.py pack             # 重新打 21MB 镜像库（app 变了必须重打）
python tools/aictl.py verify --port <口>   # 三个槽的版本号要对得上
```

再加两条人工确认（脚本替代不了）：

1. 设备上 selector 两页磁贴、图标、中文都正常；
2. 从镜像库装一个 app、跑起来、长按 BOOT 回得来。

## 产物清单

`python tools/release.py stage --version X.Y.Z` 会把 `build/` 里的东西收进 `dist/vX.Y.Z/`：

| 文件 | 写到哪 | 用途 |
| --- | --- | --- |
| `fleet-X.Y.Z-full.bin` | `0x0` | **整片镜像**：bootloader + 分区表 + 空 otadata + selector + 21 MB 镜像库。一条命令出厂，刷完进 selector 按需装 app；会连 `nvs` 一起覆盖 |
| `fleet-X.Y.Z-selector.bin` | `0x0` | 合并镜像：bootloader + 分区表 + 清零的 otadata + selector@`0x20000`。从空片或任意状态恢复成"有选择器的设备" |
| `fleet-X.Y.Z-storage.bin` | `0x820000` | 21 MB 镜像库：7 个 app + 中文字体 + 表情 + 磁贴图标 |
| `app-<id>-<ver>.bin` | 镜像库 / ota 槽 | 单独更新某个 app；同 id 只留一份 |
| `standalone-<id>-<ver>.bin` | `0x0` | 单 app 合并镜像，不装 selector 直接跑（xiaozhi 不出，见下） |
| `SHA256SUMS.txt` | — | `sha256sum -c` 可用 |

`full` 与 `selector` + `storage` 两条命令写进去的字节完全相同，区别只有两点：`full`
是一条命令、且从 `0x0` 连续写会覆盖 `nvs`（WiFi 凭证、亮度、标定）。想保留配置就
用两条命令分段写，跳过 `0x9000`。`full` 不含任何设备私有数据——`stage` 生成时会
检查 `nvs` 区是否全 `0xFF`，有非空字节直接拒绝发布。

`notes.md` 是自动生成的 Release 正文，分两种形态：

- **首个版本**（没有更小的 tag）：写完整安装步骤、单文件可用性表、分区表指纹；
- **后续版本**：只写增量——本版变更（由 `git log <上一 tag>..HEAD` 自动提取，
  `chore/docs/test/ci/style/build/release` 类提交会滤掉）、产物变化表（哪些 app
  更新、哪些未变）、兼容性，最后一行链接回首版的安装说明。

不重复安装步骤是有意的：每个版本重抄一遍既占篇幅，又会随布局调整而失准。

`standalone-*` 只给"刷完就能用"的 app 出；哪些算能用、为什么，见下一节。

## 单文件直刷的边界

| app | 直刷后 | 联网依赖 | 缺 storage 时的退化 |
| --- | --- | --- | --- |
| dash | ✅ 完整 | — | — |
| gmeter | ✅ 完整 | — | — |
| plane | ⚠ 可玩 | — | 中文标签变空白 |
| watch | ⚠ 可用 | 可选（SNTP 校时） | 中文文案变空白；时间从 NVS 恢复，可能不准 |
| game | ⚠ 可玩 | 可选（DLNA 投屏） | 中文变空白、没有音乐 |
| xiaozhi | ❌ 不可用 | **必须** | 中文 + 表情都没了 |
| kodictl | ❌ 不可用 | **必须**（WiFi 凭证 + Kodi 地址） | 中文 + 图标 |

为什么 xiaozhi 不给单文件：**WiFi 凭证不在固件里**。它只存在两处——NVS（由 selector 的
WIFI 页写入）或编译期 `CONFIG_XZ_WIFI_SSID`。预编译镜像两头都拿不到，在别人的网络里
启动后只会停在 `NO WIFI CONFIG`。配置里的表在 `tools/release.py` 的 `STANDALONE` 字典里，
新增 app 必须补一行，否则 `stage` 报错——宁可卡住也不要静默漏掉一个 app。

把凭证喂进一块干净板子，只有一条路：让 selector 跑起来一次。

```bash
esptool.py write-flash 0x0      fleet-X.Y.Z-selector.bin   # 空片；已有设备可只写 0x20000
esptool.py write-flash 0x820000 fleet-X.Y.Z-storage.bin
# 进 WIFI 页保存 → 凭证写进 nvs(0x9000)
```

凭证一旦落到 NVS 就长期留在板上，之后把 `standalone-*.bin` 写到 `0x0` 不会清掉它——
所以"配一次网、以后不留 selector"对 dash/gmeter/plane/watch/game 是成立的（watch 的 SNTP、
game 的 DLNA 就是靠这份 NVS 凭证联网）。xiaozhi 仍是例外：它没有 standalone，只能由
selector 或 `aictl deploy` 装进 ota 槽。

## 上传

```bash
python tools/release.py stage --version 1.0.0     # 收集 + 生成 notes.md
git tag -a v1.0.0 -m "esp32-fleet v1.0.0"
git push origin v1.0.0
python tools/release.py upload --version 1.0.0    # 建 release + 传资产
```

- token 取用顺序：`--token` → 环境变量 `GITHUB_TOKEN` → `git credential fill`（GCM 存的
  凭据通常已带 `repo` 权限）。
- `upload` 是幂等的：同名 release 复用，同名资产先删后传，改完 notes 重跑即可。
- `stage` 要求工作区干净：产物必须能对应到 tag，否则"这个 bin 是哪份源码编的"永远说不清。

## 兼容性

- **storage 与分区表绑定。** release 正文里写了 `partitions/fleet.csv` 的 sha256 前 12 位。
  指纹不同就是布局不兼容，不能把 A 版本的 storage 刷到 B 版本的设备上。
- **改一个 app 也要重打整个镜像库。** storage 是一整块 SPIFFS 镜像，不存在"只替换里面
  一个文件"的增量更新。
- **NVS 不随固件走。** WiFi 凭证、亮度、标定结果都在 `nvs`(0x9000)，刷任何 app/selector/
  storage 都不会清；只有 `erase-flash`（或 `aictl deploy --slot layout` 之外的整体擦除）才会丢。
