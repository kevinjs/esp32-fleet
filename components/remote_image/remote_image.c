/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "remote_image.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_jpeg_dec.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "remote.image";

#define RI_HTTP_BUF         (4 * 1024)
#define RI_JPEG_MAX         (512 * 1024)   /* 单张封面原始数据上限，超了放弃 */
#define RI_TASK_STACK       (6 * 1024)
#define RI_TASK_PRIO        3              /* 低于 LVGL(6) / FFT(4)：只在界面有空时跑 */
#define RI_TASK_CORE        1              /* 与界面同核，绝不碰核 0 的音频通路 */
#define RI_HTTP_TIMEOUT_MS  8000
#define RI_MIN_SIDE         32
#define RI_MAX_SIDE_LIMIT   240
#define RI_TIME_VALID_MIN   1700000000   /* 2023-11；没校时的芯片时间是 1970 */
#define RI_FULL_MAX         (2 * 1024 * 1024)   /* 1:1 解码缓冲上限：超过 1000x1000 的封面直接放弃 */

typedef struct {
    char url[REMOTE_IMAGE_URL_MAX];
} ri_req_t;

typedef struct {
    lv_image_dsc_t dsc;
    uint8_t       *pixels;      /* RGB565，PSRAM */
    uint32_t       cap;         /* 缓冲容量（解码后 dsc.data_size 会缩成实际大小） */
    uint32_t       gen;
} ri_slot_t;

static QueueHandle_t s_q = NULL;
static TaskHandle_t  s_task = NULL;
static ri_slot_t     s_slots[2];
static int           s_fill = 0;                 /* 下一次写哪一块（永远 != s_active） */
static volatile int  s_active = -1;              /* 界面读：-1 = 没有封面 */
static uint32_t      s_gen = 0;
static int           s_max_side = 128;
static uint8_t      *s_jpeg = NULL;              /* 下载缓冲，首次用到时按需分配 */
static uint8_t      *s_full = NULL;              /* 1:1 解码缓冲（PSRAM），按需扩容后复用 */
static uint32_t      s_full_cap = 0;
static char          s_want[REMOTE_IMAGE_URL_MAX];
static portMUX_TYPE  s_mux = portMUX_INITIALIZER_UNLOCKED;

/* -------------------------------------------------------------------------- */
/*  下载                                                                       */
/* -------------------------------------------------------------------------- */

/**
 * @brief https 之前等一次系统时间。
 *
 * 板子没有 RTC：刚联网时系统时间是 1970，X.509 校验一律判"证书还没生效"，
 * 握手会直接失败（日志 ESP_ERR_HTTP_CONNECT）。调用方在联网后已经起了 SNTP，
 * 这里最多等 5 s 让它落定；纯 http 不需要时间，不用等。
 */
static void ri_wait_clock(void)
{
    if (time(NULL) >= RI_TIME_VALID_MIN) {
        return;
    }
    for (int i = 0; i < 20; i++) {
        vTaskDelay(pdMS_TO_TICKS(250));
        if (time(NULL) >= RI_TIME_VALID_MIN) {
            return;
        }
    }
    ESP_LOGW(TAG, "clock still 1970, https handshake will fail");
}

