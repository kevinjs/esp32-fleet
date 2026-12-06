# game · 音乐 + 律动弹球

一个进程、两页：第 0 页是音乐播放器（DLNA 投屏 / 封面 / 圆周律动），第 1 页是律动弹球
（弧面跟着同一路音频的频谱跳）。左右滑动切页，**音频会话只有一个**，切页不断音、也不掉投屏。

| 第 0 页 · 音乐（投屏播放中） | 第 1 页 · 律动弹球 |
| --- | --- |
| <img src="screenshot-device.jpg" width="260"> | <img src="screenshot-2-device.jpg" width="260"> |

## 为什么合并

原来 `music` 和 `game` 是两个独立镜像：来回切必须经 selector 写 ota 槽再重启，音乐必然中断
（解码器、DLNA 连接、封面全重建），而且各自带一套 LVGL / lwIP / TLS / 解码器——实测重复机器码
约 1.5 MB。合并成一个镜像后，切页只是 LVGL 换个 screen。

## 构建与烧录

```powershell
python tools\aictl.py build game
python tools\aictl.py deploy game --slot 0 --port COM3
```

## 结构

| 文件 | 作用 |
| --- | --- |
| `main/main.c` | 启动顺序：NVS/boot_switch → IMU 采样 → 界面 → 播放器 + 投屏 |
| `main/game_ui.c` | 两页界面、左右滑动切页 |
| `main/game_logic.c` | 弹球物理与得分 |
| `main/game_imu.c` | QMI8658 采样（只用重力方向） |
| `main/game_audio.c` | 音频会话胶水：解码 → I2S，频谱喂给律动 |

共享组件：`components/audio_player`（三段流水 + 抖动缓冲）、`components/music_ui`（播放器界面，
与独立 music app 共用一份源码）、`components/dlna_renderer`（投屏协议）。

## 启动顺序里的坑

每一步都不阻塞后面的逻辑，但第 3 步"首帧出来即算启动成功"决定了 `boot_switch` 的失败兜底：
界面没起来就重启换槽，不会卡在黑洞里。改启动顺序时别把界面初始化挪到播放器之后。
