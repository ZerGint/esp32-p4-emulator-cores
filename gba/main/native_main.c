#include <stdbool.h>
#include <string.h>
#include <strings.h>

#include "driver/gpio.h"
#include "esp_app_format.h"
#include "esp_heap_caps.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "gpsp_frontend.h"
#include "gpsp_stall_trace.h"
#include "gpsp_board.h"
#include "papp_services.h"
#include "papp_runtime_services.h"
#include "gpsp_storage.h"
#include "waveshare_game_hw.h"
#include "xbox_ble_host.h"
#include "../../common/game_return_route.h"

static const char *TAG = "gba_ota";
static char s_rom_path[256];

static const char *gba_error_name(esp_err_t err)
{
    /* Preserve the IDF numeric error even on builds whose lookup table omits
       this common orderly-shutdown race. */
    return err == ESP_ERR_INVALID_STATE ? "ESP_ERR_INVALID_STATE" :
            esp_err_to_name(err);
}

static esp_err_t consume_launch(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("game_launch", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    char target[16] = {0}; size_t n = sizeof(target);
    uint8_t state = 0, schema = 0;
    err = nvs_get_u8(h, "state", &state);
    if (err == ESP_OK) err = nvs_get_str(h, "target", target, &n);
    n = sizeof(s_rom_path);
    if (err == ESP_OK) err = nvs_get_str(h, "rom_path", s_rom_path, &n);
    if (err == ESP_OK && (state != 1 || strcmp(target, "gba")))
        err = ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) err = nvs_get_u8(h, "schema_ver", &schema);
    if (err == ESP_OK && schema != 1) err = ESP_ERR_NVS_NEW_VERSION_FOUND;
    if (err == ESP_OK && strncmp(s_rom_path, "/sdcard/", 8))
        err = ESP_ERR_INVALID_ARG;
    if (err == ESP_OK) {
        size_t len = strlen(s_rom_path);
        if (len < 4 || strcasecmp(s_rom_path + len - 4, ".gba"))
            err = ESP_ERR_INVALID_ARG;
        for (const char *p = s_rom_path; err == ESP_OK && *p; ++p)
            if (p[0] == '/' && p[1] == '.' && p[2] == '.' &&
                (p[3] == '/' || p[3] == '\0')) err = ESP_ERR_INVALID_ARG;
    }
    /* Mark the request as a return context; Game OS clears it after the
       matching library and ROM selection have been restored. */
    if (err == ESP_OK) err = nvs_set_u8(h, "state", 2u);
    if (err == ESP_OK) err = nvs_commit(h);
    if (err == ESP_OK)
        ESP_LOGI(TAG, "RETURN_CONTEXT_SAVED target=gba state=2");
    nvs_close(h);
    return err;
}

static esp_err_t return_to_game_os(bool orderly_exit)
{
    const esp_err_t xiaozhi_err = game_return_try_xiaozhi(orderly_exit, TAG);
    if (xiaozhi_err == ESP_OK) {
        (void)gpio_set_direction(GPIO_NUM_26, GPIO_MODE_OUTPUT);
        (void)gpio_set_level(GPIO_NUM_26, 1);
        esp_restart();
        return ESP_OK;
    }
    if (xiaozhi_err != ESP_ERR_NOT_SUPPORTED)
        ESP_LOGW(TAG, "Direct XiaoZhi return unavailable; falling back to Game OS: %s",
                 esp_err_to_name(xiaozhi_err));
    char label[16] = "game_os";
    nvs_handle_t h;
    if (nvs_open("boot_manager", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(label);
        esp_err_t e = nvs_get_str(h, "gameos_nvs", label, &n);
        nvs_close(h);
        if (e != ESP_OK && e != ESP_ERR_NVS_NOT_FOUND) label[0] = 0;
    }
    if (strcmp(label, "game_os")) label[0] = 0;
    const esp_partition_t *p = label[0] ? esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_2, label) : NULL;
    esp_partition_pos_t pos = {0};
    if (p) { pos.offset = p->address; pos.size = p->size; }
    esp_image_metadata_t metadata = {0};
    if (!p || esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &metadata) != ESP_OK) {
        ESP_LOGE(TAG, "Verified Game OS partition not found; staying in GBA OTA");
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = esp_ota_set_boot_partition(p);
    if (err == ESP_OK) {
        /* GPIO 26 is active-low on this panel. Match MD OTA: blank the
         * display only after frontend/save shutdown has completed. */
        (void)gpio_set_direction(GPIO_NUM_26, GPIO_MODE_OUTPUT);
        (void)gpio_set_level(GPIO_NUM_26, 1);
        esp_restart();
    }
    return err;
}