static esp_err_t ri_download(const char *url, uint8_t **out, size_t *out_len)
{
    if (url != NULL && strncmp(url, "https:", 6) == 0) {
        ri_wait_clock();
    }

    if (s_jpeg == NULL) {
        s_jpeg = heap_caps_malloc(RI_JPEG_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_jpeg == NULL) {
            /* PSRAM 都拿不到就别试了，内部 RAM 更不可能 */
            ESP_LOGW(TAG, "download buffer alloc failed (%d KB)", RI_JPEG_MAX / 1024);
            return ESP_ERR_NO_MEM;
        }
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = RI_HTTP_TIMEOUT_MS,
        .buffer_size = RI_HTTP_BUF,
        .buffer_size_tx = 512,
        .crt_bundle_attach = esp_crt_bundle_attach,   /* 证书包已随 wpa_supplicant 链进来，不额外涨体积 */
        .user_agent = "ESP32-Music/0.1",
    };

    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        return ESP_FAIL;
    }

    esp_err_t err = ESP_FAIL;
    size_t total = 0;

    /*
     * 手动 open/read 不会自动跟 302（那个是 esp_http_client_perform 的行为），
     * 而封面 CDN 基本都是 302 跳到真正的节点，所以这里自己跟 3 跳。
     */
    for (int hop = 0; hop < 4; hop++) {
        const esp_err_t oerr = esp_http_client_open(cli, 0);
        if (oerr != ESP_OK) {
            ESP_LOGW(TAG, "open failed (hop %d): %s  %.80s", hop, esp_err_to_name(oerr), url);
            goto done;
        }
        const int clen = esp_http_client_fetch_headers(cli);
        const int status = esp_http_client_get_status_code(cli);

        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            if (esp_http_client_set_redirection(cli) != ESP_OK) {
                ESP_LOGW(TAG, "redirect #%d unusable (http %d)", hop, status);
                goto done;
            }
            esp_http_client_close(cli);
            continue;
        }
        if (status != 200) {
            ESP_LOGW(TAG, "http %d: %.80s", status, url);
            goto done;
        }

        total = 0;
        while (total < RI_JPEG_MAX) {
            if (clen > 0 && total >= (size_t)clen) {
                break;
            }
            const int r = esp_http_client_read(cli, (char *)s_jpeg + total, RI_JPEG_MAX - total);
            if (r < 0) {
                ESP_LOGW(TAG, "read failed at %u B", (unsigned)total);
                goto done;
            }
            if (r == 0) {
                break;      /* 连接提前关了 */
            }
            total += (size_t)r;
        }

        if (total < 128) {
            ESP_LOGW(TAG, "too small (%u B, clen %d)", (unsigned)total, clen);
            goto done;
        }
        if (clen > 0 && total < (size_t)clen) {
            ESP_LOGW(TAG, "short read %u/%d B (继续按已收到的解)", (unsigned)total, clen);
        }
        err = ESP_OK;
        break;
    }

done:
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    if (err == ESP_OK) {
        *out = s_jpeg;
        *out_len = total;
    }
    return err;
}

/* -------------------------------------------------------------------------- */
/*  解码                                                                       */
/* -------------------------------------------------------------------------- */

/**
 * @brief 盒式缩放（只缩不放）：把原图的 (sx,sy)+side×side 区域缩成 dst(dw x dh)，RGB565。
 *
 * 每块平均几十个像素，正好起到抗锯齿的作用；比双线性取一个点更适合缩图。
 */
static void ri_box_scale(const uint16_t *src, int stride, int sx, int sy, int side,
                         uint16_t *dst, int dw, int dh)
{
    for (int y = 0; y < dh; y++) {
        const int y0 = sy + y * side / dh;
        int y1 = sy + (y + 1) * side / dh;
        if (y1 <= y0) {
            y1 = y0 + 1;
        }
        if (y1 > sy + side) {
            y1 = sy + side;
        }
        for (int x = 0; x < dw; x++) {
            const int x0 = sx + x * side / dw;
            int x1 = sx + (x + 1) * side / dw;
            if (x1 <= x0) {
                x1 = x0 + 1;
            }
            if (x1 > sx + side) {
                x1 = sx + side;
            }
            uint32_t r = 0;
            uint32_t g = 0;
            uint32_t b = 0;
            uint32_t n = 0;
            for (int yy = y0; yy < y1; yy++) {
                const uint16_t *row = src + (size_t)yy * stride;
                for (int xx = x0; xx < x1; xx++) {
                    const uint16_t v = row[xx];
                    r += (v >> 11) & 0x1Fu;
                    g += (v >> 5) & 0x3Fu;
                    b += v & 0x1Fu;
                    n++;
                }
            }
            dst[(size_t)y * dw + x] = (uint16_t)(((r / n) << 11) | ((g / n) << 5) | (b / n));
        }
    }
}

