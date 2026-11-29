#include "odroid_input.h"
#include "odroid_audio.h"
#include "odroid_settings.h"
#include "odroid_sdcard.h"
#include "waveshare_game_hw.h"
#include "game_input.h"
#include "odroid_compat.h"
#include "esp_log.h"
#include "nvs.h"
#include <stdlib.h>
#include <string.h>

bool odroid_input_xy_menu_disable;
bool odroid_input_touch_buttons_disable;
volatile int odroid_paddle_adc_raw = -1;
static const char *s_rom_path;
static int s_volume;
static bool s_volume_touch;
static volatile bool s_exit_requested;
static int16_t s_mono_pcm[768];

void odroid_compat_init(const char *rom_path)
{
    s_rom_path = rom_path;
    nvs_handle_t nvs;
    int32_t percent = 70;
    if (nvs_open("audio", NVS_READONLY, &nvs) == ESP_OK) {
        (void)nvs_get_i32(nvs, "output_volume", &percent);
        nvs_close(nvs);
    }
    s_volume = (percent * 4 + 50) / 100;
}

void odroid_input_gamepad_read(odroid_gamepad_state *state)
{
    if (!state) return;
    memset(state, 0, sizeof(*state));
    uint32_t buttons = 0;
    (void)waveshare_game_hw_native_input_read(&buttons);
    state->values[ODROID_INPUT_UP] = !!(buttons & PAPP_BUTTON_UP);
    state->values[ODROID_INPUT_RIGHT] = !!(buttons & PAPP_BUTTON_RIGHT);
    state->values[ODROID_INPUT_DOWN] = !!(buttons & PAPP_BUTTON_DOWN);
    state->values[ODROID_INPUT_LEFT] = !!(buttons & PAPP_BUTTON_LEFT);
    state->values[ODROID_INPUT_SELECT] = !!(buttons & PAPP_BUTTON_SELECT);
    state->values[ODROID_INPUT_START] = !!(buttons & PAPP_BUTTON_START);
    state->values[ODROID_INPUT_A] = !!(buttons & PAPP_BUTTON_A);
    state->values[ODROID_INPUT_B] = !!(buttons & PAPP_BUTTON_B);
    state->values[ODROID_INPUT_X] = !!(buttons & PAPP_BUTTON_X);
    state->values[ODROID_INPUT_Y] = !!(buttons & PAPP_BUTTON_Y);
    state->values[ODROID_INPUT_L] = !!(buttons & PAPP_BUTTON_LB);
    state->values[ODROID_INPUT_R] = !!(buttons & PAPP_BUTTON_RB);
    state->values[ODROID_INPUT_MENU] = !!(buttons & PAPP_BUTTON_EXIT);
    state->values[ODROID_INPUT_VOLUME] = s_volume_touch;
}

void odroid_audio_init(int rate) { (void)rate; (void)waveshare_game_hw_native_audio_start(); }
void odroid_audio_terminate(void) { waveshare_game_hw_audio_stop(); }
void odroid_audio_submit(short *pcm, int frames)
{
    if (!pcm || frames <= 0) return;
    for (int offset = 0; offset < frames; ) {
        int count = frames - offset;
        if (count > (int)(sizeof(s_mono_pcm) / sizeof(s_mono_pcm[0])))
            count = sizeof(s_mono_pcm) / sizeof(s_mono_pcm[0]);
        for (int i = 0; i < count; ++i)
            s_mono_pcm[i] = (int16_t)(((int32_t)pcm[(offset + i) * 2] +
                                        pcm[(offset + i) * 2 + 1]) / 2);
        (void)waveshare_game_hw_native_audio_submit(s_mono_pcm, count, 32000);
        offset += count;
    }
}
void odroid_audio_submit_zero(void) { }
int odroid_audio_sample_rate_get(void) { return 32000; }
void odroid_audio_volume_set(int level)
{
    if (level < 0) level = 0;
    if (level > 4) level = 4;
    s_volume = level;
    nvs_handle_t nvs;
    if (nvs_open("audio", NVS_READWRITE, &nvs) == ESP_OK) {
        (void)nvs_set_i32(nvs, "output_volume", level * 25);
        (void)nvs_commit(nvs);
        nvs_close(nvs);
    }
}
odroid_volume_level odroid_audio_volume_get(void) { return (odroid_volume_level)s_volume; }
void odroid_audio_volume_change(void) { odroid_audio_volume_set((s_volume + 1) % 5); }
int32_t odroid_settings_Volume_get(void) { return s_volume; }
void odroid_settings_Volume_set(int32_t level) { odroid_audio_volume_set(level); }
char *odroid_settings_RomFilePath_get(void) { return s_rom_path ? strdup(s_rom_path) : NULL; }
ODROID_START_ACTION odroid_settings_StartAction_get(void) { return ODROID_START_ACTION_NORMAL; }
void odroid_settings_StartAction_set(ODROID_START_ACTION value) { (void)value; }
char *odroid_util_GetFileNameWithoutExtension(const char *path)
{
    if (!path) return NULL;
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    char *copy = strdup(name);
    if (!copy) return NULL;
    char *dot = strrchr(copy, '.');
    if (dot) *dot = '\0';
    return copy;
}
esp_err_t odroid_sdcard_open(const char *base) { (void)base; return waveshare_game_hw_sd_ready() ? ESP_OK : ESP_FAIL; }
esp_err_t odroid_sdcard_close(void) { return ESP_OK; }
void odroid_system_init(void) { }
void odroid_system_application_set(int slot) { (void)slot; }
void *odroid_system_get_i2c_bus(void) { return NULL; }
void odroid_system_sleep(void) { }
void odroid_system_led_set(int value) { (void)value; }
void odroid_input_gamepad_init(void) { }
void odroid_input_battery_level_init(void) { }
void odroid_input_battery_level_read(odroid_battery_state *state) { if (state) *state = (odroid_battery_state){4200,100,false}; }
void odroid_input_battery_monitor_enabled_set(bool enabled) { (void)enabled; }
odroid_gamepad_state odroid_input_read_raw(void) { odroid_gamepad_state s; odroid_input_gamepad_read(&s); return s; }
bool odroid_input_gpio_pad_detected(void) { return false; }
bool odroid_input_usb_gamepad_connected(void) { return false; }
void odroid_compat_set_volume_touch(bool active) { s_volume_touch = active; }
void odroid_compat_request_exit(void) { s_exit_requested = true; }
bool odroid_compat_exit_requested(void) { return s_exit_requested; }