static void boot_task(void *arg)
{
    (void)arg;
    gpio_config_t cfg = { .pin_bit_mask = 1ULL << GPIO_NUM_35,
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE, .intr_type = GPIO_INTR_DISABLE };
    (void)gpio_config(&cfg);
    int64_t first = 0;
    bool was_down = false;
    for (;;) {
        bool down = gpio_get_level(GPIO_NUM_35) == 0;
        if (down && !was_down) {
            int64_t now = esp_timer_get_time();
            if (first && now - first <= 500000) {
                ESP_LOGI(TAG, "BOOT double-click: requesting frontend orderly exit");
                gpsp_frontend_request_quit();
                first = 0;
            } else first = now;
        }
        if (first && esp_timer_get_time() - first > 500000) first = 0;
        was_down = down;
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

static void emulation_task(void *arg)
{
    (void)arg;
    esp_err_t err = gpsp_frontend_run(s_rom_path);
    if (err == ESP_OK)
        ESP_LOGI(TAG, "Frontend returned successfully");
    else
        ESP_LOGE(TAG, "Frontend failed: err=0x%x (%s)", (unsigned)err,
                gba_error_name(err));
    gpsp_storage_unmount();
    gpsp_board_shutdown();
    gpsp_stall_trace_dump();
    waveshare_game_hw_audio_stop();
    (void)return_to_game_os(err == ESP_OK);
    vTaskDelete(NULL);
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) { ESP_LOGE(TAG, "NVS init: %s", esp_err_to_name(err)); return; }
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running || strcmp(running->label, "gba") ||
        running->subtype != ESP_PARTITION_SUBTYPE_APP_OTA_MIN + 5) {
        ESP_LOGE(TAG, "Expected app partition gba / ota_5");
        (void)return_to_game_os(false); return;
    }
    papp_services_v2_t services = {0};
    papp_services_context_t context = {0};
    err = waveshare_game_hw_init(&services, &context);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Board initialization failed: %s", esp_err_to_name(err));
        (void)return_to_game_os(false); return;
    }
    /* Consume the one-shot path first; gpsp_storage_mount owns the sole SD
       mount and validates the ROM on the mounted filesystem. */
    err = consume_launch();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "No valid Game OS GBA handoff: %s",
                esp_err_to_name(err));
        (void)return_to_game_os(false); return;
    }
    ESP_LOGI(TAG, "Starting ROM %s", s_rom_path);
    err = gpsp_storage_mount(s_rom_path);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpSP storage initialization failed: %s", esp_err_to_name(err));
        (void)return_to_game_os(false); return;
    }
    err = gpsp_board_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpSP board initialization failed: %s", esp_err_to_name(err));
        (void)return_to_game_os(false); return;
    }
    xbox_ble_host_start();
    (void)xTaskCreate(boot_task, "gba_boot", 2048, NULL, 3, NULL);
    StaticTask_t *tcb = heap_caps_calloc(1, sizeof(*tcb), MALLOC_CAP_INTERNAL);
    StackType_t *stack = heap_caps_calloc(1, 64 * 1024,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tcb || !stack || xTaskCreateStaticPinnedToCore(emulation_task,
        "gba_emulation", 64 * 1024 / sizeof(StackType_t), NULL, 5,
        stack, tcb, 0) == NULL) {
        ESP_LOGE(TAG, "Failed to create PSRAM emulation stack");
        (void)return_to_game_os(false);
    }
}