static esp_err_t ri_decode(const uint8_t *jpg, size_t len, ri_slot_t *slot)
{
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;   /* 与 LVGL 的 RGB565 同字节序 */

    jpeg_dec_handle_t dec = NULL;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) {
        return ESP_FAIL;
    }

    /* 第一遍只读头：拿到原图尺寸，才知道要缩多少 */
    jpeg_dec_io_t io = { 0 };
    io.inbuf = (uint8_t *)jpg;
    io.inbuf_len = (int)len;
    jpeg_dec_header_info_t info = { 0 };
    if (jpeg_dec_parse_header(dec, &io, &info) != JPEG_ERR_OK) {
        ESP_LOGW(TAG, "bad jpeg header (progressive?)");
        jpeg_dec_close(dec);
        return ESP_FAIL;
    }
    const int ow = info.width;
    const int oh = info.height;

    int out_len = 0;
    if (ow <= 0 || oh <= 0 || jpeg_dec_get_outbuf_len(dec, &out_len) != JPEG_ERR_OK ||
            out_len <= 0 || out_len > RI_FULL_MAX) {
        ESP_LOGW(TAG, "cover too big to decode 1:1 (%dx%d)", ow, oh);
        jpeg_dec_close(dec);
        return ESP_FAIL;
    }

    /*
     * 一律 1:1 解码再自己缩。
     * 解码器自带的 scale 只接受"原图尺寸 / 1..8 且两维都是 8 的倍数"，
     * 500x500、300x300 这种常见封面根本凑不出来（会返回 INVALID_PARAM），
     * 与其按图猜一遍，不如固定走这条可控的路径。
     */
    if (out_len > (int)s_full_cap) {
        /* S3 上解码输出必须 16 字节对齐，否则 jpeg_dec_process 直接返回 INVALID_PARAM */
        uint8_t *buf = heap_caps_aligned_alloc(16, (size_t)out_len,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf == NULL) {
            ESP_LOGW(TAG, "decode buffer alloc failed (%d KB)", out_len / 1024);
            jpeg_dec_close(dec);
            return ESP_FAIL;
        }
        if (s_full != NULL) {
            heap_caps_free(s_full);
        }
        s_full = buf;
        s_full_cap = (uint32_t)out_len;
    }

    /*
     * 注意：不能重置 io。jpeg_dec_parse_header 会把 io 里的读指针推到扫描数据处，
     * 这里只补 outbuf；重置成 {inbuf=开头} 会让解码器把 marker 当熵编码数据吃，
     * 最后报 JPEG_ERR_NO_MORE_DATA(-3)。
     */
    io.outbuf = s_full;
    io.out_size = out_len;
    const jpeg_error_t ret = jpeg_dec_process(dec, &io);
    jpeg_dec_close(dec);
    if (ret != JPEG_ERR_OK) {
        ESP_LOGW(TAG, "decode failed: %d (progressive JPEG?)", (int)ret);
        return ESP_FAIL;
    }

    /*
     * 居中裁成正方形，再按 max_side 缩（小图不放大）。
     *
     * 为什么必须是正方形、且由这里定尺寸：界面把封面裁成圆形显示，而 LVGL 的
     * 软件渲染只有在"图片不缩放"时才走圆角蒙版（lv_draw_sw_img 的 radius 分支
     * 要求 transformed == false）。交给界面去缩放，圆形裁切就被忽略，封面会
     * 画成一个方块。这里直接输出正方形、且不超过 max_side 的图，界面 1:1 贴上。
     */
    const int side = (ow < oh) ? ow : oh;
    const int sx = (ow - side) / 2;
    const int sy = (oh - side) / 2;
    int d = (side > s_max_side) ? s_max_side : side;
    if (d < 8) {
        d = 8;
    }

    ri_box_scale((const uint16_t *)s_full, ow, sx, sy, side, (uint16_t *)slot->pixels, d, d);

    slot->dsc.header.w = (uint16_t)d;
    slot->dsc.header.h = (uint16_t)d;
    slot->dsc.header.stride = (uint16_t)(d * 2);
    slot->dsc.data_size = (uint32_t)d * d * 2;
    slot->dsc.data = slot->pixels;
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/*  任务                                                                       */
/* -------------------------------------------------------------------------- */

static void ri_publish(ri_slot_t *slot)
{
    slot->gen = ++s_gen;
    const int idx = (int)(slot - s_slots);
    taskENTER_CRITICAL(&s_mux);
    s_active = idx;
    taskEXIT_CRITICAL(&s_mux);
    s_fill = idx ^ 1;
}

