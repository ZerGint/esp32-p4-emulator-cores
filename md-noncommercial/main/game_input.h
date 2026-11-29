#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t buttons;
    uint16_t left_x, left_y;
    uint16_t right_x, right_y;
    uint16_t left_trigger, right_trigger;
    bool connected;
} game_input_state_t;

void game_input_init(void);
void game_input_set_gamepad(uint32_t buttons);
uint32_t game_input_gamepad_buttons(void);
void game_input_set_player_state(uint8_t player, const game_input_state_t *state);
void game_input_set_players(const game_input_state_t states[2]);
void game_input_get_player_state(uint8_t player, game_input_state_t *state);
void game_input_clear_player(uint8_t player);
bool game_input_take_guide_event(void);

