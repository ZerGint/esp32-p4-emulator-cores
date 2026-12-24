#include "xbox_ble_host.h"

#include <inttypes.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_hosted.h"
#include "esp_hosted_misc.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "esp_timer.h"
#include "nvs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "os/os_mbuf.h"
#include "papp_services.h"
#include "services/gap/ble_svc_gap.h"
#include "store/config/ble_store_config.h"

#include "game_input.h"
#include "gamepad_registry.h"
#include "xbox_ble_report.h"
#include "host/ble_esp_gap.h"

#if GAMEPAD_BLE_DIAGNOSTICS
#include "gamepad_ble_diag.h"
#endif

/* Present in NimBLE's config store implementation and used by ESP-IDF's
 * Hosted VHCI example, but not declared by the public config header. */
void ble_store_config_init(void);

#define XBOX_HID_SERVICE_UUID 0x1812u
#define XBOX_REPORT_MAP_UUID 0x2A4Bu
#define XBOX_REPORT_UUID 0x2A4Du
#define XBOX_REPORT_REFERENCE_UUID 0x2908u
#define XBOX_CCCD_UUID 0x2902u
#define XBOX_MAX_REPORT_CHARS 8u
#define XBOX_REPORT_MAP_MAX 768u
#define XBOX_SCAN_DURATION_MS 10000

static const char *TAG = "xbox_ble";
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_connections_lock = portMUX_INITIALIZER_UNLOCKED;
static xbox_ble_snapshot_t s_snapshot;
static TaskHandle_t s_nimble_host_task;
static bool s_nimble_task_create_ok;
/* Static task storage is linked into the P4's regular DRAM .bss segment.
 * Unlike the generic INTERNAL heap, that segment cannot resolve to SPM and
 * does not consume the scarce DMA-capable heap. */
static StaticTask_t s_nimble_host_tcb;
static StackType_t s_nimble_host_stack[NIMBLE_HS_STACK_SIZE];
static bool s_enabled = true;
static bool s_host_ready;
static uint8_t s_own_addr_type;
static ble_addr_t s_pending_connect_addr;

typedef struct {
    uint16_t value_handle;
    uint16_t end_handle;
    uint16_t report_ref_handle;
    uint16_t cccd_handle;
    uint8_t report_id;
    uint8_t report_type;
    uint8_t properties;
} report_chr_t;

typedef struct {
    uint16_t conn_handle;
    bool used;
    bool hid_ready;
    bool discovery_started;
    bool security_active;
    bool auto_reconnect_pending;
    bool failure_noted;               /* a reconnect failure of this link has been counted */
    ble_addr_t peer_id;
    uint8_t player_slot;
    uint16_t hid_start, hid_end, map_handle;
    uint8_t report_map[XBOX_REPORT_MAP_MAX];
    size_t report_map_size;
    report_chr_t reports[XBOX_MAX_REPORT_CHARS];
    size_t report_count, descriptor_index;
    uint32_t last_logged_buttons;
    char name[XBOX_BLE_NAME_CAPACITY];
    game_input_state_t input;
} controller_conn_t;

/* Keep callback/UI snapshots small. controller_conn_t contains a full HID
 * report map and must not be copied onto NimBLE's relatively small host stack. */
typedef struct {
    bool used;
    bool hid_ready;
    ble_addr_t peer_id;
    uint8_t player_slot;
    char name[XBOX_BLE_NAME_CAPACITY];
    game_input_state_t input;
} controller_route_t;

static controller_conn_t s_connections[2];
static bool s_connect_in_progress;
static bool s_auto_connect_attempted;
static bool s_auto_connect_attempted;
static void format_addr(const ble_addr_t *addr, char out[18]);

static ble_addr_t s_preferred_peer;
static bool s_preferred_peer_valid;
static bool s_user_disconnect;
static bool s_repair_pending;
static bool s_repair_wait_disconnect;
static bool s_repair_wait_scan;
static bool s_repair_pairing_expected;
static size_t s_repair_index;
static ble_addr_t s_repair_peer;
static bool s_auto_reconnect_enabled;
static bool s_auto_reconnect_pending;
static int s_nimble_bond_count;
static bool same_peer(const ble_addr_t *a, const ble_addr_t *b);

/* a saved controller that does not reconnect (see the block before xbox_ble_host_forget_known) */
#define RECOVERY_WAIT_US (180LL * 1000000LL)             /* how long the host waits for the controller in pairing mode */
#define RECOVERY_PERSIST_GRACE_US (25LL * 1000000LL)     /* a message left by an earlier start is shown after this */
static xbox_ble_recovery_t s_recovery;
static ble_addr_t s_fail_peer;
static bool s_fail_peer_valid;
static uint8_t s_fail_count;
static bool s_silent_repair;
static bool s_alert_persisted;
static bool s_alert_seen_this_start;
static int64_t s_recovery_deadline_us;
static char s_fail_name[XBOX_BLE_NAME_CAPACITY];
static TimerHandle_t s_rescan_timer;
static void start_scan(void);
static void note_reconnect_failure(const ble_addr_t *peer, bool bond_level, const char *stage);
static void note_reconnect_success(const ble_addr_t *peer);
static void schedule_rescan(uint32_t delay_ms);
static void begin_pairing_wait(const ble_addr_t *peer);
static void recovery_wait_expired(void);
static bool pairing_candidate(const ble_addr_t *addr);
static void clear_peer_rows(const ble_addr_t *peer);
static void recovery_load_persisted(void);

static size_t active_connection_count(void)
{
    size_t count = 0;
    portENTER_CRITICAL(&s_connections_lock);
    for (size_t i = 0; i < 2u; ++i) if (s_connections[i].used) ++count;
    portEXIT_CRITICAL(&s_connections_lock);
    return count;
}

static controller_conn_t *connection_by_handle(uint16_t handle)
{
    for (size_t i = 0; i < 2u; ++i)
        if (s_connections[i].used && s_connections[i].conn_handle == handle)
            return &s_connections[i];
    return NULL;
}

static controller_conn_t *connection_by_peer(const ble_addr_t *peer)
{
    for (size_t i = 0; i < 2u; ++i)
        if (s_connections[i].used && same_peer(&s_connections[i].peer_id, peer))
            return &s_connections[i];
    return NULL;
}

static controller_conn_t *free_connection(void)
{
    for (size_t i = 0; i < 2u; ++i) if (!s_connections[i].used) return &s_connections[i];
    return NULL;
}

static uint16_t connection_handle_for_peer(const ble_addr_t *peer)
{
    uint16_t handle = BLE_HS_CONN_HANDLE_NONE;
    portENTER_CRITICAL(&s_connections_lock);
    for (size_t i = 0; i < 2u; ++i)
        if (s_connections[i].used && same_peer(&s_connections[i].peer_id, peer)) {
            handle = s_connections[i].conn_handle;
            break;
        }
    portEXIT_CRITICAL(&s_connections_lock);
    return handle;
}

static uint16_t primary_connection_handle(void)
{
    uint16_t handle = BLE_HS_CONN_HANDLE_NONE;
    portENTER_CRITICAL(&s_connections_lock);
    for (size_t i = 0; i < 2u; ++i)
        if (s_connections[i].used) { handle = s_connections[i].conn_handle; break; }
    portEXIT_CRITICAL(&s_connections_lock);
    return handle;
}

static bool any_connection_security_active(void)
{
    bool active = false;
    portENTER_CRITICAL(&s_connections_lock);
    for (size_t i = 0; i < 2u; ++i)
        if (s_connections[i].used && s_connections[i].security_active) active = true;
    portEXIT_CRITICAL(&s_connections_lock);
    return active;
}

static void copy_connection_routes(controller_route_t routes[2])
{
    portENTER_CRITICAL(&s_connections_lock);
    for (size_t i = 0; i < 2u; ++i) {
        routes[i].used = s_connections[i].used;
        routes[i].hid_ready = s_connections[i].hid_ready;
        routes[i].peer_id = s_connections[i].peer_id;
        routes[i].player_slot = s_connections[i].player_slot;
        memcpy(routes[i].name, s_connections[i].name, sizeof(routes[i].name));
        routes[i].input = s_connections[i].input;
    }
    portEXIT_CRITICAL(&s_connections_lock);
}

static uint8_t effective_player_slot(const controller_route_t connections[2],
                                     size_t connection_index)
{
    if (connections == NULL || connection_index >= 2u ||
        !connections[connection_index].used) return 0;
    const controller_route_t *conn = &connections[connection_index];
    gamepad_registry_entry_t entry;
    uint8_t saved_slot = conn->player_slot;
    for (size_t i = 0; i < gamepad_registry_count(); ++i) {
        if (gamepad_registry_get(i, &entry) && entry.address_type == conn->peer_id.type &&
            memcmp(entry.address, conn->peer_id.val, sizeof(entry.address)) == 0) {
            saved_slot = entry.player_slot;
            break;
        }
    }
    size_t active_hid_connections = 0u;
    for (size_t i = 0; i < 2u; ++i) {
        if (connections[i].used && connections[i].hid_ready)
            ++active_hid_connections;
    }
    return saved_slot == 2u && active_hid_connections == 1u ? 1u : saved_slot;
}

static void refresh_connection_inputs(void)
{
    game_input_state_t states[2] = {0};
    controller_route_t connections[2];
    copy_connection_routes(connections);
    for (size_t i = 0; i < 2u; ++i) {
        controller_route_t *conn = &connections[i];
        if (!conn->used || !conn->hid_ready) continue;
        const uint8_t slot = effective_player_slot(connections, i);
        if (slot < 1u || slot > 2u) continue;
        conn->input.connected = true;
        states[slot - 1u] = conn->input;
    }
    game_input_set_players(states);
}

