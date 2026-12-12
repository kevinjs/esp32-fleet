/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "kodi_client.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

static const char *TAG = "kodictl.rpc";

#define RPC_TIMEOUT_MS   4000
#define RPC_BODY_MAX     1024
#define RPC_RESP_MAX     4096
#define POLL_INTERVAL_MS 1000
#define RETRY_INTERVAL_MS 5000
/* 连续多少次轮询失败才认定断线。Kodi 忙（切片、扫库）或 Wi-Fi 抖一下，
   单次请求可能直接超时；这时把状态打成 ERROR 会让界面跳「无法连接」，
   5 秒后 ping 通又跳回「已连接」—— 就是用户看到的「频繁连接中/连接失败」。
   3 次 = 最长容忍约 3 秒的抖动，真断线（Kodi 关机）也只是晚 2 秒报出来。 */
#define POLL_FAIL_TOLERANCE 3

typedef enum {
    RPC_OK = 0,
    RPC_AUTH,   /* 401 */
    RPC_ERROR,  /* 网络 / HTTP / 解析 */
} rpc_result_t;

typedef struct {
    char method[40];
    char params[192];
} kodi_cmd_t;

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_queue;
static TaskHandle_t s_task;
static kodi_target_t s_target;
static bool s_need_connect;
static kodi_state_t s_state;
static kodi_status_t s_status;
static char s_last_error[64];

/* -------------------------------------------------------------------------- */
/*  小工具                                                                     */
/* -------------------------------------------------------------------------- */

static void lock(void)
{
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

static void copy_str(char *dst, size_t dst_size, const char *src)
{
    if (dst_size == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_size, "%s", src);
}

static void set_state(kodi_state_t state, const char *error)
{
    lock();
    s_state = state;
    if (error != NULL && error[0] != '\0') {
        copy_str(s_last_error, sizeof(s_last_error), error);
    } else if (state == KODI_STATE_READY) {
        s_last_error[0] = '\0';
    }
    unlock();
}

static void set_error_text(const char *text)
{
    lock();
    copy_str(s_last_error, sizeof(s_last_error), text);
    unlock();
}

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* -------------------------------------------------------------------------- */
/*  HTTP JSON-RPC                                                              */
/* -------------------------------------------------------------------------- */

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} http_buf_t;

static esp_err_t http_event(esp_http_client_event_t *evt)
{
    http_buf_t *ctx = (http_buf_t *)evt->user_data;
    if (ctx == NULL) {
        return ESP_OK;
    }

    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        const size_t room = ctx->cap - ctx->len - 1;
        const size_t n = (size_t)evt->data_len < room ? (size_t)evt->data_len : room;
        if (n > 0) {
            memcpy(ctx->buf + ctx->len, evt->data, n);
            ctx->len += n;
            ctx->buf[ctx->len] = '\0';
        }
    }
    return ESP_OK;
}

static rpc_result_t rpc_post(const kodi_target_t *t, const char *body,
                             char *resp, size_t resp_size)
{
    if (resp_size > 0) {
        resp[0] = '\0';
    }

    char url[128];
    snprintf(url, sizeof(url), "http://%s:%u/jsonrpc", t->host, (unsigned)t->port);

    http_buf_t ctx = { .buf = resp, .cap = resp_size, .len = 0 };

    /* 认证交给 esp_http_client：它会先发一个不带凭据的请求，收到 401 的
       WWW-Authenticate: Basic challenge 后再带 Authorization 重发。
       手动塞 Authorization 头会和它的自动认证流程打架，日志里会一直刷
       "This authentication method is not supported"。 */
    const bool use_auth = (t->user[0] != '\0' || t->pass[0] != '\0');

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = RPC_TIMEOUT_MS,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .event_handler = http_event,
        .user_data = &ctx,
        .username = use_auth ? t->user : NULL,
        .password = use_auth ? t->pass : NULL,
        .auth_type = use_auth ? HTTP_AUTH_TYPE_BASIC : HTTP_AUTH_TYPE_NONE,
        /* 凭据错时 Kodi 会一直回 401，默认会重试 10 次才放弃，
           每次都拖慢一轮轮询。这里只允许带认证重发一次。 */
        .max_authorization_retries = 1,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        set_error_text("HTTP init failed");
        return RPC_ERROR;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "application/json");

    esp_http_client_set_post_field(client, body, (int)strlen(body));

    const esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        set_error_text(esp_err_to_name(err));
        return RPC_ERROR;
    }
    if (status == 401 || status == 403) {
        set_error_text("auth failed");
        return RPC_AUTH;
    }
    if (status < 200 || status >= 300) {
        char msg[48];
        snprintf(msg, sizeof(msg), "HTTP %d", status);
        set_error_text(msg);
        return RPC_ERROR;
    }
    return RPC_OK;
}

