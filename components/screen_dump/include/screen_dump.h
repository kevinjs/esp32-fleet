/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * screen_dump · 把当前屏幕软件渲染成 RGB565 并从串口吐出（调试用）
 *
 * 为什么不用读屏：CO5300 走 QSPI，没有可靠的读回通道；而且 app 用的是局部刷新，
 * 显存里从来不存在"一整帧"。所以走 LVGL 的 lv_snapshot_take()——它用软件渲染器
 * 把当前 screen 及其子对象重新画进一块缓冲区，与真实显示内容一致。
 *
 * 为什么不需要上锁：截图在 lv_timer 回调里做，而 lv_timer_handler() 由 LVGL 任务调用，
 * 天然独占 LVGL。代价是截图那 ~0.5 s 界面会卡住（调试动作，可接受），
 * 换来的是不用依赖 BSP 的 bsp_display_lock()，组件保持板卡无关。
 *
 * 用法：
 *     screen_dump_start();        // app_main 里，UI 起来之后
 *     # 终端里敲一个小写 s（或跑 tools/shot.py），固件回：
 *     @@SHOT w=466 h=466 stride=932 cf=18 len=434312 crc=1a2b3c4d
 *     <base64，每行 128 字符>
 *     @@SHOT_END
 *
 * 还能驱动触摸（要看第二屏、第三屏时用，一条命令 = 一次操作 + 一张截图）：
 *     c 233 233                  # 在 (233,233) 点一下
 *     d 233 300 0 -30 8          # 从 (233,300) 起，每步上移 30px 共 8 步（= 上滑）
 *
 * 命令都走一个自己注册的 LV_INDEV_TYPE_POINTER，按下/移动/抬起是真实的 LVGL 事件，
 * 所以翻页、按钮都走应用本来那条路径，不需要给 app 加调试用的翻页代码。
 *
 * 需要 CONFIG_LV_USE_SNAPSHOT=y，否则 start() 返回 ESP_ERR_NOT_SUPPORTED。
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动截图服务：一个任务读 stdin，收到 's' 截图，'c'/'d' 先操作再截图。
 *
 * 重复调用无副作用（只启动一次）。
 */
esp_err_t screen_dump_start(void);

/** @brief 触发一次截图（给按键/其他逻辑用，等价于在终端敲 s）。 */
void screen_dump_request(void);

#ifdef __cplusplus
}
#endif
