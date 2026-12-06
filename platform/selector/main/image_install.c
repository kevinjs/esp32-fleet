/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "image_install.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "selector.install";

#define STORAGE_BASE        "/storage"

/*
 * 两个运行槽构成 A/B 缓存：
 *   - 目标 app 已在任一槽里 -> 只切 otadata + 重启（0 擦写，< 1 s）
 *   - 都不在 -> 覆盖"空闲槽"或按 NVS 轮转指针挑一个，安装完把指针拨到另一个
 * 这样频繁切换的那两个 app 永远秒进，其余 app 每个版本只写一次。
 */
#define MAX_SLOTS           2
static const char *const SLOT_LABELS[MAX_SLOTS] = { "ota_0", "ota_1" };

/* 轮转指针：记录下次优先覆盖哪个槽（ota 两个都满时用） */
#define SLOT_NVS_NAMESPACE  "selector.slot"
#define SLOT_NVS_KEY_NEXT   "next"

/*
 * 4 KB -> 32 KB：esp_ota_write 每次都会关闭 flash cache（写入期间 CPU 停摆），
 * 调用次数从 ~435 次降到 ~55 次，实测能省 10~15%。整块 32 KB 放内部 RAM 没问题。
 */
#define CHUNK_SIZE          (32 * 1024)

/** 进度回调每 5% 才刷一次界面，避免上百次 LVGL 重绘抢 cache */
#define PERCENT_STEP        5

#define TASK_STACK_SIZE     6144
#define TASK_PRIORITY       5

static SemaphoreHandle_t s_lock = NULL;
static image_install_status_t s_status = {
    .state = IMAGE_INSTALL_IDLE,
    .percent = 0,
    .message = "",
};

