#include "gamepad_registry.h"

#include <string.h>

#include "esp_log.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#define REGISTRY_NAMESPACE "gamepad_reg"
#define REGISTRY_KEY "v1"
#define REGISTRY_VERSION 1u

static const char *TAG = "gamepad_registry";
typedef struct __attribute__((packed)) {
    uint8_t version;
    uint8_t count;
    gamepad_registry_entry_t entries[GAMEPAD_REGISTRY_CAPACITY];
} gamepad_registry_blob_t;

_Static_assert(sizeof(gamepad_registry_blob_t) == 2u + GAMEPAD_REGISTRY_CAPACITY *
               (6u + 1u + 1u + 1u + GAMEPAD_REGISTRY_NAME_CAPACITY),
               "registry v1 must keep its documented packed layout");

static gamepad_registry_blob_t s_registry;
static SemaphoreHandle_t s_registry_mutex;

static void lock_registry(void)
{
    if (s_registry_mutex != NULL) (void)xSemaphoreTake(s_registry_mutex, portMAX_DELAY);
}

static void unlock_registry(void)
{
    if (s_registry_mutex != NULL) (void)xSemaphoreGive(s_registry_mutex);
}

/* Caller holds s_registry_mutex. New RAM state is published only after NVS
 * commit and a metadata/blob readback both succeed. */
static bool persist_blob(const gamepad_registry_blob_t *candidate)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(REGISTRY_NAMESPACE, NVS_READWRITE, &handle);
    const char *stage = "open";
    bool committed = false;
    if (err == ESP_OK) {
        stage = "set";
        err = nvs_set_blob(handle, REGISTRY_KEY, candidate, sizeof(*candidate));
        if (err == ESP_OK) {
            stage = "commit";
            err = nvs_commit(handle);
            committed = err == ESP_OK;
        }
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "REGISTRY_SAVE_RESULT result=fail stage=%s err=%s count=%u commit=%u readback=0",
                 stage, esp_err_to_name(err), candidate->count, committed);
        return false;
    }

    stage = "readback_open";
    err = nvs_open(REGISTRY_NAMESPACE, NVS_READONLY, &handle);
    gamepad_registry_blob_t verify = {0};
    size_t size = sizeof(verify);
    if (err == ESP_OK) {
        stage = "readback";
        err = nvs_get_blob(handle, REGISTRY_KEY, &verify, &size);
        nvs_close(handle);
    }
    const bool matches = err == ESP_OK && size == sizeof(verify) &&
                         memcmp(&verify, candidate, sizeof(verify)) == 0;
    ESP_LOGI(TAG, "REGISTRY_SAVE_RESULT result=%s stage=%s err=%s count=%u commit=1 readback=%u",
             matches ? "ok" : "fail", stage, esp_err_to_name(err),
             candidate->count, matches);
    return matches;
}

void gamepad_registry_init(void)
{
    if (s_registry_mutex == NULL) s_registry_mutex = xSemaphoreCreateMutex();
    if (s_registry_mutex == NULL) {
        ESP_LOGE(TAG, "REGISTRY_INIT_RESULT result=fail reason=mutex_allocation");
        return;
    }
    lock_registry();
    memset(&s_registry, 0, sizeof(s_registry));
    s_registry.version = REGISTRY_VERSION;

    nvs_handle_t handle;
    esp_err_t err = nvs_open(REGISTRY_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        size_t size = sizeof(s_registry);
        err = nvs_get_blob(handle, REGISTRY_KEY, &s_registry, &size);
        nvs_close(handle);
        if (err == ESP_OK && size == sizeof(s_registry) &&
            s_registry.version == REGISTRY_VERSION &&
            s_registry.count <= GAMEPAD_REGISTRY_CAPACITY) {
            ESP_LOGI(TAG, "REGISTRY_LOAD_COUNT count=%u result=ok",
                     s_registry.count);
            unlock_registry();
            return;
        }
        memset(&s_registry, 0, sizeof(s_registry));
        s_registry.version = REGISTRY_VERSION;
        ESP_LOGW(TAG, "REGISTRY_LOAD_COUNT count=0 result=invalid err=%s size=%u",
                 esp_err_to_name(err), (unsigned)size);
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "REGISTRY_LOAD_COUNT count=0 result=empty");
    } else {
        ESP_LOGW(TAG, "REGISTRY_LOAD_COUNT count=0 result=read_error err=%s",
                 esp_err_to_name(err));
    }
    unlock_registry();
}

