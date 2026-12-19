/* External I2S amplifiers (MAX98357A class) for Game OS and the emulators.
 * The XiaoZhi service menu selects them: NVS "audio" ext_amp and ext_amp_stereo.
 * Pins, gain curve and volume limit are those of the main firmware
 * (BoxAudioCodec). The ES8311 keeps running and paces the stream; only its
 * speaker amplifier is switched off. Include once, in waveshare_game_hw.c. */
#pragma once

#include <stdint.h>
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "nvs.h"

#define GAME_EXT_AMP_BCLK GPIO_NUM_46
#define GAME_EXT_AMP_WS GPIO_NUM_47
#define GAME_EXT_AMP_DOUT GPIO_NUM_48
#define GAME_EXT_AMP_SD_MODE GPIO_NUM_52
#define GAME_EXT_AMP_CHUNK 256

static i2s_chan_handle_t s_ext_amp_tx;
static int s_ext_amp_stereo;
static int32_t s_ext_amp_limit = 100;
static int32_t s_ext_amp_gain;

/* Call after the codec is open (opening it switches the built-in amplifier on). */
static void game_ext_amp_init(uint32_t rate, gpio_num_t speaker_pa)
{
    gpio_set_direction(GAME_EXT_AMP_SD_MODE, GPIO_MODE_OUTPUT);
    gpio_set_level(GAME_EXT_AMP_SD_MODE, 0);

    int32_t enabled = 0, stereo = 0, limit = 100;
    nvs_handle_t nvs;
    if (nvs_open("audio", NVS_READONLY, &nvs) == ESP_OK) {
        (void)nvs_get_i32(nvs, "ext_amp", &enabled);
        (void)nvs_get_i32(nvs, "ext_amp_stereo", &stereo);
        (void)nvs_get_i32(nvs, "vol_limit_pct", &limit);
        nvs_close(nvs);
    }
    if (!enabled) return;
    s_ext_amp_stereo = stereo != 0;
    s_ext_amp_limit = limit > 0 && limit < 100 ? limit : 100;

    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    channel.auto_clear_after_cb = true; /* silence when the game stops sending */
    channel.dma_desc_num = 8;
    channel.dma_frame_num = GAME_EXT_AMP_CHUNK;
    const i2s_std_config_t standard = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED, .bclk = GAME_EXT_AMP_BCLK,
            .ws = GAME_EXT_AMP_WS, .dout = GAME_EXT_AMP_DOUT,
            .din = I2S_GPIO_UNUSED,
        },
    };
    esp_err_t err = i2s_new_channel(&channel, &s_ext_amp_tx, NULL);
    if (err == ESP_OK) err = i2s_channel_init_std_mode(s_ext_amp_tx, &standard);
    if (err == ESP_OK) err = i2s_channel_enable(s_ext_amp_tx);
    if (err != ESP_OK) { /* the built-in speaker stays in use */
        ESP_LOGE("ext_amp", "start failed: %s", esp_err_to_name(err));
        if (s_ext_amp_tx != NULL) (void)i2s_del_channel(s_ext_amp_tx);
        s_ext_amp_tx = NULL;
        return;
    }
    gpio_set_level(speaker_pa, 0);
    gpio_set_level(GAME_EXT_AMP_SD_MODE, 1);
    ESP_LOGI("ext_amp", "External amplifier on, %s, %u Hz",
             s_ext_amp_stereo ? "stereo" : "mono", (unsigned)rate);
}

/* The codec calls that open the device switch its amplifier on again. */
static __attribute__((unused)) void game_ext_amp_set_rate(uint32_t rate, gpio_num_t speaker_pa)
{
    if (s_ext_amp_tx == NULL) return;
    const i2s_std_clk_config_t clock = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    (void)i2s_channel_disable(s_ext_amp_tx);
    (void)i2s_channel_reconfig_std_clock(s_ext_amp_tx, &clock);
    (void)i2s_channel_enable(s_ext_amp_tx);
    gpio_set_level(speaker_pa, 0);
}

/* lr: interleaved stereo. Call before the codec write of the same samples. */
static void game_ext_amp_write(const int16_t *lr, int frames, int volume)
{
    if (s_ext_amp_tx == NULL) return;
    static const int32_t curve[][2] = {
        {0, 0}, {5, 146}, {10, 413}, {20, 1163}, {30, 2320},
        {40, 4125}, {50, 6538}, {60, 10362}, {80, 16423}, {100, 26214}};
    volume = (volume * s_ext_amp_limit + 50) / 100;
    int32_t target = curve[9][1];
    for (int i = 1; i < 10; ++i) {
        if (volume <= curve[i][0]) {
            target = curve[i - 1][1] + (curve[i][1] - curve[i - 1][1]) *
                     (volume - curve[i - 1][0]) / (curve[i][0] - curve[i - 1][0]);
            break;
        }
    }
    static int16_t out[GAME_EXT_AMP_CHUNK * 2];
    while (frames > 0) {
        const int count = frames < GAME_EXT_AMP_CHUNK ? frames : GAME_EXT_AMP_CHUNK;
        for (int i = 0; i < count; ++i) {
            /* Slew the gain: a volume step or the start never clicks. */
            const int32_t step = target - s_ext_amp_gain;
            s_ext_amp_gain += step > 64 ? 64 : (step < -64 ? -64 : step);
            int32_t left = lr[2 * i], right = lr[2 * i + 1];
            if (!s_ext_amp_stereo) left = right = (left + right) / 2;
            out[2 * i] = (int16_t)((left * s_ext_amp_gain) >> 15);
            out[2 * i + 1] = (int16_t)((right * s_ext_amp_gain) >> 15);
        }
        size_t written = 0;
        if (i2s_channel_write(s_ext_amp_tx, out, (size_t)count * 2 * sizeof(int16_t),
                              &written, 200) != ESP_OK) /* timeout in ms */
            break;
        lr += count * 2;
        frames -= count;
    }
}
