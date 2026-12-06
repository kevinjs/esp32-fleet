# labs（归档）

这里放仓库的历史部分，**不在 v1 的发布矩阵里**：`aictl` 不构建它，`aictl check` 不校验它，
`assets/` 里也没有它的发布件。

| 目录 | 为什么归档 |
| --- | --- |
| [`music`](music) | 独立音乐 app。播放器界面与音频流水已经抽成 `components/music_ui` + `components/audio_player`，被 `apps/game` 的第 0 页取代；再单独装一个 music 只会多一份重复代码 |

## 注意

`music` 是按**搬迁前的布局**写的：工程里 `EXTRA_COMPONENT_DIRS` 仍指向 `../components`，
所以直接 `idf.py build` 会找不到组件；素材目录的旧名 `storage_src/` 现在叫 `assets/`。
要用的话先按 `apps/<id>/` 的结构重排（参考 `examples/hello-app`），再补 `app.json` 让它进入发布矩阵。

保留它的唯一理由是里面的实现细节（DLNA 投屏链路、圆周律动、音画同步）还有参考价值，
这部分已经整理进 [`../docs/zh/music-app-development.md`](../docs/zh/music-app-development.md)。

> ESP-Brookesia 的 JavaScript 版小智前端（原 `xiaozhi-ui`）已删除：功能被原生实现
> [`apps/xiaozhi`](../apps/xiaozhi) 覆盖，且需要 Node 工具链，与本仓库"一个 app 一个 ESP-IDF 工程"
> 的契约不一致。历史实现在 `esp32_apps_labs` 私有仓里可查。
