/* Bluetooth headphones for Game OS and the emulators (the ESP32 board of the main firmware, bt_audio_esp32).
 *
 * The main firmware connects the headphones. When the device restarts into a game, the board keeps them for a few
 * seconds; a program that raises the UART line in that time finds them still connected and only has to send sound.
 * Nothing is touched (no pin, no UART, no I2S, no memory) unless the main firmware has seen the board ("bt" present)
 * and the headphones were in use when it restarted ("bt" head_on).
 *
 * The board clocks the I2S (this side is the slave) at the rate of the Bluetooth stream; the game produces sound at
 * the pace of the codec. The stream is resampled, and the ratio follows the fill of a small buffer, so the two clocks
 * never run apart. The ES8311 keeps running and paces the game; its speaker amplifier is switched off.
 *
 * Include once, in waveshare_game_hw.c, after game_ext_amp.h:
 *   game_bt_audio_begin()                early at start, after the shared volume is read (the board waits about
 *                                        ten seconds); 0: use s_game_bt_speaker_volume if it is not -1
 *   game_bt_audio_init(rate, pa)         after the codec is open
 *   game_bt_audio_write(lr, frames, vol) before the codec write of the same samples */
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

/* the wiring of the main firmware (bt_module.cc) */
#define GAME_BT_UART UART_NUM_1
#define GAME_BT_UART_TX GPIO_NUM_3
#define GAME_BT_UART_RX GPIO_NUM_4
#define GAME_BT_BAUD 460800
#define GAME_BT_BCLK GPIO_NUM_49
#define GAME_BT_WS GPIO_NUM_50
#define GAME_BT_DOUT GPIO_NUM_32

#define GAME_BT_RING_FRAMES 8192u /* a power of two; 186 ms at 44.1 kHz */
#define GAME_BT_TARGET_MS 45u     /* what the buffer holds on average */
#define GAME_BT_CHUNK 256

static int s_game_bt_link;           /* the UART is up and headphones were connected at the start */
static int s_game_bt_speaker_volume = -1; /* not -1: the headphones are gone, the speaker plays at its own volume */
static volatile int s_game_bt_on;    /* sound goes to the headphones */
static i2s_chan_handle_t s_game_bt_tx;
static TaskHandle_t s_game_bt_task;
static gpio_num_t s_game_bt_pa = GPIO_NUM_NC;
static uint32_t s_game_bt_out_rate = 44100;
static uint32_t s_game_bt_in_rate;
static int16_t *s_game_bt_ring;      /* stereo frames; written by the audio worker, read by the task */
static volatile uint32_t s_game_bt_head, s_game_bt_tail;
static uint32_t s_game_bt_phase;     /* 16.16 position between two input frames */
static int32_t s_game_bt_fill_avg;
static int32_t s_game_bt_gain;
static int16_t s_game_bt_last[2];

static void game_bt_send(const char *line)
{
    (void)uart_write_bytes(GAME_BT_UART, line, strlen(line));
    (void)uart_write_bytes(GAME_BT_UART, "\n", 1);
}

/* Reads what has arrived and returns 1 when a whole line is in `line`. */
static int game_bt_read_line(char *line, size_t size, size_t *length, TickType_t wait)
{
    uint8_t byte;
    while (uart_read_bytes(GAME_BT_UART, &byte, 1, wait) == 1) {
        if (byte == '\n') {
            line[*length] = '\0';
            *length = 0;
            if (line[0] != '\0') return 1;
        } else if (byte != '\r') {
            if (*length < size - 1) line[(*length)++] = (char)byte;
            else *length = 0;
        }
    }
    return 0;
}

