#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GAMEPAD_REGISTRY_CAPACITY 4u
#define GAMEPAD_REGISTRY_NAME_CAPACITY 40u

typedef struct {
    uint8_t address[6];
    uint8_t address_type;
    uint8_t player_slot;
    uint8_t kind;
    char name[GAMEPAD_REGISTRY_NAME_CAPACITY];
} gamepad_registry_entry_t;

/* Shared P4 NVS registry. Bond keys themselves remain owned by NimBLE. */
void gamepad_registry_init(void);
size_t gamepad_registry_count(void);
bool gamepad_registry_get(size_t index, gamepad_registry_entry_t *entry);
bool gamepad_registry_upsert(const gamepad_registry_entry_t *entry);
bool gamepad_registry_remove(const uint8_t address[6], uint8_t address_type);
bool gamepad_registry_assign_player(size_t index, uint8_t player_slot);
void gamepad_registry_clear(void);
