#ifndef GAME_RETURN_ROUTE_H
#define GAME_RETURN_ROUTE_H

#include <stdbool.h>
#include <string.h>

#include "esp_err.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "nvs.h"

/* Shared by the three native emulator OTA projects; old/missing values keep
 * the historical Game OS return behavior. Call only after orderly exit. */
static inline esp_err_t game_return_try_xiaozhi(bool orderly_exit,
                                                const char *tag)
{
    if (!orderly_exit) return ESP_ERR_NOT_SUPPORTED;

    nvs_handle_t launch;
    esp_err_t err = nvs_open("game_launch", NVS_READWRITE, &launch);
    if (err != ESP_OK) return err;

    char return_to[16] = {0};
    size_t length = sizeof(return_to);
    err = nvs_get_str(launch, "return_to", return_to, &length);
    if (err != ESP_OK || strcmp(return_to, "xiaozhi") != 0) {
        nvs_close(launch);
        return err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND
                   ? ESP_ERR_NOT_SUPPORTED : err;
    }

    nvs_handle_t manager;
    err = nvs_open("boot_manager", NVS_READONLY, &manager);
    char label[16] = {0};
    if (err == ESP_OK) {
        length = sizeof(label);
        err = nvs_get_str(manager, "xiaozhi_nvs", label, &length);
        nvs_close(manager);
    }

    const esp_partition_t *partition = NULL;
    esp_partition_subtype_t expected_subtype = 0;
    if (err == ESP_OK && strcmp(label, "xiaozhi_a") == 0) {
        expected_subtype = ESP_PARTITION_SUBTYPE_APP_OTA_0;
    } else if (err == ESP_OK && strcmp(label, "xiaozhi_b") == 0) {
        expected_subtype = ESP_PARTITION_SUBTYPE_APP_OTA_1;
    } else if (err == ESP_OK) {
        err = ESP_ERR_INVALID_ARG;
    }

    if (err == ESP_OK) {
        partition = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                    expected_subtype, label);
        if (partition == NULL || partition->type != ESP_PARTITION_TYPE_APP ||
            partition->subtype != expected_subtype ||
            strcmp(partition->label, label) != 0) {
            err = ESP_ERR_NOT_FOUND;
        }
    }
    if (err == ESP_OK) {
        esp_partition_pos_t position = {
            .offset = partition->address,
            .size = partition->size,
        };
        esp_image_metadata_t metadata = {0};
        err = esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &position, &metadata);
    }

    if (err != ESP_OK) {
        /* Preserve state=2/ROM context for the Game OS library restore, while
         * preventing a stale XiaoZhi request from being reused. */
        esp_err_t marker_err = nvs_set_str(launch, "return_to", "game_os");
        if (marker_err == ESP_OK) marker_err = nvs_commit(launch);
        ESP_LOGE(tag, "XiaoZhi slot rejected err=%s fallback_marker=%s",
                 esp_err_to_name(err), esp_err_to_name(marker_err));
        nvs_close(launch);
        return err;
    }

    /* Retain a rollback copy until both the cleanup and OTA selection succeed. */
    char target[16] = {0};
    char rom_path[256] = {0};
    size_t target_len = sizeof(target);
    size_t path_len = sizeof(rom_path);
    uint8_t state = 0, schema = 0;
    err = nvs_get_u8(launch, "state", &state);
    if (err == ESP_OK) err = nvs_get_u8(launch, "schema_ver", &schema);
    if (err == ESP_OK) err = nvs_get_str(launch, "target", target, &target_len);
    if (err == ESP_OK) err = nvs_get_str(launch, "rom_path", rom_path, &path_len);
    const bool known_target = strcmp(target, "md") == 0 ||
                              strcmp(target, "snes") == 0 ||
                              strcmp(target, "gba") == 0;
    if (err == ESP_OK && (state != 2u || schema != 1u || !known_target ||
                          strncmp(rom_path, "/sdcard/", 8) != 0))
        err = ESP_ERR_INVALID_STATE;
    if (err != ESP_OK) {
        esp_err_t marker_err = nvs_set_str(launch, "return_to", "game_os");
        if (marker_err == ESP_OK) marker_err = nvs_commit(launch);
        ESP_LOGE(tag, "Invalid launch return context err=%s fallback_marker=%s",
                 esp_err_to_name(err), esp_err_to_name(marker_err));
        nvs_close(launch);
        return err;
    }
    if (err == ESP_OK) {
        err = nvs_erase_key(launch, "target");
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_erase_key(launch, "rom_path");
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_erase_key(launch, "return_to");
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if (err == ESP_OK) err = nvs_set_u8(launch, "state", 0u);
    if (err == ESP_OK) err = nvs_commit(launch);
    if (err == ESP_OK) err = esp_ota_set_boot_partition(partition);

    if (err != ESP_OK) {
        /* Restore the one-shot library context and force the legacy route. */
        esp_err_t restore_err = nvs_set_str(launch, "target", target);
        if (restore_err == ESP_OK) restore_err = nvs_set_str(launch, "rom_path", rom_path);
        if (restore_err == ESP_OK) restore_err = nvs_set_u8(launch, "schema_ver", schema);
        if (restore_err == ESP_OK) restore_err = nvs_set_u8(launch, "state", 2u);
        if (restore_err == ESP_OK) restore_err = nvs_set_str(launch, "return_to", "game_os");
        if (restore_err == ESP_OK) restore_err = nvs_commit(launch);
        ESP_LOGE(tag, "XiaoZhi handoff failed err=%s library_context_restore=%s",
                 esp_err_to_name(err), esp_err_to_name(restore_err));
        nvs_close(launch);
        return err;
    }

    ESP_LOGW(tag, "Returning directly to confirmed XiaoZhi slot=%s", label);
    nvs_close(launch);
    return ESP_OK;
}

#endif
