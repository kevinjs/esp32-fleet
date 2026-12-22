/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "dash_log.h"

#include <string.h>

#include "esp_flash.h"
#include "esp_log.h"

static const char *TAG = "dash.log";

#define SECTOR_HDR_SIZE    16u
#define SECTOR_MAGIC       0x474F4C44u   /* 'D''L''O''G' */
#define SECTOR_VERSION     1u

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq;
    uint32_t version;
    uint32_t rsv;
} sector_hdr_t;

_Static_assert(sizeof(sector_hdr_t) == SECTOR_HDR_SIZE, "sector header must be 16 bytes");
_Static_assert(SECTOR_HDR_SIZE + DASH_LOG_REC_SLOTS * sizeof(dash_log_rec_t) == DASH_LOG_SECTOR_SIZE,
               "sector layout must fill 4096 bytes exactly");

static bool s_ok = false;
static uint32_t s_sector = 0;   /* 当前写入扇区索引 0..SECTORS-1 */
static uint32_t s_seq = 0;      /* 当前扇区序号（单调递增） */
static uint32_t s_slot = 0;     /* 下一条记录槽位 0..REC_SLOTS-1 */

static uint32_t sector_addr(uint32_t idx)
{
    return DASH_LOG_BASE_ADDR + idx * DASH_LOG_SECTOR_SIZE;
}

static bool sector_begin(uint32_t idx, uint32_t seq)
{
    const sector_hdr_t hdr = {
        .magic = SECTOR_MAGIC,
        .seq = seq,
        .version = SECTOR_VERSION,
        .rsv = 0xFFFFFFFFu,
    };
    esp_err_t err = esp_flash_erase_region(NULL, sector_addr(idx), DASH_LOG_SECTOR_SIZE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "erase sector %lu failed: %s", (unsigned long)idx, esp_err_to_name(err));
        return false;
    }
    err = esp_flash_write(NULL, &hdr, sector_addr(idx), sizeof(hdr));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write header %lu failed: %s", (unsigned long)idx, esp_err_to_name(err));
        return false;
    }
    return true;
}

void dash_log_start(void)
{
    s_ok = false;
    s_sector = 0;
    s_seq = 1;
    s_slot = 0;

    uint32_t flash_size = 0;
    const uint32_t need = DASH_LOG_BASE_ADDR + DASH_LOG_SECTORS * DASH_LOG_SECTOR_SIZE;
    if (esp_flash_get_size(NULL, &flash_size) != ESP_OK || flash_size < need) {
        ESP_LOGW(TAG, "flash too small for log (size=%lu, need=%lu), logging disabled",
                 (unsigned long)flash_size, (unsigned long)need);
        return;
    }

    /* 扫描扇区头找最大 seq：续写下一个扇区，形成环形覆盖最旧的一块 */
    bool found = false;
    uint32_t best_idx = 0;
    uint32_t best_seq = 0;
    for (uint32_t i = 0; i < DASH_LOG_SECTORS; i++) {
        sector_hdr_t hdr;
        if (esp_flash_read(NULL, &hdr, sector_addr(i), sizeof(hdr)) != ESP_OK) {
            continue;
        }
        if (hdr.magic == SECTOR_MAGIC && hdr.version == SECTOR_VERSION && hdr.seq != 0xFFFFFFFFu) {
            if (!found || hdr.seq > best_seq) {
                found = true;
                best_idx = i;
                best_seq = hdr.seq;
            }
        }
    }

    s_sector = found ? (best_idx + 1u) % DASH_LOG_SECTORS : 0u;
    s_seq = found ? best_seq + 1u : 1u;
    s_slot = 0;
    s_ok = sector_begin(s_sector, s_seq);
    if (s_ok) {
        ESP_LOGI(TAG, "flash log ready: region=0x%x+%luKB (%lu sectors), sector=%lu seq=%lu",
                 (unsigned)DASH_LOG_BASE_ADDR,
                 (unsigned long)(DASH_LOG_SECTORS * DASH_LOG_SECTOR_SIZE / 1024u),
                 (unsigned long)DASH_LOG_SECTORS, (unsigned long)s_sector, (unsigned long)s_seq);
    } else {
        ESP_LOGW(TAG, "flash log disabled (write failed)");
    }
}

void dash_log_append(const dash_log_rec_t *rec)
{
    if (!s_ok || rec == NULL) {
        return;
    }
    if (s_slot >= DASH_LOG_REC_SLOTS) {
        const uint32_t next_idx = (s_sector + 1u) % DASH_LOG_SECTORS;
        const uint32_t next_seq = s_seq + 1u;
        if (!sector_begin(next_idx, next_seq)) {
            s_ok = false;
            return;
        }
        s_sector = next_idx;
        s_seq = next_seq;
        s_slot = 0;
    }

    const uint32_t addr = sector_addr(s_sector) + SECTOR_HDR_SIZE +
                          s_slot * (uint32_t)sizeof(dash_log_rec_t);
    const esp_err_t err = esp_flash_write(NULL, rec, addr, sizeof(*rec));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write rec failed at 0x%lx: %s", (unsigned long)addr, esp_err_to_name(err));
        s_ok = false;
        return;
    }
    s_slot++;
}

void dash_log_stats(bool *ok, uint32_t *seq, uint32_t *slot)
{
    if (ok) {
        *ok = s_ok;
    }
    if (seq) {
        *seq = s_seq;
    }
    if (slot) {
        *slot = s_slot;
    }
}
