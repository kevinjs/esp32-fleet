/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "kodi_discovery.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_netif_ip_addr.h"
#include "mdns.h"
#include "wifi_config.h"

static const char *TAG = "kodictl.mdns";

static bool s_mdns_ready;

static esp_err_t discovery_init(void)
{
    if (s_mdns_ready) {
        return ESP_OK;
    }

    esp_err_t err = mdns_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "mdns_init: %s", esp_err_to_name(err));
        return err;
    }

    /* 一次即可；失败不影响查询，只是本机没有可读的主机名 */
    mdns_hostname_set("kodictl");
    mdns_instance_name_set("Kodi Remote");

    s_mdns_ready = true;
    return ESP_OK;
}

/** 取结果里的第一个 IPv4；没有就返回 false */
static bool result_ipv4(const mdns_result_t *r, char *out, size_t out_size)
{
    for (const mdns_ip_addr_t *a = r->addr; a != NULL; a = a->next) {
        if (a->addr.type != ESP_IPADDR_TYPE_V4) {
            continue;
        }
        esp_ip4addr_ntoa(&a->addr.u_addr.ip4, out, (int)out_size);
        return true;
    }
    return false;
}

static void result_uuid(const mdns_result_t *r, char *out, size_t out_size)
{
    out[0] = '\0';
    if (r->txt == NULL) {
        return;
    }
    for (size_t i = 0; i < r->txt_count; i++) {
        if (r->txt[i].key != NULL && strcmp(r->txt[i].key, "uuid") == 0 && r->txt[i].value != NULL) {
            snprintf(out, out_size, "%s", r->txt[i].value);
            return;
        }
    }
}

static void result_name(const mdns_result_t *r, char *out, size_t out_size)
{
    if (r->instance_name == NULL) {
        snprintf(out, out_size, "Kodi");
        return;
    }

    snprintf(out, out_size, "%s", r->instance_name);

    /* 服务实例名通常带 " jsonrpc-http" 后缀，界面上去掉 */
    static const char *suffix = " jsonrpc-http";
    const size_t n = strlen(out);
    const size_t s = strlen(suffix);
    if (n > s && strcmp(out + n - s, suffix) == 0) {
        out[n - s] = '\0';
    }
}

static bool same_target(const kodi_target_t *a, const kodi_target_t *b)
{
    if (a->uuid[0] != '\0' && b->uuid[0] != '\0') {
        return strcmp(a->uuid, b->uuid) == 0;
    }
    return strcmp(a->host, b->host) == 0 && a->port == b->port;
}

esp_err_t kodi_discovery_scan(kodi_target_t *out, int max, int *count)
{
    if (out == NULL || max <= 0 || count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *count = 0;

    if (wifi_config_get_state() != WIFI_CFG_STATE_CONNECTED) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = discovery_init();
    if (err != ESP_OK) {
        return err;
    }

    mdns_result_t *results = NULL;
    err = mdns_query_ptr("_xbmc-jsonrpc-h", "_tcp", 3000, (size_t)max, &results);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "query: %s", esp_err_to_name(err));
        return err;
    }

    for (mdns_result_t *r = results; r != NULL; r = r->next) {
        kodi_target_t t = {0};
        t.port = r->port != 0 ? r->port : 8080;

        if (!result_ipv4(r, t.host, sizeof(t.host))) {
            continue;
        }
        result_name(r, t.name, sizeof(t.name));
        result_uuid(r, t.uuid, sizeof(t.uuid));

        bool duplicate = false;
        for (int i = 0; i < *count; i++) {
            if (same_target(&out[i], &t)) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }

        out[*count] = t;
        (*count)++;
        if (*count >= max) {
            break;
        }
    }

    mdns_query_results_free(results);
    ESP_LOGI(TAG, "found %d Kodi instance(s)", *count);
    return ESP_OK;
}
