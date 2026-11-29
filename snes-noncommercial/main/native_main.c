#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/gpio.h"
#include "esp_image_format.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "papp_runtime_services.h"
#include "odroid_compat.h"
#include "waveshare_game_hw.h"
#include "xbox_ble_host.h"
#include "retro_snes_run.h"
#include "../../common/game_return_route.h"

static const char *TAG = "snes_ota";
static char s_rom[256];
static SemaphoreHandle_t s_finished;
static void boot_button_task(void *arg)
{
    (void)arg;
    gpio_config_t cfg = { .pin_bit_mask = 1ULL << GPIO_NUM_35,
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE, .intr_type = GPIO_INTR_DISABLE };
    (void)gpio_config(&cfg);
    int64_t first_press = 0;
    bool was_down = false;
    for (;;) {
        const bool down = gpio_get_level(GPIO_NUM_35) == 0;
        if (down && !was_down) {
            const int64_t now = esp_timer_get_time();
            if (first_press && now - first_press <= 500000) {
                ESP_LOGI(TAG, "BOOT double-click: returning directly to Game OS");
                odroid_compat_request_exit();
                first_press = 0;
            } else first_press = now;
        }
        if (first_press && esp_timer_get_time() - first_press > 500000) first_press = 0;
        was_down = down;
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

static esp_err_t consume_launch(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("game_launch", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    char target[16] = {0}; size_t n = sizeof(target);
    uint8_t state = 0, schema = 0;
    err = nvs_get_str(h, "target", target, &n);
    if (err == ESP_OK) err = nvs_get_u8(h, "state", &state);
    if (err == ESP_OK) err = nvs_get_u8(h, "schema_ver", &schema);
    n = sizeof(s_rom);
    if (err == ESP_OK) err = nvs_get_str(h, "rom_path", s_rom, &n);
    if (err == ESP_OK && (strcmp(target, "snes") || state != 1 || schema != 1 ||
        strncmp(s_rom, "/sdcard/", 8))) err = ESP_ERR_INVALID_ARG;
    if (err == ESP_OK) {
        const size_t length = strlen(s_rom);
        const char *ext = length >= 4 ? s_rom + length - 4 : "";
        if (strcasecmp(ext, ".sfc") != 0 && strcasecmp(ext, ".smc") != 0 &&
            strcasecmp(ext, ".fig") != 0) err = ESP_ERR_INVALID_ARG;
    }
    if (err == ESP_OK) {
        for (const char *p = s_rom; *p; ++p)
            if (p[0] == '/' && p[1] == '.' && p[2] == '.' &&
                (p[3] == '/' || p[3] == '\0')) err = ESP_ERR_INVALID_ARG;
    }
    if (err == ESP_OK) {
        struct stat st;
        if (stat(s_rom, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
            err = ESP_ERR_NOT_FOUND;
    }
    /* Promote the launch into a one-shot return context. Game OS clears this
     * record only after reopening the matching library on emulator exit. */
    if (err == ESP_OK) {
        err = nvs_set_u8(h, "state", 2u);
        if (err == ESP_OK) err = nvs_commit(h);
        if (err == ESP_OK)
            ESP_LOGI(TAG, "RETURN_CONTEXT_SAVED target=snes state=2");
    }
    nvs_close(h);
    return err;
}

static void emu_task(void *arg)
{
    (void)arg;
    snes_run(s_rom);
    xSemaphoreGive(s_finished);
    vTaskDelete(NULL);
}

static void return_game_os(bool orderly_exit)
{
    const esp_err_t xiaozhi_err = game_return_try_xiaozhi(orderly_exit, TAG);
    if (xiaozhi_err == ESP_OK) {
        esp_err_t display_err = waveshare_game_hw_menu_begin(0x000000);
        if (display_err == ESP_OK) display_err = waveshare_game_hw_menu_present();
        if (display_err != ESP_OK)
            ESP_LOGW(TAG, "Could not present black XiaoZhi handoff frame: %s",
                     esp_err_to_name(display_err));
        else
            vTaskDelay(pdMS_TO_TICKS(50));
        waveshare_game_hw_backlight_off_for_ota();
        esp_restart();
        return;
    }
    if (xiaozhi_err != ESP_ERR_NOT_SUPPORTED)
        ESP_LOGW(TAG, "Direct XiaoZhi return unavailable; falling back to Game OS: %s",
                 esp_err_to_name(xiaozhi_err));
    char label[16] = "game_os";
    nvs_handle_t h;
    if (nvs_open("boot_manager", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(label);
        esp_err_t read_err = nvs_get_str(h, "gameos_nvs", label, &n);
        nvs_close(h);
        if (read_err != ESP_OK && read_err != ESP_ERR_NVS_NOT_FOUND) label[0] = '\0';
    }
    if (strcmp(label, "game_os") != 0) label[0] = '\0';
    const esp_partition_t *p = label[0] ? esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_2, label) : NULL;
    esp_partition_pos_t pos = {0};
    if (p) { pos.offset = p->address; pos.size = p->size; }
    esp_image_metadata_t metadata = {0};
    if (!p || esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &metadata) != ESP_OK) {
        ESP_LOGE(TAG, "Valid game_os OTA_2 image not found; staying in SNES slot");
        return;
    }
    if (esp_ota_set_boot_partition(p) == ESP_OK) {
        /* Present a full black frame before reboot. This replaces the paused
         * game's blue/menu frame during the OTA handoff. */
        esp_err_t display_err = waveshare_game_hw_menu_begin(0x000000);
        if (display_err == ESP_OK)
            display_err = waveshare_game_hw_menu_present();
        if (display_err != ESP_OK) {
            ESP_LOGW(TAG, "Could not present black handoff frame: %s",
                     esp_err_to_name(display_err));
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        /* ST7701 backlight is active-low. Blank the panel before reboot so
         * its reset/initialization color is not visible during the OTA handoff.
         * Game OS enables it again after submitting its first framebuffer. */
        waveshare_game_hw_backlight_off_for_ota();
        esp_restart();
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) { ESP_LOGE(TAG, "NVS init: %s", esp_err_to_name(err)); return; }
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running || strcmp(running->label, "snes") ||
        running->subtype != ESP_PARTITION_SUBTYPE_APP_OTA_MIN + 3) {
        ESP_LOGE(TAG, "Expected running app partition label=snes subtype=ota_3");
        return_game_os(false);
        return;
    }
#if SNES_RUN_STATS
    extern void snes_heap_mark(const char *where);
    snes_heap_mark("app_start");
#endif
    papp_services_v2_t services = { .abi_version = PAPP_SERVICES_ABI,
                                    .struct_size = sizeof(services) };
    papp_services_context_t context = {0};
    err = waveshare_game_hw_init(&services, &context);
    if (err != ESP_OK || !waveshare_game_hw_sd_ready()) {
        ESP_LOGE(TAG, "Board hardware/SD init failed: %s", esp_err_to_name(err));
        return_game_os(false); return;
    }
    err = consume_launch();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "No valid one-shot SNES launch request: %s", esp_err_to_name(err));
        return_game_os(false);
        return;
    }
    ESP_LOGI(TAG, "Launch ROM %s", s_rom);
#if SNES_RUN_STATS
    snes_heap_mark("board_hw");
#endif
    xbox_ble_host_start();
#if SNES_RUN_STATS
    snes_heap_mark("ble_start");
#endif
    /* Keep controller discovery asynchronous: waiting here for pairing delayed
     * the game by 30 seconds without ensuring HID readiness, and the controller
     * still failed pairing once emulation consumed the remaining internal heap. */
    odroid_compat_init(s_rom);
#if SNES_RUN_STATS
    snes_heap_mark("compat");
#endif
    (void)xTaskCreate(boot_button_task, "snes_boot_btn", 2048, NULL, 3, NULL);
    s_finished = xSemaphoreCreateBinary();
    StaticTask_t *tcb = heap_caps_calloc(1, sizeof(*tcb), MALLOC_CAP_INTERNAL);
    /* The emulator stack is touched on every call and spill; its peak use is
       about 4 KB (measured with SNES_RUN_STATS), so 16 KB internal RAM. */
    size_t stack_bytes = 16 * 1024;
    StackType_t *stack = heap_caps_calloc(1, stack_bytes,
                                          MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!stack) {
        stack_bytes = 64 * 1024;
        stack = heap_caps_calloc(1, stack_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_finished || !tcb || !stack ||
        xTaskCreateStaticPinnedToCore(emu_task, "snes_emu", stack_bytes / sizeof(StackType_t),
            NULL, 5, stack, tcb, 0) == NULL) {
        ESP_LOGE(TAG, "Could not create the emulator task");
        return_game_os(false); return;
    }
    xSemaphoreTake(s_finished, portMAX_DELAY);
    waveshare_game_hw_audio_stop();
    return_game_os(true);
}