/* Returns 1 when headphones are connected and waiting for sound. */
static int game_bt_audio_begin(void)
{
    int32_t present = 0, head_on = 0, speaker_volume = -1;
    nvs_handle_t nvs;
    if (nvs_open("bt", NVS_READONLY, &nvs) != ESP_OK) return 0;
    (void)nvs_get_i32(nvs, "present", &present);
    (void)nvs_get_i32(nvs, "head_on", &head_on);
    (void)nvs_get_i32(nvs, "spk_vol", &speaker_volume);
    nvs_close(nvs);
    if (!present || !head_on) return 0;

    const uart_config_t config = {
        .baud_rate = GAME_BT_BAUD, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT,
    };
    /* The board unmutes as soon as the UART line is high, and the I2S starts later: until then its data input
     * must read silence, not a floating pin. */
    gpio_reset_pin(GAME_BT_DOUT);
    gpio_set_level(GAME_BT_DOUT, 0);
    gpio_set_direction(GAME_BT_DOUT, GPIO_MODE_OUTPUT);
    if (uart_driver_install(GAME_BT_UART, 512, 0, 0, NULL, 0) != ESP_OK) {
        gpio_reset_pin(GAME_BT_DOUT);
        return 0;
    }
    if (uart_param_config(GAME_BT_UART, &config) != ESP_OK ||
        uart_set_pin(GAME_BT_UART, GAME_BT_UART_TX, GAME_BT_UART_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) {
        (void)uart_driver_delete(GAME_BT_UART);
        gpio_reset_pin(GAME_BT_DOUT);
        return 0;
    }
    gpio_set_pull_mode(GAME_BT_UART_RX, GPIO_PULLUP_ONLY);

    /* The line is high now: the board knows the device is back. Ask it who is connected. */
    char line[128];
    size_t length = 0;
    int connected = 0, answered = 0;
    for (int attempt = 0; attempt < 3 && !answered; ++attempt) {
        vTaskDelay(pdMS_TO_TICKS(40)); /* the board samples the line every 2 ms and unmutes */
        (void)uart_flush_input(GAME_BT_UART);
        game_bt_send("PEER");
        const int64_t until = esp_timer_get_time() + 250000;
        while (!answered && esp_timer_get_time() < until) {
            if (!game_bt_read_line(line, sizeof(line), &length, pdMS_TO_TICKS(20))) continue;
            if (strncmp(line, "PEER", 4) == 0) {
                answered = 1;
                connected = strlen(line) >= 22 && line[7] == ':'; /* "PEER aa:bb:..." and not "PEER NONE" */
            } else if (strncmp(line, "ERR", 3) == 0) {
                answered = 1; /* a board with older firmware: it has let the headphones go already */
            }
        }
    }
    if (connected) {
        game_bt_send("INFO"); /* "INFO <version> <mac> <mode> <I2S rate>" */
        const int64_t until = esp_timer_get_time() + 250000;
        while (esp_timer_get_time() < until) {
            int rate = 0;
            if (!game_bt_read_line(line, sizeof(line), &length, pdMS_TO_TICKS(20))) continue;
            if (sscanf(line, "INFO %*s %*s %*s %d", &rate) == 1) {
                if (rate >= 8000 && rate <= 48000) s_game_bt_out_rate = (uint32_t)rate;
                break;
            }
        }
    }
    if (!connected) {
        (void)uart_driver_delete(GAME_BT_UART);
        gpio_reset_pin(GAME_BT_UART_TX);
        gpio_reset_pin(GAME_BT_UART_RX);
        gpio_reset_pin(GAME_BT_DOUT);
        /* the shared volume is the one of the headphones: the main firmware swaps it back at its next start */
        if (speaker_volume >= 0 && speaker_volume <= 100) s_game_bt_speaker_volume = speaker_volume;
        ESP_LOGI("game_bt", "No headphones connected%s", answered ? "" : " (the Bluetooth board did not answer)");
        return 0;
    }
    s_game_bt_link = 1;
    ESP_LOGI("game_bt", "Headphones stayed connected, stream %u Hz", (unsigned)s_game_bt_out_rate);
    return 1;
}

static void game_bt_speaker(int headphones)
{
    s_game_bt_on = headphones;
    if (s_game_bt_pa != GPIO_NUM_NC) gpio_set_level(s_game_bt_pa, headphones ? 0 : 1);
#ifdef GAME_EXT_AMP_SD_MODE
    if (s_ext_amp_tx != NULL) {
        gpio_set_level(GAME_EXT_AMP_SD_MODE, headphones ? 0 : 1);
        if (!headphones && s_game_bt_pa != GPIO_NUM_NC) gpio_set_level(s_game_bt_pa, 0);
    }
#endif
}

static void game_bt_task(void *arg)
{
    (void)arg;
    static int16_t chunk[GAME_BT_CHUNK * 2];
    char line[128];
    size_t length = 0;
    int primed = 0;
    int64_t empty_since = 0, last_link = 0;
    const uint32_t target = s_game_bt_out_rate * GAME_BT_TARGET_MS / 1000u;
    for (;;) {
        const int64_t now = esp_timer_get_time();
        if (now - last_link >= 200000) { /* the headphones may be switched off or come back while a game runs */
            last_link = now;
            while (game_bt_read_line(line, sizeof(line), &length, 0)) {
                if (strncmp(line, "DISCONNECTED", 12) == 0 || strncmp(line, "MODE", 4) == 0) {
                    ESP_LOGW("game_bt", "Headphones gone: the speaker plays");
                    game_bt_speaker(0);
                } else if (strncmp(line, "CONNECTED", 9) == 0) {
                    ESP_LOGI("game_bt", "Headphones are back");
                    game_bt_speaker(1);
                }
            }
        }
        uint32_t waiting = s_game_bt_head - s_game_bt_tail;
        if (waiting == 0) {
            if (primed && empty_since == 0) empty_since = now;
            if (primed && now - empty_since > 100000) primed = 0; /* a pause: collect again before the next sound */
            (void)ulTaskNotifyTake(pdTRUE, 2);
            continue;
        }
        if (!primed) { /* written piece by piece into an empty driver, every late piece would leave a hole */
            for (int waited = 0; waited < 8 && waiting < target; ++waited) {
                (void)ulTaskNotifyTake(pdTRUE, 1);
                waiting = s_game_bt_head - s_game_bt_tail;
            }
            primed = 1;
        }
        empty_since = 0;
        uint32_t count = waiting < GAME_BT_CHUNK ? waiting : GAME_BT_CHUNK;
        const uint32_t at = s_game_bt_tail & (GAME_BT_RING_FRAMES - 1u);
        if (at + count > GAME_BT_RING_FRAMES) count = GAME_BT_RING_FRAMES - at;
        memcpy(chunk, &s_game_bt_ring[at * 2u], count * 2u * sizeof(int16_t));
        s_game_bt_tail += count;
        size_t written = 0;
        (void)i2s_channel_write(s_game_bt_tx, chunk, count * 2u * sizeof(int16_t), &written, 200); /* ms */
    }
}

/* Call after the codec is open (opening it switches the built-in amplifier on), and after game_ext_amp_init(). */
static void game_bt_audio_init(uint32_t rate, gpio_num_t speaker_pa)
{
    if (!s_game_bt_link || s_game_bt_tx != NULL) return;
    s_game_bt_in_rate = rate;
    s_game_bt_pa = speaker_pa;
    s_game_bt_fill_avg = (int32_t)(s_game_bt_out_rate * GAME_BT_TARGET_MS / 1000u);
    s_game_bt_ring = heap_caps_malloc(GAME_BT_RING_FRAMES * 2u * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (s_game_bt_ring == NULL) s_game_bt_ring = malloc(GAME_BT_RING_FRAMES * 2u * sizeof(int16_t));
    if (s_game_bt_ring == NULL) return;

    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_2, I2S_ROLE_SLAVE);
    channel.auto_clear = true; /* silence when the game stops sending */
    channel.dma_desc_num = 4;
    channel.dma_frame_num = 240;
    const i2s_std_config_t standard = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(s_game_bt_out_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED, .bclk = GAME_BT_BCLK, .ws = GAME_BT_WS, .dout = GAME_BT_DOUT,
            .din = I2S_GPIO_UNUSED,
        },
    };
    esp_err_t err = i2s_new_channel(&channel, &s_game_bt_tx, NULL);
    if (err == ESP_OK) err = i2s_channel_init_std_mode(s_game_bt_tx, &standard);
    if (err == ESP_OK) err = i2s_channel_enable(s_game_bt_tx);
    if (err == ESP_OK && xTaskCreate(game_bt_task, "game_bt", 4096, NULL, 6, &s_game_bt_task) != pdPASS) err = ESP_ERR_NO_MEM;
    if (err != ESP_OK) { /* the speaker stays in use */
        ESP_LOGE("game_bt", "start failed: %s", esp_err_to_name(err));
        if (s_game_bt_tx != NULL) (void)i2s_del_channel(s_game_bt_tx);
        s_game_bt_tx = NULL;
        gpio_reset_pin(GAME_BT_DOUT);
        gpio_set_level(GAME_BT_DOUT, 0);
        gpio_set_direction(GAME_BT_DOUT, GPIO_MODE_OUTPUT);
        return;
    }
    game_bt_speaker(1);
    ESP_LOGI("game_bt", "Sound goes to the headphones: %u Hz -> %u Hz", (unsigned)rate, (unsigned)s_game_bt_out_rate);
}