static rpc_result_t rpc_ping(const kodi_target_t *t)
{
    static const char body[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"JSONRPC.Ping\"}";
    char resp[512];

    const rpc_result_t r = rpc_post(t, body, resp, sizeof(resp));
    if (r != RPC_OK) {
        return r;
    }

    cJSON *root = cJSON_Parse(resp);
    if (root == NULL) {
        set_error_text("bad JSON");
        return RPC_ERROR;
    }

    const bool has_error = cJSON_GetObjectItem(root, "error") != NULL;
    const cJSON *result = cJSON_GetObjectItem(root, "result");
    const bool ok = cJSON_IsString(result) && strcmp(result->valuestring, "pong") == 0;
    cJSON_Delete(root);

    if (!ok || has_error) {
        set_error_text("not Kodi JSON-RPC");
        return RPC_ERROR;
    }
    return RPC_OK;
}

/* -------------------------------------------------------------------------- */
/*  命令队列                                                                   */
/* -------------------------------------------------------------------------- */

static void enqueue(const char *method, const char *params)
{
    if (s_queue == NULL || method == NULL) {
        return;
    }

    kodi_cmd_t cmd = {0};
    copy_str(cmd.method, sizeof(cmd.method), method);
    if (params != NULL) {
        copy_str(cmd.params, sizeof(cmd.params), params);
    }

    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full, drop %s", method);
    }
}

void kodi_client_nav(const char *action)
{
    if (action == NULL) {
        return;
    }
    /* Kodi 的 Input.ExecuteAction 枚举里只有 back / menu / previousmenu / select 这些，
       没有 "home"。之前按 home 发过去 Kodi 回 Invalid params，界面上就是「点了没反应」。
       回主屏要用独立的 Input.Home（无参数）。 */
    if (strcmp(action, "home") == 0) {
        enqueue("Input.Home", "{}");
        return;
    }
    char params[96];
    snprintf(params, sizeof(params), "{\"action\":\"%s\"}", action);
    enqueue("Input.ExecuteAction", params);
}

void kodi_client_play_pause(void)
{
    int player = -1;
    lock();
    player = s_status.player_id;
    unlock();

    if (player >= 0) {
        char params[48];
        snprintf(params, sizeof(params), "{\"playerid\":%d}", player);
        enqueue("Player.PlayPause", params);
    } else {
        enqueue("Input.ExecuteAction", "{\"action\":\"playpause\"}");
    }
}

void kodi_client_stop(void)
{
    int player = -1;
    lock();
    player = s_status.player_id;
    unlock();

    if (player >= 0) {
        char params[48];
        snprintf(params, sizeof(params), "{\"playerid\":%d}", player);
        enqueue("Player.Stop", params);
    }
}

void kodi_client_seek_percent(int percent)
{
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }

    int player = -1;
    lock();
    player = s_status.player_id;
    unlock();

    if (player >= 0) {
        char params[128];
        snprintf(params, sizeof(params),
                 "{\"playerid\":%d,\"value\":{\"percentage\":%d}}", player, percent);
        enqueue("Player.Seek", params);
    } else {
        /* 没有活动播放器时 Kodi 会直接拒掉，这里提前拦住，界面上也不会看着像点了没反应 */
        ESP_LOGW(TAG, "seek %d%% ignored: no active player", percent);
    }
}

/* 相对跳转（快退/快进）。用 Kodi 的 step 语义而不是 position±N：
   step 是 Kodi 自己的「跳过步长」设置，改了设置这里自动跟着变。 */
