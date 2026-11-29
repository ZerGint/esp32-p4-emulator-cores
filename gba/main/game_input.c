#include "game_input.h"
#include "papp_services.h"

#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"

static portMUX_TYPE s_input_mux = portMUX_INITIALIZER_UNLOCKED;
static game_input_state_t s_players[2];
static bool s_guide_event_latched;

void game_input_init(void)
{
    portENTER_CRITICAL(&s_input_mux);
    s_players[0] = (game_input_state_t){0};
    s_players[1] = (game_input_state_t){0};
    s_guide_event_latched = false;
    portEXIT_CRITICAL(&s_input_mux);
}

void game_input_set_gamepad(uint32_t buttons)
{
    portENTER_CRITICAL(&s_input_mux);
    if ((buttons & PAPP_BUTTON_GUIDE) != 0 &&
        (s_players[0].buttons & PAPP_BUTTON_GUIDE) == 0) {
        s_guide_event_latched = true;
    }
    s_players[0].buttons = buttons;
    s_players[0].connected = true;
    portEXIT_CRITICAL(&s_input_mux);
}

uint32_t game_input_gamepad_buttons(void)
{
    portENTER_CRITICAL(&s_input_mux);
    /* Player 2 stays connected as standby and only controls GBA after promotion. */
    const uint32_t buttons = s_players[0].buttons;
    portEXIT_CRITICAL(&s_input_mux);
    return buttons;
}

void game_input_set_player_state(uint8_t player, const game_input_state_t *state)
{
    if (player < 1u || player > 2u || state == NULL) return;
    portENTER_CRITICAL(&s_input_mux);
    const size_t index = (size_t)(player - 1u);
    if (player == 1u && (state->buttons & PAPP_BUTTON_GUIDE) != 0 &&
        (s_players[index].buttons & PAPP_BUTTON_GUIDE) == 0)
        s_guide_event_latched = true;
    s_players[index] = *state;
    portEXIT_CRITICAL(&s_input_mux);
}

void game_input_get_player_state(uint8_t player, game_input_state_t *state)
{
    if (state == NULL) return;
    if (player < 1u || player > 2u) {
        *state = (game_input_state_t){0};
        return;
    }
    portENTER_CRITICAL(&s_input_mux);
    *state = s_players[player - 1u];
    portEXIT_CRITICAL(&s_input_mux);
}

void game_input_set_players(const game_input_state_t states[2])
{
    if (states == NULL) return;
    portENTER_CRITICAL(&s_input_mux);
    if ((states[0].buttons & PAPP_BUTTON_GUIDE) != 0 &&
        (s_players[0].buttons & PAPP_BUTTON_GUIDE) == 0)
        s_guide_event_latched = true;
    s_players[0] = states[0];
    s_players[1] = states[1];
    portEXIT_CRITICAL(&s_input_mux);
}

void game_input_clear_player(uint8_t player)
{
    if (player < 1u || player > 2u) return;
    portENTER_CRITICAL(&s_input_mux);
    s_players[player - 1u] = (game_input_state_t){0};
    portEXIT_CRITICAL(&s_input_mux);
}

bool game_input_take_guide_event(void)
{
    portENTER_CRITICAL(&s_input_mux);
    const bool pressed = s_guide_event_latched;
    s_guide_event_latched = false;
    portEXIT_CRITICAL(&s_input_mux);
    return pressed;
}