static int bonded_peer_count(void)
{
    ble_addr_t bonded[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0;
    const int rc = ble_store_util_bonded_peers(bonded, &count,
                                                CONFIG_BT_NIMBLE_MAX_BONDS);
    if (rc != 0) return -1;
    return count;
}

static bool address_matches_known(const ble_addr_t *addr)
{
    for (size_t i = 0; i < gamepad_registry_count(); ++i) {
        gamepad_registry_entry_t entry;
        if (gamepad_registry_get(i, &entry) &&
            entry.address_type == addr->type &&
            memcmp(entry.address, addr->val, sizeof(addr->val)) == 0) return true;
    }
    return false;
}

static bool discovered_bonded_gamepad_match(const ble_addr_t *addr)
{
    bool matched = false;
    xbox_ble_device_t devices[XBOX_BLE_DEVICE_CAPACITY];
    size_t device_count;
    portENTER_CRITICAL(&s_lock);
    device_count = s_snapshot.device_count;
    if (device_count > XBOX_BLE_DEVICE_CAPACITY)
        device_count = XBOX_BLE_DEVICE_CAPACITY;
    memcpy(devices, s_snapshot.devices, device_count * sizeof(devices[0]));
    portEXIT_CRITICAL(&s_lock);
    for (size_t i = 0; i < device_count; ++i) {
        const xbox_ble_device_t *device = &devices[i];
        ble_addr_t device_addr = {0};
        if (device->has_controller_name && device->repair_available &&
            device->address_type == addr->type &&
            sscanf(device->address, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
                   &device_addr.val[5], &device_addr.val[4], &device_addr.val[3],
                   &device_addr.val[2], &device_addr.val[1], &device_addr.val[0]) == 6 &&
            memcmp(device_addr.val, addr->val, sizeof(addr->val)) == 0) {
            matched = true;
            break;
        }
    }
    return matched;
}

static bool bonded_identity_match(const ble_addr_t *peer)
{
    if (peer == NULL) return false;
    ble_addr_t bonded[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0;
    const int rc = ble_store_util_bonded_peers(bonded, &count,
                                                CONFIG_BT_NIMBLE_MAX_BONDS);
    unsigned matches = 0;
    if (rc == 0) {
        for (int i = 0; i < count; ++i)
            if (same_peer(&bonded[i], peer)) ++matches;
    }
    if (matches != 1) return false;
    struct ble_store_key_sec key = {0};
    struct ble_store_value_sec value = {0};
    key.peer_addr = *peer;
    return ble_store_read_peer_sec(&key, &value) == 0 && value.ltk_present;
}

static ble_addr_t resolved_peer_addr(const ble_addr_t *over_air)
{
    ble_addr_t resolved = *over_air;
    if (over_air->type == BLE_ADDR_RANDOM) {
        uint8_t identity[6] = {0};
        uint8_t identity_type = over_air->type;
        uint8_t rpa[6];
        memcpy(rpa, over_air->val, sizeof(rpa));
        if (ble_gap_rpa_resolve(rpa, identity, &identity_type)) {
            memcpy(resolved.val, identity, sizeof(resolved.val));
            resolved.type = identity_type;
        }
    }
    return resolved;
}

static void set_state(xbox_ble_state_t state, const char *status)
{
    portENTER_CRITICAL(&s_lock);
    s_snapshot.state = state;
    snprintf(s_snapshot.status, sizeof(s_snapshot.status), "%s", status);
    portEXIT_CRITICAL(&s_lock);
    /* With a controller connected, the periodic background rescans would log
       a few lines every 10 s during play; the console blocks the BLE host
       task while it prints, so keep those at debug level. */
    if (active_connection_count() != 0u)
        ESP_LOGD(TAG, "STATE=%s status=%s", xbox_ble_state_name(state), status);
    else
        ESP_LOGI(TAG, "STATE=%s status=%s", xbox_ble_state_name(state), status);
}

static void remember_connected_controller(controller_conn_t *conn)
{
    struct ble_gap_conn_desc desc;
    if (conn == NULL || ble_gap_conn_find(conn->conn_handle, &desc) != 0) {
        ESP_LOGE(TAG, "REGISTRY_ADD_RESULT result=fail stage=conn_desc");
        return;
    }
    gamepad_registry_entry_t entry = {0};
    memcpy(entry.address, desc.peer_id_addr.val, sizeof(entry.address));
    entry.address_type = desc.peer_id_addr.type;
    entry.kind = 1; /* HID gamepad */
    entry.player_slot = 1;
    bool p1_used = false;
    bool found = false;
    bool role_changed = false;
    uint8_t saved_player_slot = 0u;
    for (size_t i = 0; i < gamepad_registry_count(); ++i) {
        gamepad_registry_entry_t old;
        if (!gamepad_registry_get(i, &old)) continue;
        if (old.address_type == entry.address_type &&
            memcmp(old.address, entry.address, sizeof(entry.address)) == 0) {
            entry.player_slot = old.player_slot;
            saved_player_slot = old.player_slot;
            snprintf(entry.name, sizeof(entry.name), "%s", old.name);
            p1_used = true;
            found = true;
            break;
        }
        if (old.player_slot == 1) p1_used = true;
    }
    if (entry.name[0] == '\0') {
        xbox_ble_device_t devices[XBOX_BLE_DEVICE_CAPACITY];
        size_t device_count;
        portENTER_CRITICAL(&s_lock);
        device_count = s_snapshot.device_count;
        if (device_count > XBOX_BLE_DEVICE_CAPACITY)
            device_count = XBOX_BLE_DEVICE_CAPACITY;
        memcpy(devices, s_snapshot.devices, device_count * sizeof(devices[0]));
        portEXIT_CRITICAL(&s_lock);
        for (size_t i = 0; i < device_count; ++i) {
            ble_addr_t addr = {0};
            xbox_ble_device_t *device = &devices[i];
            if (sscanf(device->address, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
                       &addr.val[5], &addr.val[4], &addr.val[3], &addr.val[2],
                       &addr.val[1], &addr.val[0]) == 6 &&
                addr.type == entry.address_type &&
                memcmp(addr.val, entry.address, sizeof(addr.val)) == 0) {
                snprintf(entry.name, sizeof(entry.name), "%s", device->name);
                break;
            }
        }
    }
    if (entry.name[0] == '\0') snprintf(entry.name, sizeof(entry.name), "BLE gamepad");
    if (!found && p1_used) entry.player_slot = 2;
    if (conn->name[0] != '\0') snprintf(entry.name, sizeof(entry.name), "%s", conn->name);
    controller_route_t connections[2];
    copy_connection_routes(connections);
    const size_t conn_index = (size_t)(conn - s_connections);
    for (size_t i = 0; i < 2u; ++i) {
        controller_route_t *other = &connections[i];
        if (i == conn_index || !other->used || !other->hid_ready) continue;
        const uint8_t occupied = effective_player_slot(connections, i);
        /* A saved P2 that connected alone is temporarily presented as P1.
         * Once a second pad arrives, persist that temporary role so active
         * assignments remain unique and the newcomer can take P2. */
        if (occupied == 1u && other->player_slot == 2u) {
            for (size_t j = 0; j < gamepad_registry_count(); ++j) {
                gamepad_registry_entry_t saved;
                if (gamepad_registry_get(j, &saved) &&
                    saved.address_type == other->peer_id.type &&
                    memcmp(saved.address, other->peer_id.val, sizeof(saved.address)) == 0) {
                    role_changed |= gamepad_registry_assign_player(j, 1u);
                    break;
                }
            }
            entry.player_slot = 2u;
            break;
        }
        if (entry.player_slot == occupied) {
            entry.player_slot = occupied == 1u ? 2u : 1u;
            for (size_t j = 0; j < gamepad_registry_count(); ++j) {
                gamepad_registry_entry_t saved;
                if (gamepad_registry_get(j, &saved) && saved.address_type == entry.address_type &&
                    memcmp(saved.address, entry.address, sizeof(entry.address)) == 0) {
                    role_changed |= gamepad_registry_assign_player(j,
                                                                    entry.player_slot);
                    break;
                }
            }
            break;
        }
    }
    const bool saved = gamepad_registry_upsert(&entry);
    portENTER_CRITICAL(&s_connections_lock);
    conn->peer_id = desc.peer_id_addr;
    conn->player_slot = entry.player_slot;
    snprintf(conn->name, sizeof(conn->name), "%s", entry.name);
    portEXIT_CRITICAL(&s_connections_lock);
    ESP_LOGI(TAG, "REGISTRY_ADD_RESULT result=%s source=hid_ready existing=%u "
                  "identity_type=%u player=%u count=%u",
             saved ? "ok" : "fail", found, entry.address_type,
             entry.player_slot, (unsigned)gamepad_registry_count());
    if (role_changed || (found && saved_player_slot != entry.player_slot))
        ESP_LOGI(TAG, "GBA_PLAYER_ROLE_CHANGED");
}

const char *xbox_ble_state_name(xbox_ble_state_t state)
{
    switch (state) {
    case XBOX_BLE_DISABLED: return "DISABLED";
    case XBOX_BLE_STARTING: return "STARTING";
    case XBOX_BLE_UNAVAILABLE: return "UNAVAILABLE";
    case XBOX_BLE_IDLE: return "IDLE";
    case XBOX_BLE_SCANNING: return "SCANNING";
    case XBOX_BLE_CONNECTING: return "CONNECTING";
    case XBOX_BLE_BLE_CONNECTED: return "BLE_CONNECTED";
    case XBOX_BLE_HID_READY: return "HID_READY";
    case XBOX_BLE_ERROR: return "ERROR";
    default: return "UNKNOWN";
    }
}

void xbox_ble_host_snapshot(xbox_ble_snapshot_t *snapshot)
{
    if (snapshot == NULL) return;
    portENTER_CRITICAL(&s_lock);
    *snapshot = s_snapshot;
    portEXIT_CRITICAL(&s_lock);
    snapshot->known_count = gamepad_registry_count();
    if (snapshot->known_count > XBOX_BLE_KNOWN_CAPACITY)
        snapshot->known_count = XBOX_BLE_KNOWN_CAPACITY;
    snapshot->active_connection_count = active_connection_count();
    controller_route_t connections[2];
    copy_connection_routes(connections);
    for (size_t p = 0; p < 2u; ++p)
        game_input_get_player_state((uint8_t)(p + 1u), &snapshot->players[p]);
    for (size_t c = 0; c < 2u; ++c) {
        controller_route_t *conn = &connections[c];
        if (!conn->used || !conn->hid_ready) continue;
        const uint8_t slot = effective_player_slot(connections, c);
        if (slot < 1u || slot > 2u) continue;
        snprintf(snapshot->player_names[slot - 1u], XBOX_BLE_NAME_CAPACITY,
                 "%s", conn->name);
        snapshot->players[slot - 1u] = conn->input;
        snapshot->players[slot - 1u].connected = true;
    }
    for (size_t i = 0; i < snapshot->known_count; ++i) {
        gamepad_registry_entry_t entry;
        xbox_ble_known_device_t *known = &snapshot->known[i];
        memset(known, 0, sizeof(*known));
        if (!gamepad_registry_get(i, &entry)) continue;
        snprintf(known->device.name, sizeof(known->device.name), "%s", entry.name);
        ble_addr_t addr = {.type = entry.address_type};
        memcpy(addr.val, entry.address, sizeof(addr.val));
        format_addr(&addr, known->device.address);
        known->device.address_type = entry.address_type;
        known->player_slot = entry.player_slot;
        for (size_t c = 0; c < 2u; ++c) {
            controller_route_t *conn = &connections[c];
            if (conn->used && conn->hid_ready && same_peer(&conn->peer_id, &addr)) {
                known->connected = true;
                known->player_slot = effective_player_slot(connections, c);
                size_t name_len = strnlen(conn->name,
                                          sizeof(known->device.name) - 1u);
                memcpy(known->device.name, conn->name, name_len);
                known->device.name[name_len] = '\0';
                known->input = conn->input;
                known->input.connected = true;
            }
        }
    }
}

static void format_addr(const ble_addr_t *addr, char out[18])
{
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             addr->val[5], addr->val[4], addr->val[3],
             addr->val[2], addr->val[1], addr->val[0]);
}

static void start_scan(void);
static void start_pending_connection(void);
static void connect_address(ble_addr_t addr, int8_t rssi);
static int gap_event(struct ble_gap_event *event, void *arg);
static void begin_hid_discovery(controller_conn_t *conn);
static esp_err_t finish_repair_delete(void);
static int discover_services_cb(uint16_t conn_handle,
                                const struct ble_gatt_error *error,
                                const struct ble_gatt_svc *service, void *arg);
static int discover_chars_cb(uint16_t conn_handle,
                             const struct ble_gatt_error *error,
                             const struct ble_gatt_chr *chr, void *arg);
static int discover_report_desc_cb(uint16_t conn_handle,
                                   const struct ble_gatt_error *error,
                                   uint16_t chr_val_handle,
                                   const struct ble_gatt_dsc *desc, void *arg);
static int report_ref_read_cb(uint16_t conn_handle,
                              const struct ble_gatt_error *error,
                              struct ble_gatt_attr *attr, void *arg);
static void discover_next_report_desc(controller_conn_t *conn);
static void subscribe_input_reports(controller_conn_t *conn);
static int report_map_read_cb(uint16_t conn_handle,
                              const struct ble_gatt_error *error,
                              struct ble_gatt_attr *attr, void *arg);

/* Use statically linked DRAM storage for the NimBLE host task. The normal
 * P4 .bss segment is in 0x4ff00000-0x4ffc0000 DRAM; SPM (0x30100000) is a
 * separate linker region. This avoids both generic-heap SPM placement and
 * dependence on a 4096-byte contiguous DMA-capable heap block. */
void nimble_port_freertos_init(TaskFunction_t host_task_fn)
{
    const uint32_t internal_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const uint32_t dma_caps = internal_caps | MALLOC_CAP_DMA;
    const size_t stack_bytes = (size_t)NIMBLE_HS_STACK_SIZE * sizeof(StackType_t);
    StaticTask_t *tcb = &s_nimble_host_tcb;
    StackType_t *stack = s_nimble_host_stack;
    const bool storage_in_dram = stack_bytes > 0 &&
        esp_ptr_in_dram(tcb) &&
        esp_ptr_in_dram((const uint8_t *)tcb + sizeof(*tcb) - 1u) &&
        esp_ptr_in_dram(stack) &&
        esp_ptr_in_dram((const uint8_t *)stack + stack_bytes - 1u);

    if (s_nimble_host_task != NULL) {
        ESP_LOGE(TAG, "NIMBLE_TASK_CREATE_FAILED stage=already_running handle=%p",
                 (void *)s_nimble_host_task);
        return;
    }
    s_nimble_task_create_ok = false;

    ESP_LOGI(TAG, "NIMBLE_HEAP internal_free=%u internal_largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    ESP_LOGI(TAG, "NIMBLE_HEAP internal8_free=%u internal8_largest=%u "
                  "dma8_free=%u dma8_largest=%u stack_depth=%u stack_bytes=%u tcb_bytes=%u",
             (unsigned)heap_caps_get_free_size(internal_caps),
             (unsigned)heap_caps_get_largest_free_block(internal_caps),
             (unsigned)heap_caps_get_free_size(dma_caps),
             (unsigned)heap_caps_get_largest_free_block(dma_caps),
             (unsigned)NIMBLE_HS_STACK_SIZE, (unsigned)stack_bytes,
             (unsigned)sizeof(StaticTask_t));

    ESP_LOGI(TAG, "NIMBLE_TASK_ALLOC tcb=static tcb_addr=%p stack=static stack_addr=%p "
                  "stack_bytes=%u caps=linker_internal_dram",
             (void *)tcb, (void *)stack, (unsigned)stack_bytes);

    if (!storage_in_dram) {
        ESP_LOGE(TAG, "NIMBLE_TASK_CREATE_FAILED stage=dram_check tcb_dram=%u stack_dram=%u",
                 esp_ptr_in_dram(tcb) &&
                    esp_ptr_in_dram((const uint8_t *)tcb + sizeof(*tcb) - 1u),
                 stack_bytes > 0 && esp_ptr_in_dram(stack) &&
                    esp_ptr_in_dram((const uint8_t *)stack + stack_bytes - 1u));
        return;
    }

    vTaskSuspendAll();
    s_nimble_host_task = xTaskCreateStaticPinnedToCore(
        host_task_fn, "nimble_host", NIMBLE_HS_STACK_SIZE, NULL,
        configMAX_PRIORITIES - 4, stack, tcb, NIMBLE_CORE);
    if (s_nimble_host_task == NULL) {
        (void)xTaskResumeAll();
        ESP_LOGE(TAG, "NIMBLE_TASK_CREATE_FAILED stage=freertos_task_create");
        return;
    }

    s_nimble_task_create_ok = true;
    (void)xTaskResumeAll();
    ESP_LOGI(TAG, "NIMBLE_TASK_CREATED handle=%p", (void *)s_nimble_host_task);
}

void nimble_port_freertos_deinit(void)
{
    TaskHandle_t task = s_nimble_host_task;
    s_nimble_host_task = NULL;
    if (task != NULL) {
        /* The TCB and stack have static lifetime; never free them as heap. */
        vTaskDelete(task);
    }
}

static void nimble_host_task(void *arg)
{
    (void)arg;
    StackType_t *stack_start = xTaskGetStackStart(NULL);
    const size_t stack_bytes = (size_t)NIMBLE_HS_STACK_SIZE * sizeof(StackType_t);
    const bool stack_in_dram = stack_start != NULL && stack_bytes > 0 &&
        esp_ptr_in_dram(stack_start) &&
        esp_ptr_in_dram((const uint8_t *)stack_start + stack_bytes - 1u);
    const UBaseType_t stack_high_water = uxTaskGetStackHighWaterMark(NULL);
    ESP_LOGI(TAG, "NIMBLE_TASK_STACK address=%p bytes=%u region=%s high_water_free=%u",
             (void *)stack_start, (unsigned)stack_bytes,
             stack_in_dram ? "internal_dram" : "outside_internal_dram",
             (unsigned)stack_high_water);
    if (!stack_in_dram) {
        s_host_ready = false;
        ESP_LOGE(TAG, "NIMBLE_HOST_ABORT reason=stack_outside_internal_dram");
        set_state(XBOX_BLE_ERROR, "NimBLE stack outside internal DRAM");
        nimble_port_freertos_deinit();
        return;
    }
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void on_reset(int reason)
{
    ESP_LOGE(TAG, "NIMBLE_RESET reason=%d", reason);
    set_state(XBOX_BLE_ERROR, "NimBLE reset");
}

static void on_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE identity setup failed rc=%d", rc);
        set_state(XBOX_BLE_ERROR, "BLE identity failed");
        return;
    }
    if (!s_nimble_task_create_ok) {
        s_host_ready = false;
        ESP_LOGE(TAG, "NIMBLE_SYNC_REJECTED reason=task_not_created");
        return;
    }
    const int bond_count = bonded_peer_count();
    s_nimble_bond_count = bond_count;
    s_auto_reconnect_enabled = gamepad_registry_count() != 0 || bond_count > 0;
    ESP_LOGI(TAG, "BOND_READ_RESULT result=%s count=%d",
             bond_count >= 0 ? "ok" : "failed", bond_count);
    recovery_load_persisted();
    s_host_ready = true;
    set_state(XBOX_BLE_IDLE, "Bluetooth ready");
    ESP_LOGI(TAG, "NIMBLE_HOST_READY security=bonded/no-io/secure-connections");
    ESP_LOGI(TAG, "AUTO_RECONNECT_START phase=boot enabled=%u registry_count=%u bond_count=%d",
             s_auto_reconnect_enabled, (unsigned)gamepad_registry_count(), bond_count);
    if (s_enabled) start_scan();
}