static void status_update(image_install_state_t state, int percent, const char *message)
{
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    s_status.state = state;
    s_status.percent = percent;
    if (message != NULL) {
        strncpy(s_status.message, message, sizeof(s_status.message) - 1);
        s_status.message[sizeof(s_status.message) - 1] = '\0';
    }
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

static bool ensure_lock(void)
{
    if (s_lock != NULL) {
        return true;
    }
    s_lock = xSemaphoreCreateMutex();
    return s_lock != NULL;
}

/* -------------------------------------------------------------------------- */
/*  槽轮转指针（NVS）                                                          */
/* -------------------------------------------------------------------------- */

static int slot_next_read(void)
{
    int idx = 0;
    nvs_handle_t h;
    if (nvs_open(SLOT_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return idx;
    }
    uint8_t v = 0;
    if (nvs_get_u8(h, SLOT_NVS_KEY_NEXT, &v) == ESP_OK && v < MAX_SLOTS) {
        idx = v;
    }
    nvs_close(h);
    return idx;
}

static void slot_next_write(int idx)
{
    nvs_handle_t h;
    if (nvs_open(SLOT_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    (void)nvs_set_u8(h, SLOT_NVS_KEY_NEXT, (uint8_t)idx);
    (void)nvs_commit(h);
    nvs_close(h);
}

/**
 * @brief 读 storage 里 bin 的 app 描述符。
 *
 * 布局：esp_image_header_t(24) + esp_image_segment_header_t(8) = 0x20 处是
 * esp_app_desc_t，里面有编译期写入的 app_elf_sha256 —— 同一个二进制每次编译都不同，
 * 所以它比 version 字符串更适合判断"是不是同一个镜像"。
 */
static bool read_staged_desc(const char *path, esp_app_desc_t *out)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return false;
    }

    bool ok = false;
    const long off = (long)(sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
    if (fseek(fp, off, SEEK_SET) == 0 &&
        fread(out, 1, sizeof(*out), fp) == sizeof(*out)) {
        ok = (out->magic_word == ESP_APP_DESC_MAGIC_WORD);
    }

    fclose(fp);
    return ok;
}

/** @brief 安装工作函数，返回后由任务负责删除自己。 */
static void install_worker(const char *file)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/%s", STORAGE_BASE, file);

    /* 目标镜像的描述符：读不到说明它不是有效 app，直接拒绝（也免得装半截） */
    esp_app_desc_t staged;
    if (!read_staged_desc(path, &staged)) {
        status_update(IMAGE_INSTALL_FAILED, 0, "not a valid app image");
        return;
    }

    /* 枚举 A/B 两个运行槽（老分区表可能只有 ota_0，那就退化成单槽） */
    const esp_partition_t *slots[MAX_SLOTS] = { NULL };
    esp_app_desc_t slot_desc[MAX_SLOTS];
    bool slot_valid[MAX_SLOTS] = { false };
    int slot_count = 0;

    for (int i = 0; i < MAX_SLOTS; i++) {
        slots[i] = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                            ESP_PARTITION_SUBTYPE_ANY, SLOT_LABELS[i]);
        if (slots[i] == NULL) {
            continue;
        }
        slot_count++;
        /* 空槽（全 0xFF）会返回错误，正好用来判断"还没装过东西" */
        slot_valid[i] = (esp_ota_get_partition_description(slots[i], &slot_desc[i]) == ESP_OK);
    }

    if (slot_count == 0) {
        status_update(IMAGE_INSTALL_FAILED, 0, "no run slot (ota_0/ota_1) found");
        return;
    }

    /*
     * 1) A/B 命中：任一槽里已经是同一个二进制，就只切启动分区。
     *
     * 判断依据是 app_elf_sha256（编译期写入 image 描述符）：
     *   - 不依赖额外 NVS 状态，手动烧过别的 app 也能正确识别（sha 会变）
     *   - 同一版本重编译两次 version 相同但 sha 不同，也能识别为"需要重装"
     * 一次完整安装要擦写 1.7~2.1 MB，约 10~20 s；命中时只剩一次 otadata 写入
     * （偶尔擦 4 KB）+ 重启，< 1 s。
     */
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (!slot_valid[i] ||
            memcmp(slot_desc[i].app_elf_sha256, staged.app_elf_sha256,
                   sizeof(staged.app_elf_sha256)) != 0) {
            continue;
        }

        const esp_partition_t *boot = esp_ota_get_boot_partition();
        if (boot == NULL || boot->address != slots[i]->address) {
            const esp_err_t set_err = esp_ota_set_boot_partition(slots[i]);
            if (set_err != ESP_OK) {
                ESP_LOGE(TAG, "set boot partition failed: %s", esp_err_to_name(set_err));
                status_update(IMAGE_INSTALL_FAILED, 0, "failed to switch boot partition");
                return;
            }
        }

        ESP_LOGI(TAG, "hit %s: %s %s (sha %02x%02x%02x%02x), skip install",
                 SLOT_LABELS[i], slot_desc[i].project_name, slot_desc[i].version,
                 slot_desc[i].app_elf_sha256[0], slot_desc[i].app_elf_sha256[1],
                 slot_desc[i].app_elf_sha256[2], slot_desc[i].app_elf_sha256[3]);

        /* 缓存命中：这里只报"完成"，**不要自己重启**。
         * 重启时机交给界面（selector_ui）：圆环必须完整走完一圈再进 app，
         * 否则数据早就绪、动画只走到 1/4 就被打断，看起来像没装。 */
        status_update(IMAGE_INSTALL_DONE, 100, "cached, launching");
        return;
    }

    /*
     * 2) 未命中：优先用空槽；两个都有内容时按 NVS 轮转指针覆盖
     *    （轮转指针在安装成功后拨到另一个槽，形成最简单的 2 路 LRU）
     */
    int target = -1;
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (slots[i] != NULL && !slot_valid[i]) {
            target = i;
            break;
        }
    }
    if (target < 0) {
        target = slot_next_read();
        if (slots[target] == NULL) {
            target = 0;
        }
    }

    const esp_partition_t *slot = slots[target];
    ESP_LOGI(TAG, "install %s -> %s (%s)", file, SLOT_LABELS[target],
             slot_valid[target] ? "overwrite" : "empty");

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        status_update(IMAGE_INSTALL_FAILED, 0, "cannot open image file");
        return;
    }

    fseek(fp, 0, SEEK_END);
    const long file_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (file_size <= 0) {
        fclose(fp);
        status_update(IMAGE_INSTALL_FAILED, 0, "image file is empty");
        return;
    }
    if ((size_t)file_size > slot->size) {
        ESP_LOGE(TAG, "image %ld bytes exceeds run slot %u bytes", file_size, (unsigned)slot->size);
        fclose(fp);
        status_update(IMAGE_INSTALL_FAILED, 0, "image larger than run slot, resize partition table");
        return;
    }

    uint8_t *buffer = malloc(CHUNK_SIZE);
    if (buffer == NULL) {
        fclose(fp);
        status_update(IMAGE_INSTALL_FAILED, 0, "out of memory");
        return;
    }

    char msg[32];
    snprintf(msg, sizeof(msg), "writing %s", SLOT_LABELS[target]);
    status_update(IMAGE_INSTALL_RUNNING, 0, msg);

    esp_ota_handle_t handle = 0;
    bool begun = false;
    esp_err_t err = esp_ota_begin(slot, (size_t)file_size, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        free(buffer);
        fclose(fp);
        status_update(IMAGE_INSTALL_FAILED, 0, "cannot erase/write run slot");
        return;
    }
    begun = true;

    size_t written = 0;
    int last_percent = -1;
    while (written < (size_t)file_size) {
        const size_t want = ((size_t)file_size - written) < CHUNK_SIZE
                            ? ((size_t)file_size - written) : CHUNK_SIZE;
        const size_t got = fread(buffer, 1, want, fp);
        if (got == 0) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }

        err = esp_ota_write(handle, buffer, got);
        if (err != ESP_OK) {
            break;
        }

        written += got;
        const int percent = (int)((uint64_t)written * 100 / (uint64_t)file_size);
        if (percent != last_percent && (percent % PERCENT_STEP == 0 || percent >= 100)) {
            last_percent = percent;
            status_update(IMAGE_INSTALL_RUNNING, percent, "writing");
        }
    }

    free(buffer);
    fclose(fp);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write failed: %s", esp_err_to_name(err));
        if (begun) {
            esp_ota_abort(handle);
        }
        status_update(IMAGE_INSTALL_FAILED, 0, "write failed, image may be corrupted");
        return;
    }

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        status_update(IMAGE_INSTALL_FAILED, 0, "image verification failed");
        return;
    }

    err = esp_ota_set_boot_partition(slot);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set boot partition failed: %s", esp_err_to_name(err));
        status_update(IMAGE_INSTALL_FAILED, 0, "failed to switch boot partition");
        return;
    }

    /* 轮转指针拨到另一个槽：下次装"第三个 app"时优先覆盖更早的那个 */
    slot_next_write((target + 1) % MAX_SLOTS);

    ESP_LOGI(TAG, "wrote %s (%ld bytes) -> %s, switching boot", file, file_size,
             SLOT_LABELS[target]);
    status_update(IMAGE_INSTALL_DONE, 100, "install done, rebooting");
}

static void install_task(void *arg)
{
    char *file = (char *)arg;
    install_worker(file);
    free(file);
    vTaskDelete(NULL);
}

esp_err_t image_install_start(const char *file)
{
    if (file == NULL || file[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ensure_lock()) {
        return ESP_ERR_NO_MEM;
    }

    image_install_status_t current;
    image_install_status(&current);
    if (current.state == IMAGE_INSTALL_RUNNING) {
        return ESP_ERR_INVALID_STATE;
    }

    char *file_copy = strdup(file);
    if (file_copy == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /* 先置状态，避免任务还没跑起来时 UI 又触发一次 */
    status_update(IMAGE_INSTALL_RUNNING, 0, "preparing install");

    BaseType_t created = xTaskCreate(install_task, "app_install",
                                     TASK_STACK_SIZE, file_copy, TASK_PRIORITY, NULL);
    if (created != pdPASS) {
        free(file_copy);
        status_update(IMAGE_INSTALL_FAILED, 0, "task create failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void image_install_status(image_install_status_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    *out = s_status;
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

void image_install_reset(void)
{
    status_update(IMAGE_INSTALL_IDLE, 0, "");
}
