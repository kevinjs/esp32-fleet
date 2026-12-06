/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "screen_dump.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

/* lv_snapshot_take 的声明由 lvgl.h 带进来（内部就是 draw/lv_snapshot.h，
   在 LV_USE_SNAPSHOT 打开时生效），这里不要再单独 include 一次：
   那个相对路径在组件里解析不到。 */

static const char *TAG = "srcdump";

/* 每行 base64 的原始字节数：必须是 3 的倍数，96 -> 128 字符，一眼能数 */
#define SHOT_CHUNK 96

/* 一次性把 434KB 喷给 USB-CDC，会把 CDC 发送缓冲和主机侧的读循环一起打爆
   （实测：pyserial 的 read 直接卡住不再返回超时，.NET 那边一个字都收不到）。
   每写这么多字节就让出一次 CPU，整帧 466x466 大约 1.5 秒。 */
#define SHOT_YIELD_BYTES 4096

/* 主机一行命令最长多少字节 */
#define SHOT_LINE_MAX 48

/* 合成触摸：一段手势最多几步（含按下/抬起），约 30ms 一步 */
#define SHOT_TOUCH_MAX_STEPS 24

/*
 * 手势做完等多久再截图。翻页是"松手 -> 惯性 -> 吸附动画"，实测 900ms 还不够：
 * watch 的 pager 会在 1.5 页的位置被拍到（半屏是上一页、半屏是下一页）。
 * 1600ms 能稳定越过惯性和 220ms 吸附动画。
 */
#define SHOT_SETTLE_MS 1600

static const char B64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static volatile bool s_pending;
static bool s_started;

/* -------------------------------------------------------------------------- */

static void emit_b64(const uint8_t *src, size_t n)
{
    char out[SHOT_CHUNK / 3 * 4];

    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = ((uint32_t)src[i] << 16) |
                           ((i + 1 < n) ? ((uint32_t)src[i + 1] << 8) : 0) |
                           ((i + 2 < n) ? (uint32_t)src[i + 2] : 0);
        out[o++] = B64[(v >> 18) & 0x3F];
        out[o++] = B64[(v >> 12) & 0x3F];
        out[o++] = (i + 1 < n) ? B64[(v >> 6) & 0x3F] : '=';
        out[o++] = (i + 2 < n) ? B64[v & 0x3F] : '=';
    }
    fwrite(out, 1, o, stdout);
}

static void dump_now(void)
{
#if !LV_USE_SNAPSHOT
    printf("\n@@SHOT_ERR LV_USE_SNAPSHOT=n\n");
#else
    lv_obj_t *scr = lv_screen_active();
    const lv_color_format_t cf = LV_COLOR_FORMAT_RGB565;
    const uint32_t w = lv_obj_get_width(scr);
    const uint32_t h = lv_obj_get_height(scr);
    const uint32_t stride = lv_draw_buf_width_to_stride(w, cf);
    const size_t need = (size_t)stride * h;

    /* 自己出内存，不用 lv_snapshot_take 的内部 malloc：有的 app 把 LVGL 配成
       内置内存池（CONFIG_LV_USE_STDLIB_MALLOC=n），434KB 的 scratch 一定分不出来，
       lv_snapshot_take 直接返回 NULL。这里固定走 PSRAM，失败再退内部 RAM。 */
    void *mem = heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem == NULL) {
        mem = heap_caps_malloc(need, MALLOC_CAP_8BIT);
    }
    if (mem == NULL) {
        printf("\n@@SHOT_ERR no buffer (%u bytes)\n", (unsigned)need);
        return;
    }

    lv_draw_buf_t db;
    if (lv_draw_buf_init(&db, w, h, cf, stride, mem, need) != LV_RESULT_OK) {
        printf("\n@@SHOT_ERR draw_buf_init failed\n");
        heap_caps_free(mem);
        return;
    }
    if (lv_snapshot_take_to_draw_buf(scr, cf, &db) != LV_RESULT_OK) {
        printf("\n@@SHOT_ERR snapshot failed\n");
        heap_caps_free(mem);
        return;
    }

    const uint32_t sw = db.header.w;
    const uint32_t sh = db.header.h;
    const uint32_t sstride = db.header.stride;
    const size_t len = (size_t)sstride * sh;
    const uint32_t crc = esp_rom_crc32_le(0, db.data, len);

    printf("\n@@SHOT w=%u h=%u stride=%u cf=%u len=%u crc=%08x\n",
           (unsigned)sw, (unsigned)sh, (unsigned)sstride,
           (unsigned)db.header.cf, (unsigned)len, (unsigned)crc);
    fflush(stdout);

    size_t since_yield = 0;
    for (size_t off = 0; off < len; off += SHOT_CHUNK) {
        const size_t n = (len - off < SHOT_CHUNK) ? (len - off) : SHOT_CHUNK;
        emit_b64(db.data + off, n);
        fputc('\n', stdout);
        since_yield += n;
        if (since_yield >= SHOT_YIELD_BYTES) {
            since_yield = 0;
            fflush(stdout);
            vTaskDelay(1);
        }
    }
    printf("@@SHOT_END\n");
    fflush(stdout);

    heap_caps_free(mem);
    ESP_LOGI(TAG, "dumped %ux%u, %u bytes, crc=%08x", (unsigned)sw, (unsigned)sh,
             (unsigned)len, (unsigned)crc);