static bool name_has_gamepad_hint(const char *name)
{
    char lower[XBOX_BLE_NAME_CAPACITY];
    size_t i = 0;
    for (; name[i] != '\0' && i + 1 < sizeof(lower); ++i)
        lower[i] = (char)tolower((unsigned char)name[i]);
    lower[i] = '\0';
    static const char *const hints[] = {
        "xbox", "gamepad", "game pad", "game controller", "wireless controller",
        "dualshock", "dualsense", "8bitdo", "joy-con", "joycon",
        "gamesir", "ipega", "gulikit", "pro controller"
    };
    for (size_t n = 0; n < sizeof(hints) / sizeof(hints[0]); ++n)
        if (strstr(lower, hints[n]) != NULL) return true;
    return false;
}

static int find_device(const ble_addr_t *addr)
{
    char target[18];
    format_addr(addr, target);
    for (size_t i = 0; i < s_snapshot.device_count; ++i) {
        if (strcmp(s_snapshot.devices[i].address, target) == 0) return (int)i;
    }
    return -1;
}

static int find_all_device(const ble_addr_t *addr)
{
    char target[18];
    format_addr(addr, target);
    for (size_t i = 0; i < s_snapshot.all_device_count; ++i)
        if (strcmp(s_snapshot.all_devices[i].address, target) == 0) return (int)i;
    return -1;
}

static int find_device_by_text_address(const xbox_ble_device_t *devices,
                                       size_t count, const char *address)
{
    for (size_t i = 0; i < count; ++i)
        if (strcmp(devices[i].address, address) == 0) return (int)i;
    return -1;
}

