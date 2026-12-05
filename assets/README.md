# assets

镜像库素材目录，由 `tools/pack_storage.ps1` 打包成 SPIFFS 镜像写入 `storage` 分区（`0x820000`，21MB）。
只放素材与发布件，固件源码在 [`../apps`](../apps) 与 [`../platform`](../platform)。

## 文件命名

```
app-<id>-<version>.bin      # 例：app-gmeter-1.0.0.bin
icon-<id>.png               # 可选，selector 磁贴图标 88x88（打包时转成 icon-<id>.bin，四周留边）
icon-<id>@<px>.png          # 可选，满幅图标（@132 = 铺满 132px 磁贴，源图自带圆角）
icon-settings@132.png       # 可选，设置格的整图（没有对应 app，打包时同样转成 icon-settings.bin）
font-*.ttf                  # 共享字库（原样进镜像）
music-*.wav                 # 可选：本地音频素材（原样进镜像，music app 从 storage 读）。
                            # 默认不放！镜像库不带试音曲，music 没收到投屏时显示「未投屏」
faces/face-<name>.png       # 共享表情包源图（打包时转成 face-<name>.bin，源图不进镜像）
_source/                    # 设计原始大图（1000px 以上），只在本机留档，不进镜像也不进 git
manifest.json               # 脚本自动生成，不要手改
```

### 整图磁贴（@132）

现在 5 个磁贴（4 个 app + 设置）都是**整幅图**：底色、圆角、高光、主体全在设计稿里，
固件只负责 1:1 贴上，磁贴自己那层纯色底和边框会退出（`selector_ui.c` 的 `tile_art_attach()`）。
好处是能做渐变/内阴影/发光而不付运行时开销；代价是**贴图必须自己带圆角 alpha**。

设计稿丢进 `_source/` 后跑一次：

```powershell
.\tools\prep_tiles.ps1          # 裁到内容包围盒 → 分级降到 396² → 清噪点 → 底部压暗
```

产出 `icon-<id>@132.png`（396²，~300~400 KB）。三个细节别省：

- **不裁边**：AI 出图四周有 8%~15% 透明留白，原样打包磁贴只有 110px 大，比邻居小一圈
- **分级降采样**：1254 → 396 一步缩是 3.2 倍，边缘会有锯齿；脚本按 2 的幂次分步缩
- **底部压暗（scrim）**：磁贴底部要压一行名字，白字直接压在亮边上会糊；脚本烘焙一层柔和黑，
  固件就不用再画蒙版

- `id` 用小写加连字符，`version` 用 `x.y.z`
- **文件名最长 31 字符**（SPIFFS 对象名上限），超了脚本会直接报错
- 平铺存放，不接受子目录（SPIFFS 没有目录）；唯一例外是 `faces/` 素材目录，
  它只是打包时的输入，转换后的 `face-*.bin` 仍平铺在镜像根目录
- 本 README 不会被打进镜像：脚本只收集 `app-*.bin` / `icon-*.png` / `font-*.ttf` /
  `music-*.wav` / `faces/face-*.png`
- **一个 id 只能有一份 `.bin`**（`pack_storage.ps1` 遇到同 id 多版本会直接报错），
  换版本时把旧的挪进 `_archive/`

## 当前镜像库（2026-11-22）

| 文件 | 大小 | 说明 |
| --- | --- | --- |
| `app-xiaozhi-0.1.8.bin` | 2,117,824 B | 小智语音助手；共享表情包（192px 图片表情）+ selector 同款渐变背景 |
| `app-gmeter-1.0.0.bin` | 745,312 B | 骑行加速度计 |
| `app-watch-0.1.6.bin` | 1,418,000 B | 怀表：指针表盘（刻度数字 + 日期窗）+ 秒表；watch 0.1.6 = sha256 `5c44c91c8c81…` |
| `app-music-0.1.0.bin` | 1,870,048 B | 音乐播放器 / DLNA 投屏音箱（MP3/FLAC，本地 WAV 可选）+ 圆周律动 + 专辑封面；music 0.1.0 = sha256 `36364e6cac6f…`；未投屏时显示「未投屏」 |
| `icon-{game,watch,gmeter,xiaozhi,settings}@132.png` | 各 320~410 KB | 整幅磁贴源图（396²，圆角/高光/底色/主体全烘焙）；`tools/prep_tiles.ps1` 从 `_source/` 的 1254² 原图生成；打包时转成 132×132 的 `icon-<id>.bin`（69,708 B/张） |
| `font-cjk.ttf` | 2,111,252 B | CJK 共享字库（selector 与所有 app 共用） |
| `faces/face-*.png` | 10 张，1.9 MB | 共享表情包源图（396² PNG + Alpha）；打包时转成 192×192 的 `face-<name>.bin`，10 张共 1,474,680 B |

> 镜像库不再放 `music-test48k.wav`（试音曲）。music app 现在只做投屏音箱：
> 没收到投屏时显示「未投屏」。要放本地曲目，自己丢一个 `music-<名字>.wav`
> （48 kHz / 16 bit / 单声道，文件名 ≤31 字符）进来重打包即可，不用重编 app。

`manifest.json` 由脚本生成，不进仓库；最近一次打包（2026-11-22）：`partition_table=1a71e702`，
xiaozhi 0.1.8 = sha256 `e76ca2e56305…`，music 0.1.0 = `36364e6cac6f…`。

## `_archive/`

`pack_storage.ps1` 只扫顶层 `app-*.bin`，不会递归子目录，所以旧的发布件放
`_archive/` 里既不会被打进镜像，也不会触发「重复 id」检查：

```
_archive/app-xiaozhi-0.1.3.bin
_archive/app-xiaozhi-0.1.4.bin
_archive/app-xiaozhi-0.1.5.bin
_archive/app-xiaozhi-0.1.6.bin      # 过渡版：图片表情 + 缩放呼吸（吃内部 RAM），被 0.1.7 取代
_archive/app-xiaozhi-0.1.7.bin
```

表情包没有归档概念：`faces/` 里的 PNG 是唯一来源，改素材后重跑打包即可覆盖
`face-*.bin`；想留旧版就把整份 `faces/` 目录拷到 `_archive/faces-<日期>/`。

回滚时把归档文件拷回顶层、删掉同 id 的新版本，再跑一次 `tools/pack_storage.ps1 -Flash`。

## 容量规划

21MB 存放的是"可选 app 的完整二进制"，不是资源素材：

| 类型 | 典型大小 | 21MB 能放 |
| --- | --- | --- |
| 原生 LVGL app（如 ride-gmeter） | 0.7~1.5MB | 15~25 个 |
| 带解码/算法库的 app（音频、波形） | 3~6MB | 4~6 个 |
| Brookesia 规模应用 | 4~8MB | 2~4 个 |

素材（音乐、波形数据、图片包）不该塞进 app 二进制：它们属于数据，后续走单独的资源分区或外置存储，否则每次换 app 都要重刷一遍几百 MB 的东西。
