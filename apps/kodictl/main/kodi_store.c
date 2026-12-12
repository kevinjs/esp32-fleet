/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

#include "kodi_store.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "kodictl.store";
static const char *NVS_NS = "kodi_cfg";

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

esp_err_t kodi_store_load(kodi_target_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(out, 0, sizeof(*out));
    out->port = 8080;

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open: %s", esp_err_to_name(err));
        return err;
    }

    char tmp[KODI_PASS_MAX] = {0};
    size_t len = sizeof(tmp);

    len = sizeof(tmp);
    if (nvs_get_str(nvs, "host", tmp, &len) == ESP_OK) {
        copy_str(out->host, sizeof(out->host), tmp);
    }

    len = sizeof(tmp);
    if (nvs_get_str(nvs, "user", tmp, &len) == ESP_OK) {
        copy_str(out->user, sizeof(out->user), tmp);
    }

    len = sizeof(tmp);
    if (nvs_get_str(nvs, "pass", tmp, &len) == ESP_OK) {
        copy_str(out->pass, sizeof(out->pass), tmp);
    }

    len = sizeof(tmp);
    if (nvs_get_str(nvs, "name", tmp, &len) == ESP_OK) {
        copy_str(out->name, sizeof(out->name), tmp);
    }

    len = sizeof(tmp);
    if (nvs_get_str(nvs, "uuid", tmp, &len) == ESP_OK) {
        copy_str(out->uuid, sizeof(out->uuid), tmp);
    }

    uint16_t port = 8080;
    if (nvs_get_u16(nvs, "port", &port) == ESP_OK && port != 0) {
        out->port = port;
    }

    nvs_close(nvs);

    if (out->host[0] == '\0') {
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

esp_err_t kodi_store_save(const kodi_target_t *target)
{
    if (target == NULL || target->host[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_str(nvs, "host", target->host);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, "user", target->user);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, "pass", target->pass);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, "name", target->name);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, "uuid", target->uuid);
    }
    if (err == ESP_OK) {
        err = nvs_set_u16(nvs, "port", target->port == 0 ? 8080 : target->port);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }

    nvs_close(nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "save: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t kodi_store_clear(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_all(nvs);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}