static void record_device(const struct ble_gap_disc_desc *disc)
{
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    bool parsed = ble_hs_adv_parse_fields(&fields, disc->data,
                                          disc->length_data) == 0;
    char name[XBOX_BLE_NAME_CAPACITY] = {0};
    if (parsed && fields.name != NULL && fields.name_len != 0) {
        size_t name_len = fields.name_len;
        if (name_len >= sizeof(name)) name_len = sizeof(name) - 1;
        memcpy(name, fields.name, name_len);
    }
    bool has_hid = false;
    if (parsed && fields.uuids16 != NULL) {
        for (uint8_t i = 0; i < fields.num_uuids16; ++i)
            if (ble_uuid_u16(&fields.uuids16[i].u) == XBOX_HID_SERVICE_UUID)
                has_hid = true;
    }
    const bool has_gamepad_appearance = parsed && fields.appearance_is_present &&
                                         fields.appearance == 0x03C4u;
    const bool has_controller_name = name_has_gamepad_hint(name);
    const bool known = address_matches_known(&disc->addr);
    const bool repair_available =
        (known || has_gamepad_appearance || has_controller_name) &&
        bonded_identity_match(&disc->addr);
    xbox_ble_device_t observation = {0};
    if (name[0] != '\0') snprintf(observation.name, sizeof(observation.name), "%s", name);
    else snprintf(observation.name, sizeof(observation.name), "BLE device");
    format_addr(&disc->addr, observation.address);
    observation.address_type = disc->addr.type;
    observation.rssi = disc->rssi;
    observation.has_hid_service = has_hid;
    observation.has_gamepad_appearance = has_gamepad_appearance;
    observation.has_controller_name = has_controller_name;
    observation.repair_available = repair_available;
    observation.classification = known ? XBOX_BLE_DEVICE_KNOWN_GAMEPAD :
        ((has_gamepad_appearance || has_controller_name) ?
             XBOX_BLE_DEVICE_GAMEPAD_CANDIDATE :
                                             XBOX_BLE_DEVICE_OTHER);

    bool log_bond_match = false;
    portENTER_CRITICAL(&s_lock);
    int all_index = find_all_device(&disc->addr);
    /* RPA resolution makes repeated reports for one bonded peer share its
     * identity-address row, even if NimBLE delivered an over-air address. */
    if (all_index < 0)
        all_index = find_device_by_text_address(s_snapshot.all_devices,
                                               s_snapshot.all_device_count,
                                               observation.address);
    if (all_index < 0 && s_snapshot.all_device_count < XBOX_BLE_ALL_DEVICE_CAPACITY) {
        all_index = (int)s_snapshot.all_device_count++;
        s_snapshot.all_devices[all_index] = observation;
    } else if (all_index >= 0) {
        xbox_ble_device_t *seen = &s_snapshot.all_devices[all_index];
        if (name[0] != '\0') snprintf(seen->name, sizeof(seen->name), "%s", name);
        seen->rssi = disc->rssi;
        seen->has_hid_service |= has_hid;
        seen->has_gamepad_appearance |= has_gamepad_appearance;
        seen->has_controller_name |= has_controller_name;
        seen->repair_available = repair_available;
        if (known) seen->classification = XBOX_BLE_DEVICE_KNOWN_GAMEPAD;
        else if (seen->classification != XBOX_BLE_DEVICE_KNOWN_GAMEPAD &&
                 (seen->has_gamepad_appearance || seen->has_controller_name))
            seen->classification = XBOX_BLE_DEVICE_GAMEPAD_CANDIDATE;
        observation = *seen;
    }

    if (observation.classification != XBOX_BLE_DEVICE_OTHER) {
        int candidate_index = find_device(&disc->addr);
        if (candidate_index < 0)
            candidate_index = find_device_by_text_address(s_snapshot.devices,
                                                          s_snapshot.device_count,
                                                          observation.address);
        if (candidate_index < 0 && s_snapshot.device_count < XBOX_BLE_DEVICE_CAPACITY) {
            candidate_index = (int)s_snapshot.device_count++;
            memset(&s_snapshot.devices[candidate_index], 0,
                   sizeof(s_snapshot.devices[candidate_index]));
        }
        if (candidate_index >= 0) {
            xbox_ble_device_t *candidate = &s_snapshot.devices[candidate_index];
            if (candidate->address[0] == '\0') {
                *candidate = observation;
                log_bond_match = repair_available;
            }
            else {
                const bool was_repair_available = candidate->repair_available;
                if (name[0] != '\0') snprintf(candidate->name, sizeof(candidate->name), "%s", name);
                candidate->rssi = disc->rssi;
                candidate->has_hid_service |= has_hid;
                candidate->has_gamepad_appearance |= has_gamepad_appearance;
                candidate->has_controller_name |= has_controller_name;
                candidate->repair_available = repair_available;
                log_bond_match = repair_available && !was_repair_available;
                if (known) candidate->classification = XBOX_BLE_DEVICE_KNOWN_GAMEPAD;
            }
        }
    }
    portEXIT_CRITICAL(&s_lock);
    if (log_bond_match)
        ESP_LOGI(TAG, "DISCOVERED_PEER_BOND_MATCH present=1 identity_type=%u", disc->addr.type);
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        {
            struct ble_gap_disc_desc resolved_disc = event->disc;
            resolved_disc.addr = resolved_peer_addr(&event->disc.addr);
            record_device(&resolved_disc);
            const bool registry_match = address_matches_known(&resolved_disc.addr);
            const bool bonded_gamepad_match = !registry_match &&
                discovered_bonded_gamepad_match(&resolved_disc.addr);
            const bool waiting_candidate = !registry_match && !bonded_gamepad_match &&
                s_recovery == XBOX_BLE_RECOVERY_WAITING_PAIRING && event->disc.rssi >= -80 &&
                pairing_candidate(&resolved_disc.addr);
            if (connection_by_peer(&resolved_disc.addr) == NULL &&
                !s_auto_connect_attempted && s_enabled && !s_repair_pending &&
                s_snapshot.state == XBOX_BLE_SCANNING &&
                (registry_match || bonded_gamepad_match || waiting_candidate) &&
                !s_user_disconnect &&
                (!s_preferred_peer_valid ||
                 (s_preferred_peer.type == resolved_disc.addr.type &&
                  memcmp(s_preferred_peer.val, resolved_disc.addr.val,
                         sizeof(s_preferred_peer.val)) == 0))) {
                s_auto_connect_attempted = true;
                s_auto_reconnect_pending = true;
                ESP_LOGI(TAG, "AUTO_RECONNECT_MATCH source=%s identity_type=%u",
                         registry_match ? "registry" : (waiting_candidate ? "pairing_candidate" : "nimble_bond"),
                         resolved_disc.addr.type);
                connect_address(resolved_disc.addr, event->disc.rssi);
            }
        }
        return 0;
    case BLE_GAP_EVENT_DISC_COMPLETE:
        ESP_LOG_LEVEL_LOCAL(active_connection_count() != 0u ? ESP_LOG_DEBUG : ESP_LOG_INFO,
                 TAG, "SCAN_COMPLETE reason=%d connect_pending=0",
                 event->disc_complete.reason);
        if (s_repair_wait_scan) {
            s_repair_wait_scan = false;
            (void)finish_repair_delete();
            return 0;
        }
        if (s_enabled && s_snapshot.state == XBOX_BLE_SCANNING) {
            portENTER_CRITICAL(&s_lock);
            const size_t device_count = s_snapshot.device_count;
            portEXIT_CRITICAL(&s_lock);
            if (active_connection_count() != 0u) {
                set_state(XBOX_BLE_HID_READY, "Controller connected; scanning");
            } else {
                set_state(XBOX_BLE_IDLE, device_count == 0 ?
                          "No devices found" : "Scan complete");
            }
        }
        if (s_recovery == XBOX_BLE_RECOVERY_WAITING_PAIRING && esp_timer_get_time() > s_recovery_deadline_us)
            recovery_wait_expired();
        const bool recovery_scanning = s_recovery == XBOX_BLE_RECOVERY_SILENT ||
                                       s_recovery == XBOX_BLE_RECOVERY_WAITING_PAIRING;
        if (s_repair_pairing_expected && s_enabled && !recovery_scanning) {
            set_state(XBOX_BLE_IDLE, "Hold Xbox pair button; scan again");
            ESP_LOGI(TAG, "REPAIR_WAITING_FOR_CONTROLLER scan_complete=1");
        } else if (!s_repair_pairing_expected) {
            s_preferred_peer_valid = false;
        }
        if (s_enabled && s_auto_reconnect_enabled && !s_user_disconnect &&
            !s_auto_connect_attempted &&
            (!s_repair_pairing_expected || recovery_scanning)) {
            ESP_LOG_LEVEL_LOCAL(active_connection_count() != 0u ? ESP_LOG_DEBUG : ESP_LOG_INFO,
                     TAG, "AUTO_RECONNECT_START phase=retry registry_count=%u bond_count=%d",
                     (unsigned)gamepad_registry_count(), s_nimble_bond_count);
            start_scan();
        }
        return 0;
    case BLE_GAP_EVENT_CONNECT: {
        if (event->connect.status != 0) {
            s_connect_in_progress = false;
            ESP_LOGW(TAG, "CONNECT_FAILED status=%d", event->connect.status);
            const bool auto_failed = s_auto_reconnect_pending;
            if (s_auto_reconnect_pending) {
                ESP_LOGI(TAG, "AUTO_RECONNECT_RESULT stage=connect result=fail status=%d",
                         event->connect.status);
                s_auto_reconnect_pending = false;
            }
            set_state(XBOX_BLE_ERROR, "Connect failed");
            if (auto_failed) note_reconnect_failure(&s_pending_connect_addr, false, "connect");
            if (s_recovery == XBOX_BLE_RECOVERY_WAITING_PAIRING) schedule_rescan(1500);
            return 0;
        }
        s_connect_in_progress = false;
        controller_conn_t *conn = free_connection();
        if (conn == NULL) {
            ESP_LOGW(TAG, "CONNECT_REJECT reason=active_limit count=%u",
                     (unsigned)active_connection_count());
            (void)ble_gap_terminate(event->connect.conn_handle,
                                    BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        portENTER_CRITICAL(&s_connections_lock);
        memset(conn, 0, sizeof(*conn));
        conn->used = true;
        conn->conn_handle = event->connect.conn_handle;
        conn->last_logged_buttons = UINT32_MAX;
        portEXIT_CRITICAL(&s_connections_lock);
        conn->auto_reconnect_pending = s_auto_reconnect_pending;
        if (s_auto_reconnect_pending)
            ESP_LOGI(TAG, "AUTO_RECONNECT_RESULT stage=connect result=connected");
        s_auto_reconnect_pending = false;
        {
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(conn->conn_handle, &desc) == 0) {
                portENTER_CRITICAL(&s_connections_lock);
                conn->peer_id = desc.peer_id_addr;
                portEXIT_CRITICAL(&s_connections_lock);
#if GAMEPAD_BLE_DIAGNOSTICS
                struct ble_store_key_sec bond_key = {0};
                struct ble_store_value_sec bond_value = {0};
                bond_key.peer_addr = desc.peer_id_addr;
                const int bond_rc = ble_store_read_peer_sec(&bond_key, &bond_value);
                ESP_LOGI(TAG, "BOND_RECORD_PRESENT=%u LTK_PRESENT=%u lookup_rc=%d "
                              "peer_ota_type=%u peer_identity_type=%u ota_is_identity=%u",
                         bond_rc == 0, bond_rc == 0 && bond_value.ltk_present,
                         bond_rc, desc.peer_ota_addr.type, desc.peer_id_addr.type,
                         desc.peer_ota_addr.type == desc.peer_id_addr.type &&
                         memcmp(desc.peer_ota_addr.val, desc.peer_id_addr.val,
                                sizeof(desc.peer_id_addr.val)) == 0);
#endif
            }
        }
        portENTER_CRITICAL(&s_connections_lock);
        conn->security_active = true;
        portEXIT_CRITICAL(&s_connections_lock);
        set_state(XBOX_BLE_BLE_CONNECTED, "BLE connected; pairing");
#if GAMEPAD_BLE_DIAGNOSTICS
        gamepad_ble_diag_mark_connect();
        {
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(conn->conn_handle, &desc) == 0) {
                ESP_LOGI(TAG, "BLE_DIAG CONNECT conn=%u interval=%u latency=%u "
                              "supervision_timeout=%u (units: 1.25ms/1/10ms/10ms)",
                         conn->conn_handle, desc.conn_itvl, desc.conn_latency,
                         desc.supervision_timeout);
            }
        }
#endif
        {
            int rc = ble_gap_security_initiate(conn->conn_handle);
            ESP_LOGI(TAG, "PAIRING_START rc=%d conn=%u", rc, conn->conn_handle);
            if (rc != 0) {
                portENTER_CRITICAL(&s_connections_lock);
                conn->security_active = false;
                portEXIT_CRITICAL(&s_connections_lock);
                if (s_repair_pairing_expected) {
                    ESP_LOGE(TAG, "REPAIR_FAILED stage=security_initiate rc=%d", rc);
                    s_repair_pairing_expected = false;
                }
                set_state(XBOX_BLE_ERROR, "Pairing start failed");
                (void)ble_gap_terminate(conn->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            } else if (s_repair_pairing_expected) {
                ESP_LOGI(TAG, "REPAIR_PAIRING_STARTED conn=%u", conn->conn_handle);
            }
        }
        return 0;
    }
    case BLE_GAP_EVENT_ENC_CHANGE: {
        controller_conn_t *enc_conn = connection_by_handle(event->enc_change.conn_handle);
        if (enc_conn != NULL) {
            portENTER_CRITICAL(&s_connections_lock);
            enc_conn->security_active = false;
            portEXIT_CRITICAL(&s_connections_lock);
        }
        ESP_LOGI(TAG, "ENCRYPTION status=%d conn=%u",
                 event->enc_change.status, event->enc_change.conn_handle);
        ESP_LOGI(TAG, "BLE_GAP_EVENT_ENC_CHANGE status=%d conn=%u",
                 event->enc_change.status, event->enc_change.conn_handle);
        if (enc_conn != NULL && enc_conn->auto_reconnect_pending)
            ESP_LOGI(TAG, "AUTO_RECONNECT_RESULT stage=encryption result=%s status=%d",
                     event->enc_change.status == 0 ? "ok" : "fail",
                     event->enc_change.status);
        if (s_repair_pairing_expected && event->enc_change.status != 0 &&
            event->enc_change.status != BLE_HS_ENOTCONN) {
            ESP_LOGE(TAG, "REPAIR_FAILED stage=encryption status=%d",
                     event->enc_change.status);
            s_repair_pairing_expected = false;
        }
        if (event->enc_change.status != 0) {
            if (event->enc_change.status == BLE_HS_ENOTCONN) {
#if GAMEPAD_BLE_DIAGNOSTICS
                ESP_LOGW(TAG, "BLE_DIAG ENC_CHANGE link already absent; "
                              "waiting for DISCONNECT event");
#endif
                return 0;
            }
            set_state(XBOX_BLE_ERROR, "Pairing failed");
            if (enc_conn != NULL && enc_conn->auto_reconnect_pending && !enc_conn->failure_noted) {
                enc_conn->failure_noted = true;
                note_reconnect_failure(&enc_conn->peer_id, true, "encryption");
            }
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0)
                (void)ble_gap_terminate(event->enc_change.conn_handle,
                                        BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        begin_hid_discovery(enc_conn);
        return 0;
    }
    case BLE_GAP_EVENT_NOTIFY_RX: {
        controller_conn_t *notify_conn = connection_by_handle(event->notify_rx.conn_handle);
        if (notify_conn == NULL) return 0;
        if (!event->notify_rx.om) return 0;
        uint8_t payload[32];
        uint16_t payload_len = OS_MBUF_PKTLEN(event->notify_rx.om);
        if (payload_len > sizeof(payload)) return 0;
        if (os_mbuf_copydata(event->notify_rx.om, 0, payload_len, payload) != 0) return 0;
        for (size_t i = 0; i < notify_conn->report_count; ++i) {
            if (notify_conn->reports[i].value_handle != event->notify_rx.attr_handle ||
                notify_conn->reports[i].report_type != 1u) continue;
            xbox_ble_report_t decoded;
            int rc = xbox_ble_report_decode(payload, payload_len,
                                           notify_conn->reports[i].report_id, &decoded);
            if (rc == 0) {
                const game_input_state_t decoded_state = {
                    .buttons = decoded.buttons,
                    .left_x = decoded.left_x, .left_y = decoded.left_y,
                    .right_x = decoded.right_x, .right_y = decoded.right_y,
                    .left_trigger = decoded.left_trigger,
                    .right_trigger = decoded.right_trigger,
                    .connected = notify_conn->hid_ready,
                };
                portENTER_CRITICAL(&s_connections_lock);
                notify_conn->input = decoded_state;
                portEXIT_CRITICAL(&s_connections_lock);
                refresh_connection_inputs();
                portENTER_CRITICAL(&s_lock);
                ++s_snapshot.report_count;
                portEXIT_CRITICAL(&s_lock);
#if GAMEPAD_BLE_DIAGNOSTICS
                /* One line per button change blocks the BLE host task for
                   several ms each; diagnostics builds only. */
                if (decoded.buttons != notify_conn->last_logged_buttons) {
                    notify_conn->last_logged_buttons = decoded.buttons;
                    ESP_LOGI(TAG, "HID_INPUT id=%u len=%u hat=%02x face=%02x "
                                  "center=%02x share=%02x mapped=0x%08" PRIx32,
                             notify_conn->reports[i].report_id, payload_len,
                             payload_len > 12 ? payload[12] : 0,
                             payload_len > 13 ? payload[13] : 0,
                             payload_len > 14 ? payload[14] : 0,
                             payload_len > 15 ? payload[15] : 0,
                             decoded.buttons);
                }
#endif
            } else {
                ESP_LOGW(TAG, "HID_REPORT_UNSUPPORTED id=%u bytes=%u err=%d",
                         notify_conn->reports[i].report_id, payload_len, rc);
            }
        }
        return 0;
    }
    case BLE_GAP_EVENT_DISCONNECT: {
        ESP_LOGI(TAG, "DISCONNECTED reason=%d", event->disconnect.reason);
        ESP_LOGI(TAG, "BLE_GAP_EVENT_DISCONNECT reason=%d", event->disconnect.reason);
        controller_conn_t *gone = connection_by_handle(event->disconnect.conn.conn_handle);
        uint8_t gone_slot = 0u;
        if (gone == NULL && s_connect_in_progress) {
            /* The link dropped before the host reported it as connected (seen on 12-24: the controller
               closed it 0.4 s after the request). No connect event follows, so the attempt ends here.
               Without this the flag stayed set and no search or connection started until a restart. */
            s_connect_in_progress = false;
            const bool auto_failed = s_auto_reconnect_pending;
            s_auto_reconnect_pending = false;
            ESP_LOGW(TAG, "CONNECT_DROPPED_EARLY reason=%d auto=%u", event->disconnect.reason, auto_failed);
            if (auto_failed && !s_user_disconnect && !s_repair_pending)
                note_reconnect_failure(&s_pending_connect_addr, false, "connect_dropped");
        }
        if (gone != NULL && gone->auto_reconnect_pending) {
            ESP_LOGI(TAG, "AUTO_RECONNECT_RESULT stage=disconnect result=fail reason=%d",
                     event->disconnect.reason);
            s_auto_reconnect_pending = false;
        }
        if (gone != NULL && gone->auto_reconnect_pending && !gone->hid_ready && !gone->failure_noted &&
            !s_user_disconnect && !s_repair_pending) {
            gone->failure_noted = true;
            note_reconnect_failure(&gone->peer_id, true, "disconnect");
        }
        if (gone != NULL) {
            controller_route_t connections[2];
            copy_connection_routes(connections);
            gone_slot = effective_player_slot(
                connections, (size_t)(gone - s_connections));
            if (gone_slot >= 1u && gone_slot <= 2u) game_input_clear_player(gone_slot);
            if (gone_slot >= 1u && gone_slot <= 2u)
                ESP_LOGI(TAG, "GBA_BLE_DISCONNECTED player=%u", gone_slot);
            portENTER_CRITICAL(&s_connections_lock);
            memset(gone, 0, sizeof(*gone));
            portEXIT_CRITICAL(&s_connections_lock);
            ESP_LOGI(TAG, "GBA_BLE_ACTIVE_CONNECTIONS count=%u", (unsigned)active_connection_count());
        }
        if (s_repair_pairing_expected) {
            ESP_LOGE(TAG, "REPAIR_FAILED stage=disconnect reason=%d",
                     event->disconnect.reason);
            s_repair_pairing_expected = false;
        }
        if (s_repair_wait_disconnect && active_connection_count() == 0u) {
            s_repair_wait_disconnect = false;
            (void)finish_repair_delete();
            return 0;
        }
        if (gone_slot == 1u) {
            controller_conn_t *remaining = NULL;
            for (size_t i = 0; i < 2u; ++i)
                if (s_connections[i].used && s_connections[i].hid_ready) remaining = &s_connections[i];
            if (remaining != NULL) {
                for (size_t i = 0; i < gamepad_registry_count(); ++i) {
                    gamepad_registry_entry_t entry;
                    if (gamepad_registry_get(i, &entry) && entry.address_type == remaining->peer_id.type &&
                        memcmp(entry.address, remaining->peer_id.val, sizeof(entry.address)) == 0) {
                        (void)gamepad_registry_assign_player(i, 1u);
                        break;
                    }
                }
                portENTER_CRITICAL(&s_connections_lock);
                remaining->player_slot = 1u;
                portEXIT_CRITICAL(&s_connections_lock);
                refresh_connection_inputs();
                ESP_LOGI(TAG, "BLE_PLAYER_PROMOTED from=2 to=1");
                ESP_LOGI(TAG, "GBA_PLAYER_ROLE_CHANGED");
            }
        }
        if (active_connection_count() == 0u)
            set_state(s_enabled ? XBOX_BLE_IDLE : XBOX_BLE_DISABLED,
                      "Controller disconnected");
        if (s_enabled) {
            if (s_auto_reconnect_enabled)
                ESP_LOGI(TAG, "AUTO_RECONNECT_START phase=disconnect registry_count=%u bond_count=%d",
                         (unsigned)gamepad_registry_count(), s_nimble_bond_count);
            start_scan();
        }
        return 0;
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0)
            (void)ble_store_util_delete_peer(&desc.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        ESP_LOGI(TAG, "PAIRING_ACTION action=%d", event->passkey.params.action);
        if (event->passkey.params.action == BLE_SM_IOACT_NONE)
            (void)ble_sm_inject_io(event->passkey.conn_handle, NULL);
        return 0;
    default:
        return 0;
    }
}

static void start_scan(void)
{
    if (s_repair_pending) return;
    if (!s_host_ready || !s_enabled || s_connect_in_progress || active_connection_count() >= 2u) return;
    if (s_snapshot.state == XBOX_BLE_SCANNING) return;
    struct ble_gap_disc_params params;
    memset(&params, 0, sizeof(params));
    params.passive = 0;
    params.filter_duplicates = 1;
    params.itvl = 0x30;
    params.window = 0x30;
    params.limited = 0;
    portENTER_CRITICAL(&s_lock);
    s_snapshot.device_count = 0;
    s_snapshot.all_device_count = 0;
    memset(s_snapshot.devices, 0, sizeof(s_snapshot.devices));
    memset(s_snapshot.all_devices, 0, sizeof(s_snapshot.all_devices));
    portEXIT_CRITICAL(&s_lock);
    s_auto_connect_attempted = false;
    int rc = ble_gap_disc(s_own_addr_type, XBOX_SCAN_DURATION_MS,
                          &params, gap_event, NULL);
    if (rc == BLE_HS_EALREADY) {
        ESP_LOGI(TAG, "SCAN_ALREADY_ACTIVE");
        set_state(XBOX_BLE_SCANNING, "Search in progress");
        return;
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "SCAN_START_FAILED rc=%d", rc);
        set_state(XBOX_BLE_ERROR, "Scan failed");
        return;
    }
    set_state(XBOX_BLE_SCANNING, "Looking for controllers");
}

void xbox_ble_host_scan(void)
{
    if (!s_enabled || !s_host_ready) return;
    if (s_repair_pending) {
        ESP_LOGI(TAG, "REPAIR_SCAN_BLOCKED pending=1");
        return;
    }
    if (s_snapshot.state == XBOX_BLE_SCANNING) {
        ESP_LOGI(TAG, "SCAN_REQUEST_IGNORED already scanning");
        return;
    }
    s_user_disconnect = false;
    if (!s_repair_pairing_expected) s_preferred_peer_valid = false;
    start_scan();
}

void xbox_ble_host_stop_scan(void)
{
    if (s_host_ready && s_snapshot.state == XBOX_BLE_SCANNING)
        (void)ble_gap_disc_cancel();
}

void xbox_ble_host_connect(size_t device_index)
{
    if (s_repair_pending) return;
    if (!s_host_ready || !s_enabled || s_connect_in_progress || active_connection_count() >= 2u) return;
    if (device_index >= s_snapshot.device_count) return;
    xbox_ble_device_t device;
    portENTER_CRITICAL(&s_lock);
    device = s_snapshot.devices[device_index];
    portEXIT_CRITICAL(&s_lock);
    ble_addr_t addr = {0};
    if (sscanf(device.address, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
               &addr.val[5], &addr.val[4], &addr.val[3], &addr.val[2],
               &addr.val[1], &addr.val[0]) != 6) return;
    addr.type = device.address_type;
    connect_address(addr, device.rssi);
}

static void connect_address(ble_addr_t addr, int8_t rssi)
{
    if (s_repair_pending) return;
    if (!s_host_ready || !s_enabled || s_connect_in_progress || active_connection_count() >= 2u) return;
    const bool scan_active = ble_gap_disc_active() != 0;
    set_state(XBOX_BLE_CONNECTING, "Connecting");
    s_pending_connect_addr = addr;
    s_connect_in_progress = true;
    char address[18];
    format_addr(&addr, address);
    ESP_LOGI(TAG, "CONNECT_REQUEST peer=%s addr_type=%u own_addr_type=%u rssi=%d scan_active=%u",
             address, addr.type, s_own_addr_type, rssi, scan_active);
    if (scan_active) {
        int cancel_rc = ble_gap_disc_cancel();
        ESP_LOGI(TAG, "SCAN_CANCEL_FOR_CONNECT rc=%d active_after=%d",
                 cancel_rc, ble_gap_disc_active());
        if (cancel_rc != 0 && ble_gap_disc_active() != 0) {
            ESP_LOGE(TAG, "CONNECT_ABORT scan could not be stopped rc=%d", cancel_rc);
            set_state(XBOX_BLE_ERROR, "Could not stop scan");
            s_connect_in_progress = false;
            schedule_rescan(2000);
            return;
        }
    }
    start_pending_connection();
}

void xbox_ble_host_connect_known(size_t known_index)
{
    if (s_repair_pending) return;
    gamepad_registry_entry_t entry;
    if (!gamepad_registry_get(known_index, &entry)) return;
    s_preferred_peer.type = entry.address_type;
    memcpy(s_preferred_peer.val, entry.address, sizeof(s_preferred_peer.val));
    s_preferred_peer_valid = true;
    s_user_disconnect = false;
    s_auto_reconnect_enabled = true;
    if (ble_gap_disc_active()) {
        s_auto_connect_attempted = false;
    } else {
        start_scan();
    }
}

static void start_pending_connection(void)
{
    const ble_addr_t addr = s_pending_connect_addr;
    char address[18];
    format_addr(&addr, address);
    ESP_LOGI(TAG, "CONNECT_START peer=%s addr_type=%u own_addr_type=%u timeout_ms=30000",
             address, addr.type, s_own_addr_type);
    int rc = ble_gap_connect(s_own_addr_type, &addr, 30000, NULL, gap_event, NULL);
    ESP_LOGI(TAG, "CONNECT_START_RESULT rc=%d", rc);
    if (rc != 0) {
        s_connect_in_progress = false;
        ESP_LOGE(TAG, "CONNECT_START_FAILED rc=%d", rc);
        set_state(XBOX_BLE_ERROR, "Connect start failed");
    }
}

void xbox_ble_host_disconnect(void)
{
    s_auto_reconnect_enabled = false;
    uint16_t handles[2] = {BLE_HS_CONN_HANDLE_NONE, BLE_HS_CONN_HANDLE_NONE};
    portENTER_CRITICAL(&s_connections_lock);
    for (size_t i = 0; i < 2u; ++i)
        if (s_connections[i].used) handles[i] = s_connections[i].conn_handle;
    portEXIT_CRITICAL(&s_connections_lock);
    for (size_t i = 0; i < 2u; ++i) if (handles[i] != BLE_HS_CONN_HANDLE_NONE) {
        s_user_disconnect = true;
        (void)ble_gap_terminate(handles[i], BLE_ERR_REM_USER_CONN_TERM);
    }
}

void xbox_ble_host_disconnect_known(size_t known_index)
{
    gamepad_registry_entry_t entry;
    if (!gamepad_registry_get(known_index, &entry)) return;
    ble_addr_t peer = {.type = entry.address_type};
    memcpy(peer.val, entry.address, sizeof(peer.val));
    const uint16_t handle = connection_handle_for_peer(&peer);
    if (handle != BLE_HS_CONN_HANDLE_NONE) {
        s_user_disconnect = true;
        (void)ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
    }
}

/* ================== a saved controller that does not reconnect ==================
 * 1. a failed reconnect is retried (a rescan after a short pause, it used to stop in the error state);
 * 2. the second failure of the same controller after it was seen (encryption / key problem), or the fifth of any kind:
 *    the stale key of this phone is removed and the controller is paired again without the user (silent);
 * 3. if that fails too, the UI shows a message (NEEDS_USER); on OK the host scans in the background for the
 *    controller in pairing mode and restores the link and the keys (WAITING_PAIRING).
 * The message is stored (NVS) until a controller is connected, so an emulator that cannot show it leaves it for Game OS. */
#define RECOVERY_NVS_NAMESPACE "gamepad_rec"
#define RECOVERY_NVS_KEY "peer"

static void fill_fail_name(const ble_addr_t *peer)
{
    snprintf(s_fail_name, sizeof(s_fail_name), "Controller");
    for (size_t i = 0; i < gamepad_registry_count(); ++i) {
        gamepad_registry_entry_t entry;
        if (gamepad_registry_get(i, &entry) && entry.address_type == peer->type &&
            memcmp(entry.address, peer->val, sizeof(entry.address)) == 0 && entry.name[0] != '\0') {
            snprintf(s_fail_name, sizeof(s_fail_name), "%s", entry.name);
            break;
        }
    }
}

static void recovery_set(xbox_ble_recovery_t recovery)
{
    portENTER_CRITICAL(&s_lock);
    s_recovery = recovery;
    s_snapshot.recovery = recovery;
    snprintf(s_snapshot.recovery_name, sizeof(s_snapshot.recovery_name), "%s", s_fail_name);
    portEXIT_CRITICAL(&s_lock);
}

static void recovery_persist(void)
{
    if (!s_fail_peer_valid) return;
    uint8_t blob[7];
    blob[0] = s_fail_peer.type;
    memcpy(&blob[1], s_fail_peer.val, 6);
    nvs_handle_t handle;
    if (nvs_open(RECOVERY_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return;
    if (nvs_set_blob(handle, RECOVERY_NVS_KEY, blob, sizeof(blob)) == ESP_OK) (void)nvs_commit(handle);
    nvs_close(handle);
    s_alert_persisted = true;
}

static void recovery_clear_persist(void)
{
    if (!s_alert_persisted) return;
    nvs_handle_t handle;
    if (nvs_open(RECOVERY_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        (void)nvs_erase_key(handle, RECOVERY_NVS_KEY);
        (void)nvs_commit(handle);
        nvs_close(handle);
    }
    s_alert_persisted = false;
}

static void recovery_load_persisted(void)
{
    uint8_t blob[7];
    size_t size = sizeof(blob);
    nvs_handle_t handle;
    if (nvs_open(RECOVERY_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) return;
    const esp_err_t err = nvs_get_blob(handle, RECOVERY_NVS_KEY, blob, &size);
    nvs_close(handle);
    if (err != ESP_OK || size != sizeof(blob)) return;
    s_fail_peer.type = blob[0];
    memcpy(s_fail_peer.val, &blob[1], 6);
    s_fail_peer_valid = true;
    fill_fail_name(&s_fail_peer);
    s_alert_persisted = true;
    ESP_LOGW(TAG, "RECOVERY_PENDING_FROM_EARLIER_START name=%s", s_fail_name);
}

static void recovery_needs_user(void)
{
    s_silent_repair = false;
    s_alert_seen_this_start = true;
    recovery_set(XBOX_BLE_RECOVERY_NEEDS_USER);
    recovery_persist();
    s_repair_pairing_expected = false;
    s_auto_reconnect_enabled = false;     /* no more attempts until the user has answered */
    if (ble_gap_disc_active()) (void)ble_gap_disc_cancel();
    ESP_LOGW(TAG, "RECOVERY_NEEDS_USER name=%s", s_fail_name);
}

static void recovery_wait_expired(void)
{
    ESP_LOGW(TAG, "RECOVERY_WAIT_EXPIRED name=%s", s_fail_name);
    s_repair_pairing_expected = false;
    s_preferred_peer_valid = false;
    s_auto_reconnect_enabled = true;
    recovery_set(XBOX_BLE_RECOVERY_NONE);    /* the message stays stored: it comes back at the next start */
}

static void rescan_cb(TimerHandle_t timer)
{
    (void)timer;
    if (s_host_ready && s_enabled && !s_user_disconnect && s_recovery != XBOX_BLE_RECOVERY_NEEDS_USER) start_scan();
}

static void schedule_rescan(uint32_t delay_ms)
{
    const TickType_t ticks = pdMS_TO_TICKS(delay_ms) == 0 ? 1 : pdMS_TO_TICKS(delay_ms);
    if (s_rescan_timer == NULL) s_rescan_timer = xTimerCreate("ble_rescan", ticks, pdFALSE, NULL, rescan_cb);
    if (s_rescan_timer != NULL) (void)xTimerChangePeriod(s_rescan_timer, ticks, 0);
}

static void begin_silent_repair(const ble_addr_t *peer)
{
    struct ble_store_key_sec key = {0};
    struct ble_store_value_sec value = {0};
    key.peer_addr = *peer;
    const bool had_bond = ble_store_read_peer_sec(&key, &value) == 0;
    if (had_bond) (void)ble_store_util_delete_peer(peer);
    ESP_LOGW(TAG, "RECOVERY_SILENT_REPAIR name=%s stale_bond_removed=%u", s_fail_name, had_bond);
    s_silent_repair = true;
    s_preferred_peer = *peer;
    s_preferred_peer_valid = true;
    s_user_disconnect = false;
    s_auto_reconnect_enabled = true;
    recovery_set(XBOX_BLE_RECOVERY_SILENT);
    schedule_rescan(500);
}

static void begin_pairing_wait(const ble_addr_t *peer)
{
    if (peer != NULL && peer != &s_fail_peer) {
        s_fail_peer = *peer;
        s_fail_peer_valid = true;
        fill_fail_name(peer);
    }
    s_silent_repair = false;
    s_fail_count = 0;
    s_preferred_peer_valid = false;          /* any controller in pairing mode is accepted, see the discovery handler */
    s_user_disconnect = false;
    s_auto_reconnect_enabled = true;
    s_repair_pairing_expected = true;
    s_recovery_deadline_us = esp_timer_get_time() + RECOVERY_WAIT_US;
    recovery_set(XBOX_BLE_RECOVERY_WAITING_PAIRING);
    set_state(XBOX_BLE_IDLE, "Hold the Pair button of the controller");
    ESP_LOGI(TAG, "RECOVERY_WAITING_PAIRING name=%s", s_fail_name);
    start_scan();
}

static void note_reconnect_failure(const ble_addr_t *peer, bool bond_level, const char *stage)
{
    if (peer == NULL || s_repair_pending) return;
    if (s_recovery == XBOX_BLE_RECOVERY_WAITING_PAIRING || s_recovery == XBOX_BLE_RECOVERY_NEEDS_USER) return;
    if (!s_fail_peer_valid || !same_peer(&s_fail_peer, peer)) {
        s_fail_peer = *peer;
        s_fail_peer_valid = true;
        s_fail_count = 0;
        fill_fail_name(peer);
    }
    if (s_fail_count < 255u) ++s_fail_count;
    ESP_LOGW(TAG, "RECOVERY_FAILURE stage=%s bond_level=%u count=%u silent=%u name=%s", stage, bond_level,
             s_fail_count, s_silent_repair, s_fail_name);
    if (s_silent_repair) {                    /* the silent pairing did not work either: the user is needed */
        recovery_needs_user();
        return;
    }
    if ((bond_level && s_fail_count >= 2u) || s_fail_count >= 5u) {
        begin_silent_repair(peer);
        return;
    }
    schedule_rescan(2000);
}

static void note_reconnect_success(const ble_addr_t *peer)
{
    const bool recovering = s_recovery != XBOX_BLE_RECOVERY_NONE || s_fail_count != 0u || s_alert_persisted;
    if (s_recovery != XBOX_BLE_RECOVERY_NONE && s_fail_peer_valid && peer != NULL && !same_peer(&s_fail_peer, peer)) {
        /* the controller came back under another address: the old entry is stale */
        (void)gamepad_registry_remove(s_fail_peer.val, s_fail_peer.type);
        ESP_LOGW(TAG, "RECOVERY_STALE_ENTRY_REMOVED");
    }
    s_fail_count = 0;
    s_fail_peer_valid = false;
    s_silent_repair = false;
    if (s_recovery != XBOX_BLE_RECOVERY_NONE) recovery_set(XBOX_BLE_RECOVERY_NONE);
    recovery_clear_persist();
    if (recovering) ESP_LOGI(TAG, "RECOVERY_SUCCESS");
}

void xbox_ble_host_recovery_ack(void)
{
    if (s_recovery != XBOX_BLE_RECOVERY_NEEDS_USER) return;
    if (s_fail_peer_valid) {                 /* our stale key must not be there when the controller is paired again */
        struct ble_store_key_sec key = {0};
        struct ble_store_value_sec value = {0};
        key.peer_addr = s_fail_peer;
        if (ble_store_read_peer_sec(&key, &value) == 0) (void)ble_store_util_delete_peer(&s_fail_peer);
    }
    begin_pairing_wait(&s_fail_peer);
}

xbox_ble_recovery_t xbox_ble_host_recovery_state(char *name, size_t name_size)
{
    /* A message left by an earlier start (it could not be shown there): show it when nothing has connected for a while. */
    if (s_alert_persisted && !s_alert_seen_this_start && s_recovery == XBOX_BLE_RECOVERY_NONE && s_host_ready &&
        s_enabled && active_connection_count() == 0u && esp_timer_get_time() > RECOVERY_PERSIST_GRACE_US) {
        recovery_needs_user();
    }
    if (name != NULL && name_size != 0u) snprintf(name, name_size, "%s", s_fail_name);
    return s_recovery;
}

static bool pairing_candidate(const ble_addr_t *addr)
{
    char text[18];
    format_addr(addr, text);
    bool found = false;
    portENTER_CRITICAL(&s_lock);
    for (size_t i = 0; i < s_snapshot.device_count && i < XBOX_BLE_DEVICE_CAPACITY; ++i) {
        const xbox_ble_device_t *row = &s_snapshot.devices[i];
        if (row->classification != XBOX_BLE_DEVICE_OTHER && strcmp(row->address, text) == 0) {
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    return found;
}

static void reset_device_row(xbox_ble_device_t *row, const char *text)
{
    if (strcmp(row->address, text) != 0) return;
    row->repair_available = false;
    if (row->classification == XBOX_BLE_DEVICE_KNOWN_GAMEPAD)
        row->classification = (row->has_gamepad_appearance || row->has_controller_name)
            ? XBOX_BLE_DEVICE_GAMEPAD_CANDIDATE : XBOX_BLE_DEVICE_OTHER;
}

/* After a controller was removed from the saved list the rows of the search list must not keep "known" and "repair". */
static void clear_peer_rows(const ble_addr_t *peer)
{
    char text[18];
    format_addr(peer, text);
    portENTER_CRITICAL(&s_lock);
    for (size_t i = 0; i < XBOX_BLE_DEVICE_CAPACITY; ++i) reset_device_row(&s_snapshot.devices[i], text);
    for (size_t i = 0; i < XBOX_BLE_ALL_DEVICE_CAPACITY; ++i) reset_device_row(&s_snapshot.all_devices[i], text);
    portEXIT_CRITICAL(&s_lock);
}

esp_err_t xbox_ble_host_forget_known(size_t index)
{
    gamepad_registry_entry_t entry;
    if (!s_host_ready) return ESP_ERR_INVALID_STATE;
    if (!gamepad_registry_get(index, &entry)) return ESP_ERR_NOT_FOUND;
    ble_addr_t peer = {.type = entry.address_type};
    memcpy(peer.val, entry.address, sizeof(peer.val));
    const uint16_t connected_handle = connection_handle_for_peer(&peer);
    if (connected_handle != BLE_HS_CONN_HANDLE_NONE) {
        s_user_disconnect = true;
        (void)ble_gap_terminate(connected_handle, BLE_ERR_REM_USER_CONN_TERM);
    }

    struct ble_store_key_sec key = {0};
    struct ble_store_value_sec value = {0};
    key.peer_addr = peer;
    const int lookup_rc = ble_store_read_peer_sec(&key, &value);
    int delete_rc = 0;
    if (lookup_rc == 0) delete_rc = ble_store_util_delete_peer(&peer);
    else if (lookup_rc != BLE_HS_ENOENT) delete_rc = lookup_rc;

    int verify_rc = 0;
    if (delete_rc == 0) {
        memset(&key, 0, sizeof(key));
        memset(&value, 0, sizeof(value));
        key.peer_addr = peer;
        verify_rc = ble_store_read_peer_sec(&key, &value);
        if (verify_rc == BLE_HS_ENOENT) verify_rc = 0;
    }
    bool registry_removed = false;
    if (delete_rc == 0 && verify_rc == 0)
        registry_removed = gamepad_registry_remove(entry.address,
                                                   entry.address_type);
    if (registry_removed) clear_peer_rows(&peer);
    ESP_LOGI(TAG,
        "KNOWN_CONTROLLER_REMOVE index=%u bond_present=%u delete_rc=%d verify_rc=%d registry_removed=%u",
        (unsigned)index, lookup_rc == 0, delete_rc, verify_rc,
        registry_removed);
    if (delete_rc != 0 || verify_rc != 0) return ESP_FAIL;
    return registry_removed ? ESP_OK : ESP_FAIL;
}

static bool same_peer(const ble_addr_t *a, const ble_addr_t *b)
{
    return a->type == b->type && memcmp(a->val, b->val, sizeof(a->val)) == 0;
}

static esp_err_t validate_bond_peer(ble_addr_t *peer)
{
    if (peer == NULL || !s_host_ready) return ESP_ERR_INVALID_ARG;

    ble_addr_t bonded_peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int bonded_count = 0;
    const int list_rc = ble_store_util_bonded_peers(
        bonded_peers, &bonded_count, CONFIG_BT_NIMBLE_MAX_BONDS);
    if (list_rc != 0) return ESP_FAIL;
    unsigned bond_matches = 0;
    for (int i = 0; i < bonded_count; ++i)
        if (same_peer(&bonded_peers[i], peer)) ++bond_matches;
    if (bond_matches != 1) return ESP_ERR_NOT_FOUND;

    struct ble_store_key_sec key = {0};
    struct ble_store_value_sec value = {0};
    key.peer_addr = *peer;
    const int read_rc = ble_store_read_peer_sec(&key, &value);
    if (read_rc != 0 || !value.ltk_present) return ESP_ERR_NOT_FOUND;
    return ESP_OK;
}

static esp_err_t validate_repair_peer(size_t index, ble_addr_t *peer)
{
    if (peer == NULL || index >= gamepad_registry_count()) return ESP_ERR_INVALID_ARG;
    gamepad_registry_entry_t entry;
    if (!gamepad_registry_get(index, &entry)) return ESP_ERR_NOT_FOUND;
    peer->type = entry.address_type;
    memcpy(peer->val, entry.address, sizeof(peer->val));
    unsigned matches = 0;
    for (size_t i = 0; i < gamepad_registry_count(); ++i) {
        gamepad_registry_entry_t candidate;
        if (gamepad_registry_get(i, &candidate) && candidate.address_type == peer->type &&
            memcmp(candidate.address, peer->val, sizeof(peer->val)) == 0) ++matches;
    }
    if (matches != 1) return ESP_ERR_INVALID_STATE;
    return validate_bond_peer(peer);
}

static esp_err_t finish_repair_delete(void)
{
    if (!s_repair_pending || active_connection_count() != 0u ||
        any_connection_security_active()) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=not_idle conn=%u security_active=%u",
                 primary_connection_handle(), any_connection_security_active());
        s_repair_pending = false;
        s_repair_wait_disconnect = false;
        s_repair_wait_scan = false;
        return ESP_ERR_INVALID_STATE;
    }

    /* Recheck identity immediately before deleting, after disconnect/scan stop. */
    ble_addr_t verified_peer = {0};
    verified_peer = s_repair_peer;
    esp_err_t verify_err = validate_bond_peer(&verified_peer);
    if (verify_err != ESP_OK || !same_peer(&verified_peer, &s_repair_peer)) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=identity_recheck err=%s",
                 esp_err_to_name(verify_err));
        s_repair_pending = false;
        set_state(XBOX_BLE_ERROR, "Repair identity mismatch");
        return ESP_ERR_INVALID_STATE;
    }

    const int delete_rc = ble_store_util_delete_peer(&s_repair_peer);
    struct ble_store_key_sec key = {0};
    struct ble_store_value_sec value = {0};
    key.peer_addr = s_repair_peer;
    const int lookup_rc = ble_store_read_peer_sec(&key, &value);
    const bool absent = lookup_rc == BLE_HS_ENOENT;
    ESP_LOGI(TAG, "REPAIR_BOND_DELETE_RESULT rc=%d verify_rc=%d absent=%u",
             delete_rc, lookup_rc, absent);
    s_repair_pending = false;
    if (delete_rc != 0 || !absent) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=delete_or_verify delete_rc=%d lookup_rc=%d",
                 delete_rc, lookup_rc);
        set_state(XBOX_BLE_ERROR, "Repair key removal failed");
        return ESP_FAIL;
    }

    begin_pairing_wait(&s_repair_peer);
    return ESP_OK;
}

esp_err_t xbox_ble_host_repair_known(size_t index,
                                     const xbox_ble_known_device_t *selected)
{
    ESP_LOGI(TAG, "REPAIR_CONFIRM source=saved index=%u", (unsigned)index);
    if (!s_host_ready || !s_enabled) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=host_unavailable");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_repair_pending) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=already_pending");
        return ESP_ERR_INVALID_STATE;
    }

    ble_addr_t peer = {0};
    esp_err_t err = validate_repair_peer(index, &peer);
    if (err == ESP_ERR_NOT_FOUND && index < gamepad_registry_count()) {
        ESP_LOGW(TAG, "REPAIR_NO_BOND index=%u: waiting for the controller in pairing mode", (unsigned)index);
        begin_pairing_wait(&peer);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=identity_validation err=%s",
                 esp_err_to_name(err));
        return err;
    }
    ble_addr_t selected_peer = {0};
    if (selected == NULL || selected->device.address_type != peer.type ||
        sscanf(selected->device.address, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
               &selected_peer.val[5], &selected_peer.val[4],
               &selected_peer.val[3], &selected_peer.val[2],
               &selected_peer.val[1], &selected_peer.val[0]) != 6) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=selected_identity_invalid");
        return ESP_ERR_INVALID_ARG;
    }
    selected_peer.type = selected->device.address_type;
    if (!same_peer(&selected_peer, &peer)) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=selected_identity_changed");
        return ESP_ERR_INVALID_STATE;
    }

    struct ble_gap_conn_desc desc;
    if (active_connection_count() != 0u) {
        if (ble_gap_conn_find(primary_connection_handle(), &desc) != 0) {
            ESP_LOGE(TAG, "REPAIR_FAILED stage=active_connection_lookup");
            return ESP_ERR_INVALID_STATE;
        }
    } else if (s_snapshot.state == XBOX_BLE_CONNECTING) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=connection_pending");
        return ESP_ERR_INVALID_STATE;
    }

    s_repair_index = index;
    s_repair_peer = peer;
    s_repair_pending = true;
    ESP_LOGI(TAG, "REPAIR_CONFIRMED index=%u identity_verified=1",
             (unsigned)index);

    if (active_connection_count() != 0u) {
        s_repair_wait_disconnect = true;
        set_state(XBOX_BLE_CONNECTING, "Disconnecting before repair");
        xbox_ble_host_disconnect();
        err = 0;
        if (err != 0) {
            s_repair_wait_disconnect = false;
            s_repair_pending = false;
            ESP_LOGE(TAG, "REPAIR_FAILED stage=terminate rc=%d", err);
            return ESP_FAIL;
        }
        return ESP_OK;
    }

    if (ble_gap_disc_active()) {
        s_repair_wait_scan = true;
        err = ble_gap_disc_cancel();
        if (err != 0) {
            s_repair_wait_scan = false;
            s_repair_pending = false;
            ESP_LOGE(TAG, "REPAIR_FAILED stage=scan_cancel rc=%d", err);
            return ESP_FAIL;
        }
        return ESP_OK;
    }

    return finish_repair_delete();
}