size_t gamepad_registry_count(void)
{
    lock_registry();
    const size_t count = s_registry.count;
    unlock_registry();
    return count;
}

bool gamepad_registry_get(size_t index, gamepad_registry_entry_t *entry)
{
    if (entry == NULL) return false;
    lock_registry();
    const bool valid = index < s_registry.count;
    if (valid) *entry = s_registry.entries[index];
    unlock_registry();
    return valid;
}

bool gamepad_registry_upsert(const gamepad_registry_entry_t *entry)
{
    if (entry == NULL || (entry->player_slot != 1 && entry->player_slot != 2))
        return false;
    lock_registry();
    gamepad_registry_blob_t candidate = s_registry;
    size_t index = candidate.count;
    for (size_t i = 0; i < candidate.count; ++i) {
        if (candidate.entries[i].address_type == entry->address_type &&
            memcmp(candidate.entries[i].address, entry->address, 6) == 0) {
            index = i;
            break;
        }
    }
    const bool existed = index < candidate.count;
    if (!existed) {
        if (candidate.count >= GAMEPAD_REGISTRY_CAPACITY) {
            ESP_LOGW(TAG, "REGISTRY_ADD_RESULT result=fail reason=capacity count=%u",
                     candidate.count);
            unlock_registry();
            return false;
        }
        ++candidate.count;
    }
    candidate.entries[index] = *entry;
    candidate.entries[index].name[GAMEPAD_REGISTRY_NAME_CAPACITY - 1] = '\0';
    if (existed && memcmp(&s_registry.entries[index], &candidate.entries[index],
                          sizeof(candidate.entries[index])) == 0) {
        ESP_LOGI(TAG, "REGISTRY_ADD_RESULT result=ok existing=1 count=%u persisted=1",
                 s_registry.count);
        unlock_registry();
        return true;
    }
    const bool saved = persist_blob(&candidate);
    if (saved) s_registry = candidate;
    ESP_LOGI(TAG, "REGISTRY_ADD_RESULT result=%s existing=%u count=%u persisted=%u",
             saved ? "ok" : "fail", existed, s_registry.count, saved);
    unlock_registry();
    return saved;
}

bool gamepad_registry_remove(const uint8_t address[6], uint8_t address_type)
{
    if (address == NULL) return false;
    lock_registry();
    gamepad_registry_blob_t candidate = s_registry;
    size_t index = 0;
    while (index < candidate.count &&
           (candidate.entries[index].address_type != address_type ||
            memcmp(candidate.entries[index].address, address, 6) != 0)) ++index;
    if (index == candidate.count) {
        unlock_registry();
        return false;
    }
    memmove(&candidate.entries[index], &candidate.entries[index + 1],
            (candidate.count - index - 1) * sizeof(candidate.entries[0]));
    --candidate.count;
    memset(&candidate.entries[candidate.count], 0, sizeof(candidate.entries[0]));
    const bool saved = persist_blob(&candidate);
    if (saved) s_registry = candidate;
    unlock_registry();
    return saved;
}

bool gamepad_registry_assign_player(size_t index, uint8_t player_slot)
{
    if (player_slot != 1 && player_slot != 2) return false;
    lock_registry();
    if (index >= s_registry.count) {
        unlock_registry();
        return false;
    }
    gamepad_registry_blob_t candidate = s_registry;
    if (candidate.entries[index].player_slot == player_slot) {
        unlock_registry();
        return true;
    }
    for (size_t i = 0; i < candidate.count; ++i)
        if (i != index && candidate.entries[i].player_slot == player_slot)
            candidate.entries[i].player_slot = candidate.entries[index].player_slot;
    candidate.entries[index].player_slot = player_slot;
    const bool saved = persist_blob(&candidate);
    if (saved) s_registry = candidate;
    unlock_registry();
    return saved;
}

void gamepad_registry_clear(void)
{
    lock_registry();
    gamepad_registry_blob_t candidate = {0};
    candidate.version = REGISTRY_VERSION;
    if (persist_blob(&candidate)) s_registry = candidate;
    unlock_registry();
}