static void ri_task(void *arg)
{
    (void)arg;
    ri_req_t req;

    while (true) {
        if (xQueueReceive(s_q, &req, portMAX_DELAY) != pdPASS) {
            continue;
        }
        if (req.url[0] == '\0') {
            continue;
        }

        const int64_t t0 = esp_timer_get_time();
        uint8_t *jpg = NULL;
        size_t len = 0;
        if (ri_download(req.url, &jpg, &len) != ESP_OK) {
            continue;
        }
        ri_slot_t *slot = &s_slots[s_fill];
        if (ri_decode(jpg, len, slot) != ESP_OK) {
            continue;
        }
        ri_publish(slot);
        ESP_LOGI(TAG, "cover ready: %ux%u from %u KB in %u ms",
                 (unsigned)slot->dsc.header.w, (unsigned)slot->dsc.header.h,
                 (unsigned)(len / 1024), (unsigned)((esp_timer_get_time() - t0) / 1000));
        /* 让界面先取走这一块，再允许复用另一块 */
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

/* -------------------------------------------------------------------------- */
/*  对外接口                                                                   */
/* -------------------------------------------------------------------------- */

esp_err_t remote_image_init(int max_side)
{
    if (max_side < RI_MIN_SIDE) {
        max_side = RI_MIN_SIDE;
    }
    if (max_side > RI_MAX_SIDE_LIMIT) {
        max_side = RI_MAX_SIDE_LIMIT;
    }
    s_max_side = max_side & ~7;
    if (s_max_side < RI_MIN_SIDE) {
        s_max_side = RI_MIN_SIDE;
    }

    for (int i = 0; i < 2; i++) {
        if (s_slots[i].pixels != NULL) {
            continue;
        }
        s_slots[i].pixels = heap_caps_aligned_alloc(16, (size_t)s_max_side * s_max_side * 2,
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_slots[i].pixels == NULL) {
            ESP_LOGE(TAG, "cover buffer alloc failed (%d KB)", s_max_side * s_max_side * 2 / 1024);
            return ESP_ERR_NO_MEM;
        }
        memset(&s_slots[i].dsc, 0, sizeof(s_slots[i].dsc));
        s_slots[i].dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_slots[i].dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_slots[i].dsc.data = s_slots[i].pixels;
        s_slots[i].cap = (uint32_t)s_max_side * s_max_side * 2;
        s_slots[i].dsc.data_size = s_slots[i].cap;
    }

    if (s_q == NULL) {
        s_q = xQueueCreate(1, sizeof(ri_req_t));
        if (s_q == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_task == NULL &&
            xTaskCreatePinnedToCore(ri_task, "remote.image", RI_TASK_STACK, NULL,
                                    RI_TASK_PRIO, &s_task, RI_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "ready: cover up to %d px, 2x%d KB PSRAM", s_max_side,
             s_max_side * s_max_side * 2 / 1024);
    return ESP_OK;
}

esp_err_t remote_image_load(const char *url)
{
    if (s_q == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (url == NULL || url[0] == '\0') {
        remote_image_clear();
        return ESP_OK;
    }
    if (s_active >= 0 && strncmp(url, s_want, sizeof(s_want) - 1) == 0) {
        return ESP_OK;      /* 同一张图，别重复拉 */
    }

    snprintf(s_want, sizeof(s_want), "%s", url);
    ri_req_t req = { 0 };
    snprintf(req.url, sizeof(req.url), "%s", url);
    if (xQueueOverwrite(s_q, &req) != pdPASS) {
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "fetch: %.100s", url);
    return ESP_OK;
}

void remote_image_clear(void)
{
    s_want[0] = '\0';
    taskENTER_CRITICAL(&s_mux);
    s_active = -1;
    s_gen++;
    taskEXIT_CRITICAL(&s_mux);
}

bool remote_image_get(remote_image_state_t *out)
{
    if (out == NULL) {
        return false;
    }
    taskENTER_CRITICAL(&s_mux);
    const int idx = s_active;
    if (idx >= 0) {
        out->dsc = &s_slots[idx].dsc;
        out->generation = s_slots[idx].gen;
    } else {
        out->dsc = NULL;
        out->generation = s_gen;
    }
    taskEXIT_CRITICAL(&s_mux);
    return out->dsc != NULL;
}