esp_err_t xbox_ble_host_repair_discovered(size_t index,
                                          const xbox_ble_device_t *selected)
{
    ESP_LOGI(TAG, "REPAIR_CONFIRM source=discovered index=%u", (unsigned)index);
    if (!s_host_ready || !s_enabled || s_repair_pending || selected == NULL ||
        !selected->repair_available ||
        (selected->classification != XBOX_BLE_DEVICE_GAMEPAD_CANDIDATE &&
         selected->classification != XBOX_BLE_DEVICE_KNOWN_GAMEPAD)) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=discovered_selection_invalid");
        return ESP_ERR_INVALID_STATE;
    }
    ble_addr_t peer = {0};
    portENTER_CRITICAL(&s_lock);
    const bool current_match = index < s_snapshot.device_count &&
        s_snapshot.devices[index].repair_available &&
        s_snapshot.devices[index].address_type == selected->address_type &&
        strcmp(s_snapshot.devices[index].address, selected->address) == 0;
    portEXIT_CRITICAL(&s_lock);
    if (!current_match || sscanf(selected->address,
        "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx", &peer.val[5], &peer.val[4],
        &peer.val[3], &peer.val[2], &peer.val[1], &peer.val[0]) != 6) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=discovered_identity_ambiguous");
        return ESP_ERR_INVALID_STATE;
    }
    peer.type = selected->address_type;
    esp_err_t err = validate_bond_peer(&peer);
    if (err == ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "REPAIR_NO_BOND source=discovered: waiting for the controller in pairing mode");
        begin_pairing_wait(&peer);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=discovered_bond_recheck err=%s",
                 esp_err_to_name(err));
        return err;
    }
    for (size_t i = 0; i < gamepad_registry_count(); ++i) {
        gamepad_registry_entry_t old;
        if (gamepad_registry_get(i, &old) && old.address_type == peer.type &&
            memcmp(old.address, peer.val, sizeof(peer.val)) == 0) {
            ESP_LOGE(TAG, "REPAIR_FAILED stage=use_saved_list");
            return ESP_ERR_INVALID_STATE;
        }
    }
    if (active_connection_count() != 0u && s_snapshot.state == XBOX_BLE_CONNECTING) {
        ESP_LOGE(TAG, "REPAIR_FAILED stage=connection_pending");
        return ESP_ERR_INVALID_STATE;
    }
    s_repair_index = index;
    s_repair_peer = peer;
    s_repair_pending = true;
    if (active_connection_count() != 0u) {
        s_repair_wait_disconnect = true;
        set_state(XBOX_BLE_CONNECTING, "Disconnecting before repair");
        xbox_ble_host_disconnect();
        err = 0;
        if (err != 0) {
            s_repair_wait_disconnect = false;
            s_repair_pending = false;
            ESP_LOGE(TAG, "REPAIR_FAILED stage=terminate rc=%d", err);
            return ESP_FAIL;
        }
        return ESP_OK;
    }
    if (ble_gap_disc_active()) {
        s_repair_wait_scan = true;
        err = ble_gap_disc_cancel();
        if (err != 0) {
            s_repair_wait_scan = false;
            s_repair_pending = false;
            ESP_LOGE(TAG, "REPAIR_FAILED stage=scan_cancel rc=%d", err);
            return ESP_FAIL;
        }
        return ESP_OK;
    }
    return finish_repair_delete();
}

