#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "game_input.h"

#define XBOX_BLE_DEVICE_CAPACITY 8
#define XBOX_BLE_NAME_CAPACITY 40
#define XBOX_BLE_KNOWN_CAPACITY 4
#define XBOX_BLE_ALL_DEVICE_CAPACITY 16

typedef enum {
    XBOX_BLE_DEVICE_OTHER,
    XBOX_BLE_DEVICE_GAMEPAD_CANDIDATE,
    XBOX_BLE_DEVICE_KNOWN_GAMEPAD,
} xbox_ble_device_class_t;

typedef enum {
    XBOX_BLE_DISABLED,
    XBOX_BLE_STARTING,
    XBOX_BLE_UNAVAILABLE,
    XBOX_BLE_IDLE,
    XBOX_BLE_SCANNING,
    XBOX_BLE_CONNECTING,
    XBOX_BLE_BLE_CONNECTED,
    XBOX_BLE_HID_READY,
    XBOX_BLE_ERROR,
} xbox_ble_state_t;

typedef struct {
    char name[XBOX_BLE_NAME_CAPACITY];
    char address[18];
    int8_t rssi;
    uint8_t address_type;
    xbox_ble_device_class_t classification;
    bool has_hid_service;
    bool has_gamepad_appearance;
    bool has_controller_name;
    /* True only when this resolved identity uniquely matches a NimBLE bond. */
    bool repair_available;
} xbox_ble_device_t;

typedef struct {
    xbox_ble_device_t device;
    uint8_t player_slot; /* 1 or 2 */
    bool connected;
    game_input_state_t input;
} xbox_ble_known_device_t;

typedef enum {
    XBOX_BLE_RECOVERY_NONE,              /* nothing wrong */
    XBOX_BLE_RECOVERY_SILENT,            /* a saved controller does not reconnect: its stale key was removed, pairing again without the user */
    XBOX_BLE_RECOVERY_NEEDS_USER,        /* that did not help: the user has to put the controller into pairing mode (a message) */
    XBOX_BLE_RECOVERY_WAITING_PAIRING,   /* the user confirmed: scanning in the background for the controller in pairing mode */
} xbox_ble_recovery_t;

typedef struct {
    xbox_ble_state_t state;
    char status[40];
    size_t device_count;
    xbox_ble_device_t devices[XBOX_BLE_DEVICE_CAPACITY];
    size_t all_device_count;
    xbox_ble_device_t all_devices[XBOX_BLE_ALL_DEVICE_CAPACITY];
    uint32_t report_count;
    uint16_t report_map_length;
    uint32_t report_map_hash;
    uint16_t connected_mtu;
    size_t known_count;
    xbox_ble_known_device_t known[XBOX_BLE_KNOWN_CAPACITY];
    size_t active_connection_count;
    game_input_state_t players[2];
    char player_names[2][XBOX_BLE_NAME_CAPACITY];
    xbox_ble_recovery_t recovery;
    char recovery_name[XBOX_BLE_NAME_CAPACITY];
} xbox_ble_snapshot_t;

void xbox_ble_host_start(void);
void xbox_ble_host_set_enabled(bool enabled);
void xbox_ble_host_scan(void);
void xbox_ble_host_stop_scan(void);
void xbox_ble_host_connect(size_t device_index);
void xbox_ble_host_connect_known(size_t known_index);
void xbox_ble_host_disconnect(void);
void xbox_ble_host_disconnect_known(size_t known_index);
esp_err_t xbox_ble_host_forget_known(size_t index);
esp_err_t xbox_ble_host_repair_known(size_t index,
                                     const xbox_ble_known_device_t *selected);
esp_err_t xbox_ble_host_repair_discovered(size_t index,
                                          const xbox_ble_device_t *selected);
void xbox_ble_host_assign_player(size_t index, uint8_t player_slot);
void xbox_ble_host_snapshot(xbox_ble_snapshot_t *snapshot);
const char *xbox_ble_state_name(xbox_ble_state_t state);
/* The state of the recovery of a saved controller that does not reconnect (cheap, for the UI loop). When it is
 * XBOX_BLE_RECOVERY_NEEDS_USER the UI shows a message and calls xbox_ble_host_recovery_ack() on OK. */
xbox_ble_recovery_t xbox_ble_host_recovery_state(char *name, size_t name_size);
void xbox_ble_host_recovery_ack(void);

