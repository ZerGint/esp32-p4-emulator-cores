#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "picodrive_platform.h"
#include "waveshare_game_hw.h"
#include "xbox_ble_host.h"
#include "../../common/game_return_route.h"

/* Peak use measured at ~4 KB (MD3_RUN_STATS, in play and in the game
   menu); 16 KB of internal RAM leaves a wide margin. */
#define EMULATION_STACK_BYTES (16u * 1024u)
static const char *TAG = "md_ota3";
static char s_rom_path[256];
static bool s_return_game_os_requested;

static void return_game_os(bool orderly_exit)
{
    const esp_err_t xiaozhi_err = game_return_try_xiaozhi(orderly_exit, TAG);
    if (xiaozhi_err == ESP_OK) {
        (void)gpio_set_direction(GPIO_NUM_26, GPIO_MODE_OUTPUT);
        (void)gpio_set_level(GPIO_NUM_26, 1);
        esp_restart();
        return;
    }
    if (xiaozhi_err != ESP_ERR_NOT_SUPPORTED)
        ESP_LOGW(TAG, "Direct XiaoZhi return unavailable; falling back to Game OS: %s",
                 esp_err_to_name(xiaozhi_err));
    const esp_partition_t *p = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_2, "game_os");
    esp_partition_pos_t pos = {0};
    if (p) { pos.offset = p->address; pos.size = p->size; }
    esp_image_metadata_t meta = {0};
    if (!p || esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta) != ESP_OK) {
        ESP_LOGE(TAG, "Verified Game OS image is unavailable");
        return;
    }
    if (esp_ota_set_boot_partition(p) == ESP_OK) {
        (void)gpio_set_direction(GPIO_NUM_26, GPIO_MODE_OUTPUT);
        (void)gpio_set_level(GPIO_NUM_26, 1);
        esp_restart();
    }
}

static esp_err_t consume_launch(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("game_launch", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    char target[16] = {0};
    size_t n = sizeof(target);
    uint8_t state = 0, schema = 0;
    err = nvs_get_str(h, "target", target, &n);
    if (err == ESP_OK) err = nvs_get_u8(h, "state", &state);
    if (err == ESP_OK) err = nvs_get_u8(h, "schema_ver", &schema);
    n = sizeof(s_rom_path);
    if (err == ESP_OK) err = nvs_get_str(h, "rom_path", s_rom_path, &n);
    if (err == ESP_OK && (strcmp(target, "md") || state != 1 || schema != 1 ||
                          strncmp(s_rom_path, "/sdcard/", 8)))
        err = ESP_ERR_INVALID_ARG;
    if (err == ESP_OK) {
        const size_t len = strlen(s_rom_path);
        const bool ok = (len >= 4 && (!strcasecmp(s_rom_path + len - 4, ".bin") ||
                       !strcasecmp(s_rom_path + len - 4, ".gen"))) ||
                       (len >= 3 && !strcasecmp(s_rom_path + len - 3, ".md"));
        struct stat st;
        if (!ok || stat(s_rom_path, &st) || !S_ISREG(st.st_mode) || st.st_size < 512)
            err = ESP_ERR_NOT_FOUND;
    }
    if (err == ESP_OK) {
        /* Preserve the selected ROM as a one-shot return context until Game
         * OS has reopened its library and restored the selection. */
        err = nvs_set_u8(h, "state", 2u);
        if (err == ESP_OK) err = nvs_commit(h);
        if (err == ESP_OK)
            ESP_LOGI(TAG, "RETURN_CONTEXT_SAVED target=md state=2");
    }
    nvs_close(h);
    return err;
}

static void boot_button_task(void *arg)
{
    (void)arg;
    const gpio_config_t cfg = {.pin_bit_mask = 1ULL << GPIO_NUM_35,
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE, .intr_type = GPIO_INTR_DISABLE};
    (void)gpio_config(&cfg);
    int64_t first = 0;
    bool was_down = false;
    for (;;) {
        const bool down = gpio_get_level(GPIO_NUM_35) == 0;
        const int64_t now = esp_timer_get_time();
        if (down && !was_down) {
            if (first && now - first <= 500000) {
                if (!__atomic_exchange_n(&s_return_game_os_requested, true,
                                         __ATOMIC_ACQ_REL)) {
                    ESP_LOGI(TAG, "BOOT double-click: requesting orderly emulator exit");
                    picodrive_request_quit();
                }
                vTaskDelete(NULL);
            }
            first = now;
        }
        if (first && now - first > 500000) first = 0;
        was_down = down;
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

static void emulation_task(void *arg)
{
    (void)arg;
    if (picodrive_load_rom(s_rom_path) != 0) {
        ESP_LOGE(TAG, "PicoDrive failed to load ROM %s", s_rom_path);
        return_game_os(false);
    }
    picodrive_run();
    picodrive_shutdown();
    if (__atomic_load_n(&s_return_game_os_requested, __ATOMIC_ACQUIRE) ||
        picodrive_menu_exit_requested())
        return_game_os(true);
    vTaskDelete(NULL);
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) { ESP_LOGE(TAG, "NVS init: %s", esp_err_to_name(err)); return; }
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running || strcmp(running->label, "md") ||
        running->subtype != ESP_PARTITION_SUBTYPE_APP_OTA_MIN + 4) {
        ESP_LOGE(TAG, "MD OTA 3 expects the existing md/ota_4 slot");
        return_game_os(false); return;
    }
    static papp_services_v2_t services;
    static papp_services_context_t context;
#if defined(MD3_RUN_STATS)
    waveshare_game_hw_log_internal_heap("app_start");
#endif
    err = waveshare_game_hw_init(&services, &context);
    if (err != ESP_OK || !waveshare_game_hw_sd_ready()) {
        ESP_LOGE(TAG, "Board or SD init failed: %s", esp_err_to_name(err));
        return_game_os(false); return;
    }
    waveshare_game_hw_set_raw_gamepad(true);
    err = consume_launch();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Invalid launch request: %s", esp_err_to_name(err));
        return_game_os(false); return;
    }
#if defined(MD3_RUN_STATS)
    waveshare_game_hw_log_internal_heap("board_hw");
#endif
    xbox_ble_host_start();
#if defined(MD3_RUN_STATS)
    waveshare_game_hw_log_internal_heap("ble_start");
#endif
    (void)xTaskCreate(boot_button_task, "md3_boot", 2048, NULL, 4, NULL);
    picodrive_platform_init();
#if defined(MD3_RUN_STATS)
    waveshare_game_hw_log_internal_heap("pico_init");
#endif
    if (xTaskCreatePinnedToCore(emulation_task, "picodrive", EMULATION_STACK_BYTES,
            NULL, 5, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "Could not create PicoDrive emulation task");
        return_game_os(false);
    }
    ESP_LOGI(TAG, "Running ROM %s in md/ota_4; press BOOT twice to return", s_rom_path);
}