void xbox_ble_host_assign_player(size_t index, uint8_t player_slot)
{
    if (gamepad_registry_assign_player(index, player_slot)) {
        refresh_connection_inputs();
        ESP_LOGI(TAG, "KNOWN_CONTROLLER_PLAYER index=%u player=%u",
                 (unsigned)index, player_slot);
        ESP_LOGI(TAG, "GBA_PLAYER_ROLE_CHANGED");
    }
}

static void begin_hid_discovery(controller_conn_t *conn)
{
    if (conn == NULL || conn->discovery_started) return;
    conn->discovery_started = true;
    conn->hid_start = conn->hid_end = 0;
    conn->map_handle = 0;
    conn->report_count = conn->descriptor_index = 0;
    conn->report_map_size = 0;
    memset(conn->reports, 0, sizeof(conn->reports));
    set_state(XBOX_BLE_BLE_CONNECTED, "Discovering HID service");
    int rc = ble_gattc_disc_all_svcs(conn->conn_handle, discover_services_cb, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "SERVICE_DISCOVERY_START_FAILED rc=%d", rc);
        set_state(XBOX_BLE_ERROR, "HID discovery failed");
        (void)ble_gap_terminate(conn->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
}

static int discover_services_cb(uint16_t conn_handle,
                                const struct ble_gatt_error *error,
                                const struct ble_gatt_svc *service, void *arg)
{
    (void)arg;
    controller_conn_t *conn = connection_by_handle(conn_handle);
    if (conn == NULL) return 0;
    if (error->status == 0 && service != NULL) {
        if (ble_uuid_u16(&service->uuid.u) == XBOX_HID_SERVICE_UUID) {
            conn->hid_start = service->start_handle;
            conn->hid_end = service->end_handle;
            ESP_LOGI(TAG, "GATT_HID_SERVICE conn=%u start=%u end=%u", conn_handle, conn->hid_start, conn->hid_end);
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGE(TAG, "SERVICE_DISCOVERY_FAILED status=%d", error->status);
        set_state(XBOX_BLE_ERROR, "Service discovery failed");
        return 0;
    }
    if (conn->hid_start == 0) {
        set_state(XBOX_BLE_ERROR, "HID service not found");
        (void)ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return 0;
    }
    (void)ble_gattc_disc_all_chrs(conn_handle, conn->hid_start, conn->hid_end,
                                  discover_chars_cb, NULL);
    return 0;
}

static int discover_chars_cb(uint16_t conn_handle,
                             const struct ble_gatt_error *error,
                             const struct ble_gatt_chr *chr, void *arg)
{
    (void)arg;
    controller_conn_t *conn = connection_by_handle(conn_handle);
    if (conn == NULL) return 0;
    if (error->status == 0 && chr != NULL) {
        const uint16_t uuid = ble_uuid_u16(&chr->uuid.u);
        if (uuid == XBOX_REPORT_MAP_UUID) conn->map_handle = chr->val_handle;
        if (uuid == XBOX_REPORT_UUID && conn->report_count < XBOX_MAX_REPORT_CHARS) {
            report_chr_t *report = &conn->reports[conn->report_count++];
            report->value_handle = chr->val_handle;
            report->properties = chr->properties;
            report->end_handle = conn->hid_end;
            ESP_LOGI(TAG, "GATT_REPORT_CHAR handle=%u properties=0x%02x",
                     chr->val_handle, chr->properties);
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGE(TAG, "CHAR_DISCOVERY_FAILED status=%d", error->status);
        set_state(XBOX_BLE_ERROR, "Characteristic discovery failed");
        return 0;
    }
    if (conn->map_handle == 0 || conn->report_count == 0) {
        ESP_LOGE(TAG, "HID_REQUIRED_CHARS_MISSING map=%u reports=%u",
                 conn->map_handle, (unsigned)conn->report_count);
        set_state(XBOX_BLE_ERROR, "HID report service incomplete");
        (void)ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return 0;
    }
    for (size_t i = 0; i + 1 < conn->report_count; ++i)
        conn->reports[i].end_handle = (uint16_t)(conn->reports[i + 1].value_handle - 2u);
    conn->descriptor_index = 0;
    discover_next_report_desc(conn);
    return 0;
}

static void discover_next_report_desc(controller_conn_t *conn)
{
    if (conn == NULL) return;
    while (conn->descriptor_index < conn->report_count) {
        report_chr_t *report = &conn->reports[conn->descriptor_index];
        /* NimBLE expects the characteristic value handle here and starts
         * descriptor discovery at value_handle + 1 internally. */
        uint16_t start = report->value_handle;
        if ((uint16_t)(start + 1u) > report->end_handle) {
            ++conn->descriptor_index;
            continue;
        }
        int rc = ble_gattc_disc_all_dscs(conn->conn_handle, start, report->end_handle,
                                         discover_report_desc_cb,
                                         (void *)(uintptr_t)conn->descriptor_index);
        if (rc != 0) {
            ESP_LOGE(TAG, "DESC_DISCOVERY_START_FAILED report=%u rc=%d",
                     (unsigned)conn->descriptor_index, rc);
            set_state(XBOX_BLE_ERROR, "HID descriptor discovery failed");
            return;
        }
        return;
    }
    ESP_LOGI(TAG, "GATT_REPORT_REFS count=%u", (unsigned)conn->report_count);
    for (size_t i = 0; i < conn->report_count; ++i) {
        ESP_LOGI(TAG, "GATT_REPORT_REF id=%u type=%u char=%u cccd=%u",
                 conn->reports[i].report_id, conn->reports[i].report_type,
                 conn->reports[i].value_handle, conn->reports[i].cccd_handle);
    }
    int rc = ble_gattc_read_long(conn->conn_handle, conn->map_handle, 0,
                                 report_map_read_cb, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "REPORT_MAP_READ_START_FAILED rc=%d", rc);
        set_state(XBOX_BLE_ERROR, "Report map read failed");
    }
}

static int discover_report_desc_cb(uint16_t conn_handle,
                                   const struct ble_gatt_error *error,
                                   uint16_t chr_val_handle,
                                   const struct ble_gatt_dsc *desc, void *arg)
{
    controller_conn_t *conn = connection_by_handle(conn_handle);
    if (conn == NULL) return 0;
    size_t index = (size_t)(uintptr_t)arg;
    if (index >= conn->report_count) return 0;
    if (error->status == 0 && desc != NULL) {
        const uint16_t uuid = ble_uuid_u16(&desc->uuid.u);
        if (uuid == XBOX_REPORT_REFERENCE_UUID) conn->reports[index].report_ref_handle = desc->handle;
        if (uuid == XBOX_CCCD_UUID) conn->reports[index].cccd_handle = desc->handle;
        ESP_LOGD(TAG, "GATT_DESC char=%u value=%u uuid=0x%04x handle=%u",
                 chr_val_handle, conn->reports[index].value_handle, uuid, desc->handle);
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "DESC_DISCOVERY_FAILED char=%u status=%d",
                 conn->reports[index].value_handle, error->status);
    }
    if (conn->reports[index].report_ref_handle != 0) {
        int rc = ble_gattc_read(conn_handle, conn->reports[index].report_ref_handle,
                                report_ref_read_cb, (void *)(uintptr_t)index);
        if (rc == 0) return 0;
        ESP_LOGW(TAG, "REPORT_REF_READ_START_FAILED report=%u rc=%d",
                 (unsigned)index, rc);
    }
    ++conn->descriptor_index;
    discover_next_report_desc(conn);
    return 0;
}

static int report_ref_read_cb(uint16_t conn_handle,
                              const struct ble_gatt_error *error,
                              struct ble_gatt_attr *attr, void *arg)
{
    controller_conn_t *conn = connection_by_handle(conn_handle);
    if (conn == NULL) return 0;
    size_t index = (size_t)(uintptr_t)arg;
    if (index < conn->report_count && error->status == 0 && attr != NULL &&
        OS_MBUF_PKTLEN(attr->om) >= 2) {
        uint8_t value[2];
        if (os_mbuf_copydata(attr->om, 0, sizeof(value), value) == 0) {
            conn->reports[index].report_id = value[0];
            conn->reports[index].report_type = value[1];
        }
    }
    ++conn->descriptor_index;
    discover_next_report_desc(conn);
    return 0;
}

static int report_map_read_cb(uint16_t conn_handle,
                              const struct ble_gatt_error *error,
                              struct ble_gatt_attr *attr, void *arg)
{
    (void)arg;
    controller_conn_t *conn = connection_by_handle(conn_handle);
    if (conn == NULL) return 0;
    if (error->status == 0 && attr != NULL) {
        const size_t n = OS_MBUF_PKTLEN(attr->om);
        if (attr->offset + n > sizeof(conn->report_map) ||
            os_mbuf_copydata(attr->om, 0, n, &conn->report_map[attr->offset]) != 0) {
            set_state(XBOX_BLE_ERROR, "Report map too large");
            return 0;
        }
        if (attr->offset + n > conn->report_map_size) conn->report_map_size = attr->offset + n;
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGE(TAG, "REPORT_MAP_READ_FAILED status=%d", error->status);
        set_state(XBOX_BLE_ERROR, "Report map read failed");
        return 0;
    }

    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < conn->report_map_size; ++i)
        hash = (hash ^ conn->report_map[i]) * 16777619u;
    ESP_LOGI(TAG, "HID_REPORT_MAP bytes=%u fnv1a=%08" PRIx32,
             (unsigned)conn->report_map_size, hash);
    portENTER_CRITICAL(&s_lock);
    s_snapshot.report_map_length = (uint16_t)conn->report_map_size;
    s_snapshot.report_map_hash = hash;
    portEXIT_CRITICAL(&s_lock);

    bool has_gamepad_input = false;
    for (size_t i = 0; i < conn->report_count; ++i) {
        if (conn->reports[i].report_type == 1u && conn->reports[i].cccd_handle != 0 &&
            xbox_ble_report_map_has_input_id(conn->report_map, conn->report_map_size,
                                             conn->reports[i].report_id)) {
            has_gamepad_input = true;
        }
    }
    if (!has_gamepad_input) {
        set_state(XBOX_BLE_ERROR, "No supported HID input report");
        (void)ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return 0;
    }
    subscribe_input_reports(conn);
    return 0;
}