/* The rate of the game changed. The codec calls that open the device switch its amplifier on again. */
static __attribute__((unused)) void game_bt_audio_set_rate(uint32_t rate, gpio_num_t speaker_pa)
{
    if (s_game_bt_tx == NULL) return;
    s_game_bt_in_rate = rate;
    s_game_bt_pa = speaker_pa;
    if (s_game_bt_on) game_bt_speaker(1);
}

/* lr: interleaved stereo at the rate of the game. Never waits. */
static void game_bt_audio_write(const int16_t *lr, int frames, int volume)
{
    if (!s_game_bt_on || s_game_bt_tx == NULL || frames <= 0) return;
    /* the curve of the main firmware for the headphones (the codec volume does not reach them) */
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    const int32_t target_gain = volume * volume * 32768 / 10000;

    /* The buffer fill steers the ratio by up to 2 %: above the target the input is used up faster. */
    const int32_t fill = (int32_t)(s_game_bt_head - s_game_bt_tail);
    const int32_t target = (int32_t)(s_game_bt_out_rate * GAME_BT_TARGET_MS / 1000u);
    s_game_bt_fill_avg += (fill - s_game_bt_fill_avg) / 16;
    int32_t correction = (s_game_bt_fill_avg - target) * 20 / target; /* per mille */
    if (correction > 20) correction = 20;
    if (correction < -20) correction = -20;
    const uint32_t base = (uint32_t)(((uint64_t)s_game_bt_in_rate << 16) / s_game_bt_out_rate);
    const uint32_t step = (uint32_t)((int64_t)base * (1000 + correction) / 1000);

    uint32_t head = s_game_bt_head;
    uint32_t space = GAME_BT_RING_FRAMES - (head - s_game_bt_tail);
    int index = 0;
    while (index < frames && space > 0) {
        const int32_t next_left = lr[index * 2], next_right = lr[index * 2 + 1];
        const int32_t part = (int32_t)(s_game_bt_phase >> 1); /* 0..32767 */
        const int32_t left = s_game_bt_last[0] + (((next_left - s_game_bt_last[0]) * part) >> 15);
        const int32_t right = s_game_bt_last[1] + (((next_right - s_game_bt_last[1]) * part) >> 15);
        const int32_t gain_step = target_gain - s_game_bt_gain; /* slewed: a volume step never clicks */
        s_game_bt_gain += gain_step > 64 ? 64 : (gain_step < -64 ? -64 : gain_step);
        int16_t *out = &s_game_bt_ring[(head & (GAME_BT_RING_FRAMES - 1u)) * 2u];
        out[0] = (int16_t)((left * s_game_bt_gain) >> 15);
        out[1] = (int16_t)((right * s_game_bt_gain) >> 15);
        ++head;
        --space;
        s_game_bt_phase += step;
        while (s_game_bt_phase >= 0x10000u && index < frames) {
            s_game_bt_phase -= 0x10000u;
            s_game_bt_last[0] = lr[index * 2];
            s_game_bt_last[1] = lr[index * 2 + 1];
            ++index;
        }
    }
    s_game_bt_head = head; /* what did not fit is dropped: the buffer was full */
    if (s_game_bt_task != NULL) xTaskNotifyGive(s_game_bt_task);
}