#endif
}

/* -------------------------------------------------------------------------- */
/*  合成触摸：让主机能"像手指一样"点一下、滑一下，再截图                       */
/* -------------------------------------------------------------------------- */

/*
 * 为什么要自己造一个 indev：要看一个 app 的第二屏、第三屏，就得真的翻页/点按钮，
 * 而翻页是 LVGL 的滚动/手势逻辑，只有 pointer indev 的按压-移动-抬起事件能驱动。
 * 这里注册第二个 LV_INDEV_TYPE_POINTER，read_cb 每调一次吐一步脚本，
 * 点和滑都走应用本来那条事件路径，不需要给每个 app 加"调试翻页"代码。
 */

typedef struct {
    uint8_t pressed;
    int16_t x;
    int16_t y;
} shot_step_t;

static shot_step_t s_steps[SHOT_TOUCH_MAX_STEPS];
static volatile int s_step_count;   /* 本段脚本步数，0 = 空闲 */
static volatile int s_step_pos;     /* 已经吐出去的步数 */
static int16_t s_last_x, s_last_y;

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;

    const int pos = s_step_pos;
    if (pos < s_step_count) {
        s_last_x = s_steps[pos].x;
        s_last_y = s_steps[pos].y;
        data->point.x = s_last_x;
        data->point.y = s_last_y;
        data->state = s_steps[pos].pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        s_step_pos = pos + 1;
    } else {
        /* 空闲：保持最后位置并松开，别让 LVGL 看到坐标突然跳到 (0,0) */
        data->point.x = s_last_x;
        data->point.y = s_last_y;
        data->state = LV_INDEV_STATE_RELEASED;
    }
    data->continue_reading = false;
}

static bool touch_idle(void)
{
    return s_step_pos >= s_step_count;
}

/** @brief 点一下：按下 -> 按住一帧 -> 抬起（中间那步让 scroll/tap 判定有稳定点） */
static bool script_tap(int x, int y)
{
    if (!touch_idle() || x < 0 || y < 0 || x > 4096 || y > 4096) {
        return false;
    }
    s_step_count = 0;
    s_steps[0] = (shot_step_t){ 1, (int16_t)x, (int16_t)y };
    s_steps[1] = (shot_step_t){ 1, (int16_t)x, (int16_t)y };
    s_steps[2] = (shot_step_t){ 0, (int16_t)x, (int16_t)y };
    s_step_pos = 0;
    s_step_count = 3;
    return true;
}