static int cccd_write_cb(uint16_t conn_handle,
                         const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg)
{
    (void)attr;
    controller_conn_t *conn = connection_by_handle(conn_handle);
    if (conn == NULL) return 0;
    size_t index = (size_t)(uintptr_t)arg;
    if (error->status != 0) {
        ESP_LOGE(TAG, "CCCD_WRITE_FAILED report=%u status=%d",
                 (unsigned)index, error->status);
        set_state(XBOX_BLE_ERROR, "HID subscribe failed");
        return 0;
    }
    for (size_t i = index + 1; i < conn->report_count; ++i) {
        if (conn->reports[i].report_type != 1u || conn->reports[i].cccd_handle == 0) continue;
        const uint8_t enable_notify[2] = {1, 0};
        int rc = ble_gattc_write_flat(conn_handle, conn->reports[i].cccd_handle,
                                      enable_notify, sizeof(enable_notify),
                                      cccd_write_cb, (void *)(uintptr_t)i);
        if (rc != 0) {
            ESP_LOGE(TAG, "CCCD_WRITE_START_FAILED report=%u rc=%d", (unsigned)i, rc);
            set_state(XBOX_BLE_ERROR, "HID subscribe failed");
        }
        return 0;
    }
    const uint16_t mtu = ble_att_mtu(conn_handle);
    portENTER_CRITICAL(&s_lock);
    s_snapshot.connected_mtu = mtu;
    portEXIT_CRITICAL(&s_lock);
    portENTER_CRITICAL(&s_connections_lock);
    conn->hid_ready = true;
    portEXIT_CRITICAL(&s_connections_lock);
    set_state(XBOX_BLE_HID_READY, "Xbox HID ready");
    struct ble_gap_conn_desc conn_desc;
    if (ble_gap_conn_find(conn_handle, &conn_desc) == 0) {
        portENTER_CRITICAL(&s_connections_lock);
        conn->peer_id = conn_desc.peer_id_addr;
        portEXIT_CRITICAL(&s_connections_lock);
        const bool bonded = bonded_identity_match(&conn_desc.peer_id_addr);
        struct ble_store_key_sec bond_key = {0};
        struct ble_store_value_sec bond_value = {0};
        bond_key.peer_addr = conn_desc.peer_id_addr;
        const int bond_rc = ble_store_read_peer_sec(&bond_key, &bond_value);
        ESP_LOGI(TAG, "HID_READY identity_type=%u encrypted=%u bonded=%u ltk_present=%u",
                 conn_desc.peer_id_addr.type, conn_desc.sec_state.encrypted,
                 bonded, bond_rc == 0 && bond_value.ltk_present && bonded);
        remember_connected_controller(conn);
        note_reconnect_success(&conn_desc.peer_id_addr);
        s_preferred_peer_valid = false;
        refresh_connection_inputs();
        controller_route_t connections[2];
        copy_connection_routes(connections);
        ESP_LOGI(TAG, "GBA_BLE_CONNECTED player=%u",
                 effective_player_slot(connections, (size_t)(conn - s_connections)));
        ESP_LOGI(TAG, "GBA_BLE_ACTIVE_CONNECTIONS count=%u", (unsigned)active_connection_count());
        s_nimble_bond_count = bonded_peer_count();
        s_auto_reconnect_enabled = true;
        s_auto_reconnect_pending = false;
        ESP_LOGI(TAG, "AUTO_RECONNECT_RESULT stage=hid_ready result=ok bond_present=%u",
                 bonded);
    }
    if (s_repair_pairing_expected) {
        ESP_LOGI(TAG, "REPAIR_SUCCESS stage=hid_ready bond_saved_by_nimble=%u",
                 bonded_identity_match(&conn->peer_id));
        s_repair_pairing_expected = false;
        s_preferred_peer_valid = false;
    }
    s_auto_connect_attempted = false;
    if (s_enabled && !s_user_disconnect && active_connection_count() < 2u)
        start_scan();
    return 0;
}