void kodi_client_seek_step(const char *step)
{
    if (step == NULL) {
        return;
    }
    /* 只认 Kodi 文档里的四个 step 名。名字是直接拼进 JSON 的，
       不设白名单等于给外部输入开了个注入口子。 */
    if (strcmp(step, "smallforward") != 0 && strcmp(step, "smallbackward") != 0 &&
            strcmp(step, "bigforward") != 0 && strcmp(step, "bigbackward") != 0) {
        return;
    }

    int player = -1;
    lock();
    player = s_status.player_id;
    unlock();

    if (player < 0) {
        return;
    }

    char params[128];
    snprintf(params, sizeof(params),
             "{\"playerid\":%d,\"value\":{\"step\":\"%s\"}}", player, step);
    enqueue("Player.Seek", params);
}

/* 直接设绝对值。滑杆/摇杆用它，避免 volume_delta 依赖 1 秒轮询快照导致的丢步：
   连点三次「+5」如果快照还没刷新，会连发三次同一个值，最终只加了 5。 */
void kodi_client_set_volume(int volume)
{
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 100) {
        volume = 100;
    }

    char params[48];
    snprintf(params, sizeof(params), "{\"volume\":%d}", volume);
    enqueue("Application.SetVolume", params);
}

void kodi_client_volume_delta(int delta)
{
    lock();
    int volume = s_status.volume;
    unlock();

    if (volume < 0) {
        volume = 50;
    }
    volume += delta;
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 100) {
        volume = 100;
    }

    char params[48];
    snprintf(params, sizeof(params), "{\"volume\":%d}", volume);
    enqueue("Application.SetVolume", params);
}

void kodi_client_mute(void)
{
    enqueue("Application.SetMute", "{\"mute\":\"toggle\"}");
}

void kodi_client_power(const char *action)
{
    if (action == NULL) {
        return;
    }
    if (strcmp(action, "shutdown") == 0) {
        enqueue("System.Shutdown", "{}");
    } else if (strcmp(action, "reboot") == 0) {
        enqueue("System.Reboot", "{}");
    }
}

/* -------------------------------------------------------------------------- */
/*  状态轮询                                                                   */
/* -------------------------------------------------------------------------- */

static cJSON *find_id(cJSON *root, int id)
{
    if (!cJSON_IsArray(root)) {
        return NULL;
    }
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, root) {
        const cJSON *jid = cJSON_GetObjectItem(item, "id");
        if (cJSON_IsNumber(jid) && jid->valueint == id) {
            return item;
        }
    }
    return NULL;
}

