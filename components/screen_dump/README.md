# screen_dump

把当前屏幕软件渲染成 RGB565 从串口吐出来，给 README 截图和远程调试用。

```c
#include "screen_dump.h"

screen_dump_start();      // app_main 里，UI 起来之后调用
```

需要 `CONFIG_LV_USE_SNAPSHOT=y`（见各 app 的 `sdkconfig.defaults`）。

## 协议

终端里敲一个 `s`，或者用工具发（见下），固件输出：

```
@@SHOT w=466 h=466 stride=932 cf=18 len=434312 crc=1a2b3c4d
<base64，每行 128 字符，共 len 字节>
@@SHOT_END
```

`cf=18` 是 `LV_COLOR_FORMAT_RGB565`，小端；`stride` 可能大于 `w*2`（行末对齐），
解码时按 stride 逐行切。`crc` 是 `esp_rom_crc32_le(0, data, len)`，用来判断有没有被日志插花。

## 取图

```powershell
# Windows：先抓日志再解码（推荐，.NET 串口最稳）
.\tools\capture_log.ps1 -Send s -Seconds 25 -OutFile build\dump.log
python tools\shot.py --from-log build\dump.log --out apps\dash\screenshot.png
```

```bash
# 直接开串口（需要 pyserial）
python tools/shot.py --port /dev/ttyACM0 --out shot.png
```

出图是 466×466 的正方形，四角在圆屏上并不存在。README 里的设备外观预览是用
`python tools/device_mock.py <png>` 取内切圆贴进设备照片得到的（`*-device.jpg`）。

## 为什么这样实现

- **不读屏**：CO5300 走 QSPI，没有可靠的回读通道；app 又是局部刷新，显存里不存在完整一帧。
  `lv_snapshot_take()` 用软件渲染器把 screen 和子对象重画一遍，内容和屏幕一致。
- **不依赖 BSP 的锁**：截图在 `lv_timer` 回调里执行，本来就跑在 LVGL 任务上，天然独占 LVGL。
  代价是截图那一两秒界面会停住——调试动作，可以接受；好处是组件与板卡解耦。
- **自己分配画布**：不用 `lv_snapshot_take()`（它内部走 LVGL 的分配器）。有的 app 把 LVGL
  配成内置内存池（`CONFIG_LV_USE_STDLIB_MALLOC=n`，比如 gmeter），434KB 一定分不出来，
  `lv_snapshot_take()` 直接返回 `NULL`，只留下一行 `@@SHOT_ERR snapshot failed`。
  现在改用 `heap_caps_malloc(..., MALLOC_CAP_SPIRAM)` + `lv_draw_buf_init()` +
  `lv_snapshot_take_to_draw_buf()`，内存自己出，不看各 app 的 LVGL 配置。
- **必须节流**：434KB 原始数据 base64 后是 579KB 文本。一开始整帧一口气写出去，直接把主机
  读端打爆——pyserial 的 `read()` 会无视 `timeout` 永久卡住，.NET 那边 20 秒收不到一行。
  现在每写 4KB `fflush` + `vTaskDelay(1)`，整帧约 1.5 秒，主机侧配合 64KB 读缓冲就稳了。
  另外 `@@SHOT` 头单独 `fflush` 一次，保证它先到。

## 影响

- flash 约 +2KB，运行时多一个 3KB 栈的任务；
- 截图时切到 LVGL 任务里做 434KB 的软件渲染并限速输出，动画会卡一两秒（仅发 `s` 时）。

不想带这个能力就不在 `PRIV_REQUIRES` 里链接它，也不需要打开 `CONFIG_LV_USE_SNAPSHOT`。