static void subscribe_input_reports(controller_conn_t *conn)
{
    if (conn == NULL) return;
    for (size_t i = 0; i < conn->report_count; ++i) {
        if (conn->reports[i].report_type != 1u || conn->reports[i].cccd_handle == 0 ||
            !xbox_ble_report_map_has_input_id(conn->report_map, conn->report_map_size,
                                              conn->reports[i].report_id)) continue;
        const uint8_t enable_notify[2] = {1, 0};
        int rc = ble_gattc_write_flat(conn->conn_handle, conn->reports[i].cccd_handle,
                                      enable_notify, sizeof(enable_notify),
                                      cccd_write_cb, (void *)(uintptr_t)i);
        if (rc != 0) {
            ESP_LOGE(TAG, "CCCD_WRITE_START_FAILED report=%u rc=%d", (unsigned)i, rc);
            set_state(XBOX_BLE_ERROR, "HID subscribe failed");
        }
        return;
    }
    set_state(XBOX_BLE_ERROR, "No notifiable HID input report");
}

static void startup_task(void *arg)
{
    (void)arg;
    set_state(XBOX_BLE_STARTING, "Starting BLE host");
    esp_err_t nvs = nvs_flash_init();
    if (nvs != ESP_OK && nvs != ESP_ERR_NVS_NO_FREE_PAGES &&
        nvs != ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "NVS_INIT_FAILED err=%s (not erasing NVS)", esp_err_to_name(nvs));
        set_state(XBOX_BLE_UNAVAILABLE, "NVS unavailable");
        vTaskDelete(NULL);
        return;
    }
    if (nvs != ESP_OK) {
        ESP_LOGE(TAG, "NVS unavailable err=%s; preserving existing NVS; BLE disabled",
                 esp_err_to_name(nvs));
        set_state(XBOX_BLE_UNAVAILABLE, "NVS needs repair");
        vTaskDelete(NULL);
        return;
    }
    gamepad_registry_init();
    ESP_LOGI(TAG, "KNOWN_CONTROLLER_REGISTRY version=1 count=%u capacity=%u",
             (unsigned)gamepad_registry_count(), GAMEPAD_REGISTRY_CAPACITY);
    ESP_LOGI(TAG, "SAVED_LIST_COUNT count=%u source=gamepad_registry",
             (unsigned)gamepad_registry_count());

    int rc = esp_hosted_connect_to_slave();
    if (rc != 0) {
        ESP_LOGE(TAG, "ESP_HOSTED_C6_CONNECT_FAILED rc=%d", rc);
        set_state(XBOX_BLE_UNAVAILABLE, "C6 Hosted link unavailable");
        vTaskDelete(NULL);
        return;
    }
    esp_hosted_coprocessor_fwver_t fwver = {0};
    esp_err_t fwver_err = esp_hosted_get_coprocessor_fwversion(&fwver);
    bool hosted_bt_controller_managed_by_cp = false;
    if (fwver_err == ESP_OK) {
        ESP_LOGI(TAG, "C6_HOSTED_FW=%" PRIu32 ".%" PRIu32 ".%" PRIu32,
                 fwver.major1, fwver.minor1, fwver.patch1);
        /* Factory C6 firmware may predate the Hosted controller-control RPCs.
         * Such firmware reports 0.0.0 and brings up its BT controller itself. */
        hosted_bt_controller_managed_by_cp =
            fwver.major1 == 0 && fwver.minor1 == 0 && fwver.patch1 == 0;
    } else {
        ESP_LOGW(TAG, "C6 firmware-version RPC unavailable (%s); trying legacy "
                 "preinitialized Hosted BLE controller",
                 esp_err_to_name(fwver_err));
    }
    if (!hosted_bt_controller_managed_by_cp) {
        esp_err_t err = esp_hosted_bt_controller_init();
        if (err == ESP_OK) err = esp_hosted_bt_controller_enable();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Hosted controller-control RPC failed (%s); trying legacy "
                     "preinitialized controller",
                     esp_err_to_name(err));
        }
    }
    /* NimBLE logs every GAP discovery at info level, including the periodic
       rescans during play; keep its warnings and errors. */
    esp_log_level_set("NimBLE", ESP_LOG_WARN);
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NIMBLE_INIT_FAILED err=%s", esp_err_to_name(err));
        set_state(XBOX_BLE_UNAVAILABLE, "NimBLE init failed");
        vTaskDelete(NULL);
        return;
    }

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist |= BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist |= BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();
    {
        ble_addr_t bonded_peers[CONFIG_BT_NIMBLE_MAX_BONDS];
        int bonded_count = 0;
        const int bond_rc = ble_store_util_bonded_peers(
            bonded_peers, &bonded_count, CONFIG_BT_NIMBLE_MAX_BONDS);
        s_nimble_bond_count = bond_rc == 0 ? bonded_count : -1;
        s_auto_reconnect_enabled = gamepad_registry_count() > 0 || bonded_count > 0;
#if GAMEPAD_BLE_DIAGNOSTICS
        ESP_LOGI(TAG, "BOND_STORE_INVENTORY present_count=%d lookup_rc=%d "
                      "nvs_persistence=%u capacity=%u",
                 bonded_count, bond_rc,
#ifdef CONFIG_BT_NIMBLE_NVS_PERSIST
                 1u,
#else
                 0u,
#endif
                 (unsigned)CONFIG_BT_NIMBLE_MAX_BONDS);
        ESP_LOGI(TAG, "BOND_STORE_COUNT count=%d lookup_rc=%d", bonded_count, bond_rc);
#else
        ESP_LOGI(TAG, "BOND_STORE_COUNT count=%d lookup_rc=%d", bonded_count, bond_rc);
#endif
    }
    s_host_ready = false;
    nimble_port_freertos_init(nimble_host_task);
    if (!s_nimble_task_create_ok) {
        s_host_ready = false;
        set_state(XBOX_BLE_UNAVAILABLE, "NimBLE host task creation failed");
        vTaskDelete(NULL);
        return;
    }
    vTaskDelete(NULL);
}

void xbox_ble_host_start(void)
{
    game_input_init();
    memset(&s_snapshot, 0, sizeof(s_snapshot));
    memset(s_connections, 0, sizeof(s_connections));
    if (xTaskCreate(startup_task, "xbox_ble_start", 6144, NULL, 5, NULL) != pdPASS) {
        set_state(XBOX_BLE_UNAVAILABLE, "BLE task allocation failed");
    }
}

void xbox_ble_host_set_enabled(bool enabled)
{
    s_enabled = enabled;
    if (!enabled) {
        xbox_ble_host_stop_scan();
        xbox_ble_host_disconnect();
        game_input_clear_player(1u);
        game_input_clear_player(2u);
        if (s_host_ready) set_state(XBOX_BLE_DISABLED, "Bluetooth off");
    } else if (s_host_ready) {
        s_user_disconnect = false;
        s_preferred_peer_valid = false;
        s_auto_reconnect_enabled = gamepad_registry_count() != 0 ||
                                   s_nimble_bond_count > 0;
        set_state(XBOX_BLE_IDLE, "Bluetooth ready");
        ESP_LOGI(TAG, "AUTO_RECONNECT_START phase=enabled registry_count=%u bond_count=%d",
                 (unsigned)gamepad_registry_count(), s_nimble_bond_count);
        start_scan();
    }
}
