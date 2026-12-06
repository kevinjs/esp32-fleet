# dash · 车载动态仪表

IMU 驱动的车辆动态显示：路面 + 地平线随横摆/加速变化，外环六段随动力方向呼吸，G 球指示合力方向。

硬件：Waveshare ESP32-S3-Touch-AMOLED-1.75C（ESP32-S3R8 / 466×466 AMOLED / QMI8658）。

<img src="screenshot-device.jpg" width="340">

## 构建与烧录

```powershell
python tools\aictl.py build dash                # 产物 build/esp32s3-amoled175/dash.bin
python tools\aictl.py deploy dash --slot 0 --port COM3
```

发布进镜像库（在 selector 里点选安装）：

```powershell
Copy-Item build\esp32s3-amoled175\dash.bin assets\app-dash-0.1.10.bin
python tools\aictl.py pack --flash --port COM3
```

> 同 id 只能留一份 `.bin`；换版本时把旧的挪进 `assets/_archive/`。
> 版本号只在 [`app.json`](./app.json) 改，`tools/aictl.py check` 会校验它与 `CMakeLists.txt` 是否一致。

## 结构

| 文件 | 作用 |
| --- | --- |
| `main/dash_scene.c` | 场景渲染：道路/地平线/外环/刻度/G 球，脏区按 `UI_FLUSH_LINES` 对齐 |
| `main/dash_imu.c` | 感知层：200 Hz 采样、Mahony 姿态、安装标定（存 nvs）、质量分级 |
| `main/main.c` | 入口、LVGL 适配、按键、每秒统计行 |
| `main/dash_config.h` | 可调几何与配色常量 |

## 两个已经踩过的坑

**脏区必须整页宽 × 纵向窄带。** 定宽窗口在这块屏上会把元素写成半新半旧（看着像抽动），
`y1` 一变所有窗口边界平移 2px，固定元素就上下抽 1~2px。0.1.5/0.1.6 的结论文档在
[`../../docs/zh/`](../../docs) 与 `CMakeLists.txt` 的版本历史里。

**IMU 加速度标度必须三轴统一。** 逐轴标定会把模长误差全记到与重力最对齐的那根轴，
倾斜标定后平放 `|f|` 塌陷 → `trust` 恒 0 → 融合停止修正 → 姿态静止漂到 28°。
0.1.10 改成统一标度（`1/|f|`，限幅 0.85~1.15）并把 `CAL_VERSION` 提到 4（旧标定作废）。

## 标定

第一次上电、或换了安装角度后：**短按 BOOT** 重做安装标定（要求设备静止，约 1 s）。
标定结果存 nvs，长按 BOOT 3 s 回 selector 不影响。顶栏 `DEGRADED` 表示最近 4 s 没拿到
可用修正（晃动太剧烈或标定失效），恢复需稳定 0.8 s。