/** @brief 拖一段：从 (x,y) 起，每步走 (dx,dy)，共 n 步，然后抬起 */
static bool script_drag(int x, int y, int dx, int dy, int n)
{
    if (!touch_idle() || x < 0 || y < 0 || x > 4096 || y > 4096) {
        return false;
    }
    if (n < 1) {
        n = 1;
    }
    if (n > SHOT_TOUCH_MAX_STEPS - 2) {
        n = SHOT_TOUCH_MAX_STEPS - 2;
    }

    s_step_count = 0;
    int k = 0;
    s_steps[k++] = (shot_step_t){ 1, (int16_t)x, (int16_t)y };
    for (int i = 1; i <= n; i++) {
        s_steps[k++] = (shot_step_t){ 1, (int16_t)(x + dx * i), (int16_t)(y + dy * i) };
    }
    s_steps[k++] = (shot_step_t){ 0, (int16_t)(x + dx * n), (int16_t)(y + dy * n) };
    s_step_pos = 0;
    s_step_count = k;
    return true;
}

/** @brief 等这段手势跑完，再等界面稳定，然后让 LVGL 任务截图 */
static void wait_and_dump(void)
{
    while (!touch_idle()) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(SHOT_SETTLE_MS));
    s_pending = true;
}

static void handle_line(const char *line)
{
    int x, y, dx, dy, n;

    if (line[0] == 'c' && sscanf(line + 1, "%d %d", &x, &y) == 2) {
        if (script_tap(x, y)) {
            ESP_LOGI(TAG, "tap %d,%d", x, y);
            wait_and_dump();
        }
        return;
    }
    if (line[0] == 'd' && sscanf(line + 1, "%d %d %d %d %d", &x, &y, &dx, &dy, &n) == 5) {
        if (script_drag(x, y, dx, dy, n)) {
            ESP_LOGI(TAG, "drag %d,%d step %d,%d x%d", x, y, dx, dy, n);
            wait_and_dump();
        }
        return;
    }
    ESP_LOGW(TAG, "unknown command: %s", line);
}

/* 跑在 LVGL 任务里（lv_timer_handler 的上下文），独占 LVGL，不用额外上锁 */
static void shot_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_pending) {
        return;
    }
    s_pending = false;
    dump_now();
}

static void stdin_task(void *arg)
{
    (void)arg;

    char line[SHOT_LINE_MAX];
    int len = 0;

    while (true) {
        const int c = fgetc(stdin);

        if (c < 0) {
            /* 没有数据时 fgetc 可能立刻返回 EOF，别把 CPU 空转满 */
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        /* 's' 任何位置都当截图命令，这样主机发单个字符、不带换行也能用 */
        if (c == 's' || c == 'S') {
            s_pending = true;
            continue;
        }
        if (c == '\r') {
            continue;
        }
        if (c != '\n') {
            if (len < (int)sizeof(line) - 1) {
                line[len++] = (char)c;
            }
            continue;
        }

        line[len] = '\0';
        len = 0;
        if (line[0] != '\0') {
            handle_line(line);
        }
    }
}

/* -------------------------------------------------------------------------- */

void screen_dump_request(void)
{
    s_pending = true;
}

esp_err_t screen_dump_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    lv_display_t *disp = lv_display_get_default();
    if (disp != NULL) {
        s_last_x = (int16_t)(lv_display_get_horizontal_resolution(disp) / 2);
        s_last_y = (int16_t)(lv_display_get_vertical_resolution(disp) / 2);
    }

    lv_indev_t *indev = lv_indev_create();
    if (indev == NULL) {
        return ESP_ERR_NO_MEM;
    }
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, touch_read_cb);

    if (lv_timer_create(shot_timer_cb, 100, NULL) == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(stdin_task, "shot.stdin", 4096, NULL, 2, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    ESP_LOGI(TAG, "ready: 's' = dump, 'c X Y' = tap, 'd X Y DX DY N' = drag (each dumps after)");
    return ESP_OK;
}
