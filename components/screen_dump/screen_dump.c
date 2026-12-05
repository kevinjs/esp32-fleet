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

    while (true) {
        const int c = fgetc(stdin);
        if (c == 's' || c == 'S') {
            s_pending = true;
        } else if (c < 0) {
            /* 没有数据时 fgetc 可能立刻返回 EOF，别把 CPU 空转满 */
            vTaskDelay(pdMS_TO_TICKS(50));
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
    if (lv_timer_create(shot_timer_cb, 100, NULL) == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(stdin_task, "shot.stdin", 3072, NULL, 2, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    ESP_LOGI(TAG, "ready: send 's' on the console to dump the screen");
    return ESP_OK;
}