static const char *json_string(const cJSON *obj, const char *key)
{
    if (obj == NULL) {
        return NULL;
    }
    const cJSON *v = cJSON_GetObjectItem(obj, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static int json_int(const cJSON *obj, const char *key, int fallback)
{
    if (obj == NULL) {
        return fallback;
    }
    const cJSON *v = cJSON_GetObjectItem(obj, key);
    return cJSON_IsNumber(v) ? v->valueint : fallback;
}

static int64_t json_time_ms(const cJSON *obj)
{
    /* 播放器停在 0 时 Kodi 直接给数字 0，正常播放才给 {"hours":..,"minutes":..}。
       两种都要认，只认对象的话 position 会永远是 0。 */
    if (cJSON_IsNumber(obj)) {
        return (int64_t)(obj->valuedouble * 1000.0 + 0.5);
    }
    if (!cJSON_IsObject(obj)) {
        return 0;
    }
    const int64_t h = json_int(obj, "hours", 0);
    const int64_t m = json_int(obj, "minutes", 0);
    const int64_t s = json_int(obj, "seconds", 0);
    const int64_t ms = json_int(obj, "milliseconds", 0);
    return ((h * 60 + m) * 60 + s) * 1000 + ms;
}

static void build_subtitle(const cJSON *item, char *out, size_t out_size)
{
    out[0] = '\0';

    const char *show = json_string(item, "showtitle");
    if (show != NULL && show[0] != '\0') {
        const int season = json_int(item, "season", -1);
        const int episode = json_int(item, "episode", -1);
        if (season > 0 && episode > 0) {
            snprintf(out, out_size, "%s  S%02dE%02d", show, season, episode);
        } else {
            snprintf(out, out_size, "%s", show);
        }
        return;
    }

    const cJSON *artist = cJSON_GetObjectItem(item, "artist");
    const char *album = json_string(item, "album");
    if (cJSON_IsArray(artist) && cJSON_GetArraySize(artist) > 0) {
        const cJSON *first = cJSON_GetArrayItem(artist, 0);
        if (cJSON_IsString(first) && first->valuestring[0] != '\0') {
            if (album != NULL && album[0] != '\0') {
                snprintf(out, out_size, "%s · %s", first->valuestring, album);
            } else {
                snprintf(out, out_size, "%s", first->valuestring);
            }
        }
    }
}

/* 返回 RPC_OK / RPC_AUTH / RPC_ERROR，状态切换交给调用方计数后决定：
   这里只管发一次请求、解析成功就更新快照。 */
static rpc_result_t poll_status(const kodi_target_t *t)
{
    static const char batch1[] =
        "[{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"Player.GetActivePlayers\"},"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"Application.GetProperties\","
        "\"params\":{\"properties\":[\"volume\",\"muted\"]}}]";
    /* 4KB 放在栈上会把 worker 的栈预算撑爆（曾直接 stack overflow 复位）。
       poll_status 只被 client_task 调用，单任务独占，用 static 更安全。 */
    static char resp[RPC_RESP_MAX];

    rpc_result_t r = rpc_post(t, batch1, resp, sizeof(resp));
    if (r != RPC_OK) {
        return r;
    }

    cJSON *root = cJSON_Parse(resp);
    if (root == NULL) {
        set_error_text("bad JSON");
        return RPC_ERROR;
    }

    int player = -1;
    int volume = -1;
    bool muted = false;

    cJSON *e1 = find_id(root, 1);
    if (e1 != NULL) {
        cJSON *result = cJSON_GetObjectItem(e1, "result");
        if (cJSON_IsArray(result) && cJSON_GetArraySize(result) > 0) {
            cJSON *first = cJSON_GetArrayItem(result, 0);
            player = json_int(first, "playerid", -1);
        }
    }

    cJSON *e2 = find_id(root, 2);
    if (e2 != NULL) {
        cJSON *result = cJSON_GetObjectItem(e2, "result");
        if (cJSON_IsObject(result)) {
            volume = json_int(result, "volume", -1);
            const cJSON *m = cJSON_GetObjectItem(result, "muted");
            muted = cJSON_IsTrue(m);
        }
    }
    cJSON_Delete(root);

    bool playing = false;
    bool paused = false;
    int64_t position = 0;
    int64_t duration = 0;
    /* -1 = Kodi 没给 percentage。UI 会退回 position/duration 自己算，
       不能默认 0 —— 那样就分不清「刚开头」和「拿不到」。 */
    int percent = -1;
    char title[128] = "";
    char subtitle[128] = "";

    if (player >= 0) {
        char body[RPC_BODY_MAX];
        snprintf(body, sizeof(body),
                 "[{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"Player.GetProperties\","
                 "\"params\":{\"playerid\":%d,\"properties\":"
                 "[\"speed\",\"position\",\"totaltime\",\"percentage\"]}},"
                 "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"Player.GetItem\","
                 "\"params\":{\"playerid\":%d,\"properties\":"
                 "[\"title\",\"showtitle\",\"season\",\"episode\",\"artist\",\"album\","
                 "\"thumbnail\"]}}]",
                 player, player);

        r = rpc_post(t, body, resp, sizeof(resp));
        if (r == RPC_OK) {
            cJSON *second = cJSON_Parse(resp);
            if (second != NULL) {
                cJSON *p = find_id(second, 3);
                if (p != NULL) {
                    cJSON *result = cJSON_GetObjectItem(p, "result");
                    const int speed = json_int(result, "speed", 0);
                    playing = speed != 0;
                    paused = speed == 0;
                    position = json_time_ms(cJSON_GetObjectItem(result, "position"));
                    duration = json_time_ms(cJSON_GetObjectItem(result, "totaltime"));
                    const cJSON *pct = cJSON_GetObjectItem(result, "percentage");
                    if (cJSON_IsNumber(pct)) {
                        percent = (int)(pct->valuedouble + 0.5);
                    }
                }

                cJSON *i = find_id(second, 4);
                if (i != NULL) {
                    cJSON *result = cJSON_GetObjectItem(i, "result");
                    cJSON *item = cJSON_GetObjectItem(result, "item");
                    if (cJSON_IsObject(item)) {
                        const char *v = json_string(item, "title");
                        if (v == NULL || v[0] == '\0') {
                            v = json_string(item, "label");
                        }
                        if (v != NULL && v[0] != '\0') {
                            copy_str(title, sizeof(title), v);
                        }
                        build_subtitle(item, subtitle, sizeof(subtitle));
                    }
                }
                cJSON_Delete(second);
            }
        }
    }

    lock();
    s_status.state = KODI_STATE_READY;
    s_status.playing = playing;
    s_status.paused = paused;
    s_status.volume = volume;
    s_status.muted = muted;
    s_status.player_id = player;
    s_status.position_ms = position;
    s_status.duration_ms = duration;
    s_status.percent = percent;
    copy_str(s_status.title, sizeof(s_status.title), title);
    copy_str(s_status.subtitle, sizeof(s_status.subtitle), subtitle);
    s_status.updated_ms = now_ms();
    unlock();
    return RPC_OK;
}

/* -------------------------------------------------------------------------- */
/*  worker                                                                     */
/* -------------------------------------------------------------------------- */

static void build_command_body(const kodi_cmd_t *cmd, char *out, size_t out_size)
{
    if (cmd->params[0] != '\0') {
        snprintf(out, out_size,
                 "{\"jsonrpc\":\"2.0\",\"id\":100,\"method\":\"%s\",\"params\":%s}",
                 cmd->method, cmd->params);
    } else {
        snprintf(out, out_size,
                 "{\"jsonrpc\":\"2.0\",\"id\":100,\"method\":\"%s\"}", cmd->method);
    }
}

static void client_task(void *arg)
{
    (void)arg;

    kodi_target_t t;
    int64_t next_poll = 0;
    int64_t next_retry = 0;
    int poll_fails = 0;

    while (true) {
        bool need_connect = false;
        bool have_target = false;
        kodi_state_t state;

        lock();
        t = s_target;
        have_target = t.host[0] != '\0';
        need_connect = s_need_connect;
        s_need_connect = false;
        state = s_state;
        unlock();

        if (!have_target) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        const int64_t now = now_ms();

        if (need_connect || state == KODI_STATE_ERROR || state == KODI_STATE_AUTH_FAILED) {
            if (now < next_retry) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }

            set_state(KODI_STATE_CONNECTING, NULL);
            const rpc_result_t r = rpc_ping(&t);
            if (r == RPC_OK) {
                set_state(KODI_STATE_READY, NULL);
                next_poll = 0;
                poll_fails = 0;
                ESP_LOGI(TAG, "connected to %s:%u", t.host, (unsigned)t.port);
            } else {
                set_state(r == RPC_AUTH ? KODI_STATE_AUTH_FAILED : KODI_STATE_ERROR,
                          r == RPC_AUTH ? "auth failed" : "connect failed");
                next_retry = now + RETRY_INTERVAL_MS;
            }
            continue;
        }

        if (state == KODI_STATE_READY) {
            kodi_cmd_t cmd;
            while (xQueueReceive(s_queue, &cmd, 0) == pdTRUE) {
                char body[RPC_BODY_MAX];
                char resp[1024];
                build_command_body(&cmd, body, sizeof(body));
                const rpc_result_t r = rpc_post(&t, body, resp, sizeof(resp));
                if (r == RPC_AUTH) {
                    set_state(KODI_STATE_AUTH_FAILED, "auth failed");
                    next_retry = now + RETRY_INTERVAL_MS;
                    break;
                }
                if (r != RPC_OK) {
                    /* 单条命令失败不翻状态：真正的断线由 poll 连续失败来判定。
                       否则按一下按钮碰上一次超时，界面就跳「无法连接」，比丢一条命令更吓人。 */
                    ESP_LOGW(TAG, "command %s failed: %s", cmd.method, s_last_error);
                    break;
                }
            }

            lock();
            state = s_state;
            unlock();

            if (state == KODI_STATE_READY && now >= next_poll) {
                const rpc_result_t r = poll_status(&t);
                next_poll = now + POLL_INTERVAL_MS;
                if (r == RPC_OK) {
                    poll_fails = 0;
                } else if (r == RPC_AUTH) {
                    poll_fails = 0;
                    set_state(KODI_STATE_AUTH_FAILED, "auth failed");
                    next_retry = now + RETRY_INTERVAL_MS;
                } else if (++poll_fails >= POLL_FAIL_TOLERANCE) {
                    /* 连续失败才认断线。单次超时保持 READY：界面不动，1 秒后重试 */
                    poll_fails = 0;
                    ESP_LOGW(TAG, "poll failed %d times, disconnect", POLL_FAIL_TOLERANCE);
                    set_state(KODI_STATE_ERROR, "poll failed");
                    next_retry = now + RETRY_INTERVAL_MS;
                } else {
                    ESP_LOGW(TAG, "poll failed (%d/%d), retry", poll_fails,
                             POLL_FAIL_TOLERANCE);
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* -------------------------------------------------------------------------- */
/*  公共 API                                                                   */
/* -------------------------------------------------------------------------- */

esp_err_t kodi_client_init(void)
{
    if (s_lock != NULL) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(8, sizeof(kodi_cmd_t));
    if (s_lock == NULL || s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_state = KODI_STATE_IDLE;
    s_status.player_id = -1;
    s_status.volume = -1;
    s_status.title[0] = '\0';   /* 由 UI 按状态给文案：未在播放 / 正在播放 / 正在缓冲 */

    /* 栈要覆盖：本帧 + poll_status + rpc_post + make_auth_header
       + lwIP 连接 / mbedtls base64 的内部开销，实测 8KB 会溢出。 */
    if (xTaskCreate(client_task, "kodictl.rpc", 12288, NULL, 5, &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void kodi_client_configure(const kodi_target_t *target)
{
    if (target == NULL || target->host[0] == '\0') {
        kodi_client_clear();
        return;
    }

    lock();
    s_target = *target;
    if (s_target.port == 0) {
        s_target.port = 8080;
    }
    s_need_connect = true;
    s_state = KODI_STATE_CONNECTING;
    s_status.player_id = -1;
    s_status.position_ms = 0;
    s_status.duration_ms = 0;
    s_status.percent = 0;
    s_status.title[0] = '\0';   /* 由 UI 按状态给文案：未在播放 / 正在播放 / 正在缓冲 */
    s_status.subtitle[0] = '\0';
    s_last_error[0] = '\0';
    unlock();

    if (s_queue != NULL) {
        xQueueReset(s_queue);
    }
}

void kodi_client_clear(void)
{
    lock();
    memset(&s_target, 0, sizeof(s_target));
    s_need_connect = true;
    s_state = KODI_STATE_IDLE;
    s_status.player_id = -1;
    s_status.volume = -1;
    s_status.playing = false;
    s_status.paused = false;
    s_status.position_ms = 0;
    s_status.duration_ms = 0;
    s_status.percent = 0;
    s_status.title[0] = '\0';   /* 由 UI 按状态给文案：未在播放 / 正在播放 / 正在缓冲 */
    s_status.subtitle[0] = '\0';
    unlock();

    if (s_queue != NULL) {
        xQueueReset(s_queue);
    }
}

const kodi_target_t *kodi_client_target(void)
{
    return &s_target;
}

kodi_state_t kodi_client_state(void)
{
    lock();
    kodi_state_t state = s_state;
    unlock();
    return state;
}

void kodi_client_status(kodi_status_t *out)
{
    if (out == NULL) {
        return;
    }
    lock();
    *out = s_status;
    out->state = s_state;
    unlock();
}

const char *kodi_client_last_error(void)
{
    return s_last_error;
}
