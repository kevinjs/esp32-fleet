# labs（归档）

这两个工程是仓库的历史部分，**不在 v1 的发布矩阵里**：`aictl` 不构建它们，`aictl check` 不校验它们，
`assets/` 里也没有它们的发布件。

| 目录 | 为什么归档 |
| --- | --- |
| [`music`](music) | 独立音乐 app。它的播放器界面与音频流水已经抽成 `components/music_ui` + `components/audio_player`，被 `apps/game` 的第 0 页取代；再单独装一个 music 只会多一份重复代码 |
| [`xiaozhi-ui`](xiaozhi-ui) | ESP-Brookesia v0.8 的 JavaScript 前端。功能被原生实现（`apps/xiaozhi`）覆盖，且需要 Node 工具链，与本仓库"一个 app 一个 ESP-IDF 工程"的契约不一致 |

## 注意

这两个工程里的相对路径（`..\storage_src\`、`..\components\`、`..\partitions\`）是**搬迁前的布局**，
直接跑会找不到目录。要用的话先按 `apps/<id>/` 的结构重排（参考 `examples/hello-app`），
再补 `app.json` 让它进入发布矩阵。

保留它们的唯一理由是里面的实现细节（DLNA 投屏链路、圆周律动、Brookesia 适配）还有参考价值。
