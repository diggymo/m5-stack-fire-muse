/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * M5Stack Fire v2.7: ESP32-D0WDQ6-V3 (classic ESP32, 16 MB flash, 8 MB
 * PSRAM), 2.0" 320x240 ILI9342C LCD (no touch), three buttons under it, an
 * analog mic (BSE3729), an analog speaker amplifier on GPIO25, ten SK6812
 * LEDs, an IP5306 power chip and a CH9102F USB bridge. There's no codec: the
 * mic is read through the ADC's DMA and the speaker gets a 1-bit delta-sigma
 * stream from I2S1, as the StickC Plus2's buzzer does, so the two don't share
 * I2S0 (which the ADC's DMA and the DAC's both need).
 * Pins: docs.m5stack.com/en/core/fire_v2.7. Panel init, buttons and IP5306
 * registers: M5GFX (src/M5GFX.cpp, Panel_M5Stack; Panel_ILI9342.hpp) and
 * M5Unified (M5Unified.inl, utility/power/IP5306_Class.inl), github.com/m5stack.
 */
#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "driver/rtc_io.h"
#include "driver/spi_master.h"
#include "esp_adc/adc_continuous.h"
#include "esp_check.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

#include "muse_adapter_draw.h"
#include "muse_audio.h"
#include "muse_board.h"
#include "muse_chat.h"
#include "muse_input.h"
#include "muse_link.h"
#include "muse_mem.h"
#include "muse_state.h"
#include "muse_voice.h"

static const char *TAG = "board";

#define LCD_W 320
#define LCD_H 240
#define LCD_HOST SPI3_HOST         /* its IO_MUX pins; the SD socket shares the bus */
#define LCD_SCLK GPIO_NUM_18
#define LCD_MOSI GPIO_NUM_23
#define LCD_CS GPIO_NUM_14
#define LCD_DC GPIO_NUM_27
#define LCD_RST GPIO_NUM_33
#define LCD_BL GPIO_NUM_32
#define SD_CS GPIO_NUM_4
#define BL_HZ 5000
#define BL_MIN 40                  /* of 1023 */
#define DRAW_BUF_LINES 10          /* internal RAM: SPI DMA can't reach PSRAM */

#define BTN_B GPIO_NUM_38          /* middle: talk */
#define BTN_C GPIO_NUM_37          /* right: aux */

#define LEDS GPIO_NUM_15
#define LED_COUNT 10

#define I2C_SDA GPIO_NUM_21
#define I2C_SCL GPIO_NUM_22
#define IP5306_ADDR 0x75
#define I2C_TIMEOUT_MS 20

#define MIC_CHANNEL ADC_CHANNEL_6  /* GPIO34 */
#define MIC_OVS 3                  /* 48 kHz: the ADC's DMA can't run at 16 */
#define MIC_FRAME 960              /* bytes per DMA buffer, 10 ms */
#define MIC_STORE 5760             /* 60 ms */
#define MIC_GAIN_OFFSET_DB 30      /* Muse's default 30 dB: the ADC's full scale */

#define SPEAKER GPIO_NUM_25
#define SPK_UP 3                   /* 48 kHz frames, 1.536 Mbit/s */
#define SPK_BLOCK 64               /* samples converted per I2S write, 4 ms */
#define SPK_BUF (MUSE_AUDIO_RATE / 1000 * 100 * 2)   /* bytes ahead of spk_task: 100 ms */
#define SPK_PRIORITY 10            /* above everything of Muse's on its core: it only ever waits for the DMA */
#define SPK_RAMP 960               /* samples between the line's idle level and silence, 60 ms */
#define SPK_REST (MUSE_AUDIO_RATE * 2)   /* samples of nothing before the line idles, 2 s */

/* On battery the board turns itself off after this long unused: a press of the
 * middle or right button starts it again. */
#define AUTO_OFF_S 60

static esp_lcd_panel_handle_t s_panel;
static muse_gpio_button_t s_talk, s_aux;
static i2c_master_dev_handle_t s_ip5306;   /* NULL: the chip doesn't answer */
static adc_continuous_handle_t s_adc;
static bool s_mic_on;
static uint8_t s_adc_buf[MIC_FRAME];
static size_t s_adc_len, s_adc_pos;
static int s_mic_gain_q8 = 256;
static int32_t s_mic_dc;           /* the zero level, x256 */
static bool s_mic_settled;         /* s_mic_dc set from a first read */
static i2s_chan_handle_t s_spk_tx;
static StreamBufferHandle_t s_spk_buf;

/* The SK6812s keep their last color across a reset: send them all zeros
 * (0.3 us high, 0.9 us low a bit), then hold the line low, since a floating
 * one hurts Wi-Fi reception (M5Unified). */
static void leds_off(void)
{
    static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    gpio_reset_pin(LEDS);
    gpio_set_direction(LEDS, GPIO_MODE_OUTPUT);
    gpio_set_level(LEDS, 0);
    esp_rom_delay_us(100);
    portENTER_CRITICAL(&mux);
    for (int i = 0; i < LED_COUNT * 24; i++) {
        gpio_set_level(LEDS, 1);
        gpio_set_level(LEDS, 0);
        esp_rom_delay_us(1);
    }
    portEXIT_CRITICAL(&mux);
}

static esp_err_t ip5306_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_ip5306, &reg, 1, val, 1, I2C_TIMEOUT_MS);
}

/* The power chip is optional: without it Muse runs with no battery reading. */
static esp_err_t ip5306_init(void)
{
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = I2C_SDA,
        .scl_io_num = I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &bus), TAG, "i2c init");
    if (i2c_master_probe(bus, IP5306_ADDR, I2C_TIMEOUT_MS) != ESP_OK) {
        ESP_LOGW(TAG, "no IP5306: no battery reading");
        return ESP_OK;
    }
    const i2c_device_config_t dev_cfg = { .device_address = IP5306_ADDR, .scl_speed_hz = 100000 };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dev_cfg, &s_ip5306), TAG, "ip5306");
    /* Keep the 5 V boost on under a light load: off, the chip cuts the power
     * on battery once the board draws little for a while. */
    uint8_t ctl;
    if (ip5306_read(0x00, &ctl) == ESP_OK) {
        const uint8_t out[2] = { 0x00, ctl | 0x02 };
        if (i2c_master_transmit(s_ip5306, out, sizeof(out), I2C_TIMEOUT_MS) == ESP_OK) {
            return ESP_OK;
        }
    }
    ESP_LOGW(TAG, "IP5306 boost setting failed");
    return ESP_OK;
}

/* Lines power_off() holds low through deep sleep: backlight, speaker, LEDs. */
static const gpio_num_t s_held_low[] = { LCD_BL, SPEAKER, LEDS };

static void release_held(void)
{
    for (size_t i = 0; i < sizeof(s_held_low) / sizeof(s_held_low[0]); i++) {
        rtc_gpio_hold_dis(s_held_low[i]);
    }
}

static esp_err_t init(void)
{
    release_held();
    leds_off();
    muse_board_pin_hold(SD_CS, 1);   /* off the LCD's bus */
    /* Both have pull-ups on the board. */
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_talk, BTN_B), TAG, "talk button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_aux, BTN_C), TAG, "aux button");
    return ip5306_init();
}

/* M5GFX's ILI9342C setup. */
static const ili9341_lcd_init_cmd_t s_lcd_init[] = {
    { 0xC8, (uint8_t[]){ 0xFF, 0x93, 0x42 }, 3, 0 },
    { 0xC0, (uint8_t[]){ 0x12, 0x12 }, 2, 0 },
    { 0xC1, (uint8_t[]){ 0x03 }, 1, 0 },
    { 0xC5, (uint8_t[]){ 0xF2 }, 1, 0 },
    { 0xB0, (uint8_t[]){ 0xE0 }, 1, 0 },
    { 0xF6, (uint8_t[]){ 0x01, 0x00, 0x00 }, 3, 0 },
    { 0xE0, (uint8_t[]){ 0x00, 0x0C, 0x11, 0x04, 0x11, 0x08, 0x37, 0x89, 0x4C, 0x06, 0x0C, 0x0A, 0x2E, 0x34, 0x0F }, 15, 0 },
    { 0xE1, (uint8_t[]){ 0x00, 0x0B, 0x11, 0x05, 0x13, 0x09, 0x33, 0x67, 0x48, 0x07, 0x0E, 0x0B, 0x2E, 0x33, 0x0F }, 15, 0 },
    { 0xB6, (uint8_t[]){ 0x08, 0x82, 0x1D, 0x04 }, 4, 0 },
};

/* IPS panels pull the reset line up and need their colors inverted; the older
 * TN ones don't (M5GFX's test). */
static bool panel_is_ips(void)
{
    gpio_reset_pin(LCD_RST);
    gpio_set_level(LCD_RST, 0);
    gpio_set_direction(LCD_RST, GPIO_MODE_OUTPUT);
    esp_rom_delay_us(10);
    gpio_set_pull_mode(LCD_RST, GPIO_PULLDOWN_ONLY);
    gpio_set_direction(LCD_RST, GPIO_MODE_INPUT);
    esp_rom_delay_us(100);
    bool ips = gpio_get_level(LCD_RST);
    ESP_LOGI(TAG, "panel: %s", ips ? "IPS" : "TN");
    return ips;
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    (void)touch;
    const ledc_timer_config_t bl_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = BL_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t bl_ch = {
        .gpio_num = LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
    };
    if (ledc_timer_config(&bl_timer) != ESP_OK || ledc_channel_config(&bl_ch) != ESP_OK) {
        return NULL;
    }

    const spi_bus_config_t bus = {
        .sclk_io_num = LCD_SCLK,
        .mosi_io_num = LCD_MOSI,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = LCD_W * DRAW_BUF_LINES * 2,
    };
    if (spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        return NULL;
    }
    esp_lcd_panel_io_handle_t io;
    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = LCD_CS,
        .dc_gpio_num = LCD_DC,
        .spi_mode = 0,
        .pclk_hz = 40 * 1000 * 1000,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    if (esp_lcd_new_panel_io_spi(LCD_HOST, &io_cfg, &io) != ESP_OK) {
        return NULL;
    }
    const bool ips = panel_is_ips();
    const ili9341_vendor_config_t vendor = {
        .init_cmds = s_lcd_init,
        .init_cmds_size = sizeof(s_lcd_init) / sizeof(s_lcd_init[0]),
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
        .vendor_config = (void *)&vendor,
    };
    if (esp_lcd_new_panel_ili9341(io, &panel_cfg, &s_panel) != ESP_OK) {
        return NULL;
    }
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_invert_color(s_panel, ips);
    esp_lcd_panel_disp_on_off(s_panel, true);

    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        return NULL;
    }
    const esp_lv_adapter_display_config_t disp_cfg = {
        .panel = s_panel,
        .panel_io = io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = LCD_W,
            .ver_res = LCD_H,
            .buffer_height = DRAW_BUF_LINES,
            .use_psram = false,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    const esp_lv_adapter_draw_bitmap_callbacks_t draw = { .custom_draw_bitmap = muse_adapter_draw_bitmap };
    if (!disp || esp_lv_adapter_set_draw_bitmap_callbacks(disp, &draw, NULL) != ESP_OK
        || esp_lv_adapter_start() != ESP_OK) {
        return NULL;
    }
    return disp;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void set_brightness(int pct)
{
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, pct > 0 ? BL_MIN + pct * (1023 - BL_MIN) / 100 : 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void panel_sleep(bool sleep)
{
    esp_lcd_panel_disp_sleep(s_panel, sleep);   /* SLPIN/SLPOUT; GRAM is kept */
}

static int mic_enable(const audio_codec_data_if_t *h, esp_codec_dev_type_t type, bool on)
{
    (void)h;
    (void)type;
    if (on != s_mic_on) {
        if (on) {
            adc_continuous_flush_pool(s_adc);
        }
        if ((on ? adc_continuous_start(s_adc) : adc_continuous_stop(s_adc)) != ESP_OK) {
            return ESP_CODEC_DEV_DRV_ERR;
        }
        s_mic_on = on;
        s_mic_settled = false;
        s_adc_len = s_adc_pos = 0;
    }
    return ESP_CODEC_DEV_OK;
}

/* The next sample: MIC_OVS conversions averaged, 12 bits scaled to 16. */
static bool mic_sample(int *out)
{
    int sum = 0;
    for (int i = 0; i < MIC_OVS; i++) {
        if (s_adc_pos + sizeof(uint16_t) > s_adc_len) {
            uint32_t got = 0;
            if (adc_continuous_read(s_adc, s_adc_buf, sizeof(s_adc_buf), &got, 1000) != ESP_OK || got < 4) {
                return false;
            }
            s_adc_len = got;
            s_adc_pos = 0;
        }
        /* The ESP32's I2S stores each pair of conversions swapped. */
        const adc_digi_output_data_t *d = (const adc_digi_output_data_t *)&s_adc_buf[s_adc_pos ^ 2];
        sum += d->type1.data;
        s_adc_pos += sizeof(uint16_t);
    }
    *out = (sum << 4) / MIC_OVS;
    return true;
}

/* The mic in both slots of the 2-slot stream muse_audio reads. Its bias sits
 * near mid-scale: the zero level is tracked (a 10 Hz high-pass) and taken off. */
static int mic_read(const audio_codec_data_if_t *h, uint8_t *data, int size)
{
    (void)h;
    int16_t *s = (int16_t *)data;
    for (int i = 0; i < size / 4; i++) {
        int raw;
        if (!mic_sample(&raw)) {
            return ESP_CODEC_DEV_READ_FAIL;
        }
        if (!s_mic_settled) {
            s_mic_dc = raw * 256;
            s_mic_settled = true;
        }
        s_mic_dc += (raw * 256 - s_mic_dc) >> 8;
        int v = (raw - (s_mic_dc >> 8)) * s_mic_gain_q8 >> 8;
        s[2 * i] = s[2 * i + 1] = v > INT16_MAX ? INT16_MAX : v < INT16_MIN ? INT16_MIN : v;
    }
    return ESP_CODEC_DEV_OK;
}

static void set_mic_gain(esp_codec_dev_handle_t mic, int db)
{
    (void)mic;
    s_mic_gain_q8 = (int)(256.0f * powf(10.0f, (db - MIC_GAIN_OFFSET_DB) / 20.0f));
}

static int spk_enable(const audio_codec_data_if_t *h, esp_codec_dev_type_t type, bool on)
{
    (void)h;
    (void)type;
    (void)on;   /* spk_task rests by itself once nothing has come for a while */
    return ESP_CODEC_DEV_OK;
}

/* Hands the samples to spk_task: blocks while SPK_BUF is full, so writes keep
 * the pace of the audio. */
static int spk_write(const audio_codec_data_if_t *h, uint8_t *data, int size)
{
    (void)h;
    const int16_t *in = (const int16_t *)data;
    int16_t mono[SPK_BLOCK];
    for (int frames = size / 4; frames > 0;) {
        int n = frames > SPK_BLOCK ? SPK_BLOCK : frames;
        for (int i = 0; i < n; i++) {
            mono[i] = in[2 * i];   /* both slots carry the same sample */
        }
        if (xStreamBufferSend(s_spk_buf, mono, n * sizeof(mono[0]), pdMS_TO_TICKS(1000)) != n * sizeof(mono[0])) {
            return ESP_CODEC_DEV_WRITE_FAIL;
        }
        in += 2 * n;
        frames -= n;
    }
    return ESP_CODEC_DEV_OK;
}

/* Sends n samples as a first-order delta-sigma stream, as
 * board_m5stack_stickc_plus2.c: ones make up (v + 32768) / 65536 of it, and
 * the amplifier's input filters it. */
static void spk_send(const int16_t *in, int n)
{
    static uint16_t bits[SPK_BLOCK * SPK_UP * 2];
    static int32_t dsm = 0x8000;   /* the error, 0..0xFFFF */
    static int prev = INT16_MIN;
    uint16_t *out = bits;
    for (int i = 0; i < n; i++) {
        int cur = in[i];
        for (int k = 1; k <= SPK_UP; k++) {
            int32_t d = INT16_MIN - (prev + (cur - prev) * k / SPK_UP);
            for (int slot = 0; slot < 2; slot++) {
                uint16_t w = 0;
                for (uint16_t bit = 0x8000; bit; bit >>= 1) {
                    if ((dsm += d) < 0) {
                        dsm += 0x10000;
                        w |= bit;
                    }
                }
                *out++ = w;
            }
        }
        prev = cur;
    }
    size_t wrote;
    i2s_channel_write(s_spk_tx, bits, (out - bits) * sizeof(bits[0]), &wrote, portMAX_DELAY);
}

/*
 * Keeps the speaker's stream going. The line's idle level (all zeros) is the
 * waveform's most negative point, not its middle, so a gap in the stream is a
 * full-scale click: late audio is bridged here at the middle instead, and the
 * line only goes to and from idle over a slow ramp.
 */
static void spk_task(void *arg)
{
    (void)arg;
    static int16_t pcm[SPK_BLOCK];
    for (;;) {
        /* At rest, the line low. */
        while (xStreamBufferBytesAvailable(s_spk_buf) == 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        for (int at = 0; at < SPK_RAMP; at += SPK_BLOCK) {
            for (int i = 0; i < SPK_BLOCK; i++) {
                pcm[i] = INT16_MIN + 32768 * (at + i + 1) / SPK_RAMP;
            }
            spk_send(pcm, SPK_BLOCK);
        }
        int last = 0;
        for (int quiet = 0; quiet < SPK_REST;) {
            int n = xStreamBufferReceive(s_spk_buf, pcm, sizeof(pcm), 0) / sizeof(pcm[0]);
            quiet = n ? 0 : quiet + SPK_BLOCK;
            if (n) {
                last = pcm[n - 1];
            }
            for (; n < SPK_BLOCK; n++) {
                last = last * 15 / 16;
                pcm[n] = last;
            }
            spk_send(pcm, SPK_BLOCK);
        }
        for (int at = 0; at < SPK_RAMP; at += SPK_BLOCK) {
            for (int i = 0; i < SPK_BLOCK; i++) {
                pcm[i] = -32768 * (at + i + 1) / SPK_RAMP;
            }
            spk_send(pcm, SPK_BLOCK);
        }
    }
}

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    const adc_continuous_handle_cfg_t adc_cfg = {
        .max_store_buf_size = MIC_STORE,
        .conv_frame_size = MIC_FRAME,
    };
    ESP_RETURN_ON_ERROR(adc_continuous_new_handle(&adc_cfg, &s_adc), TAG, "mic adc");
    adc_digi_pattern_config_t pattern = {
        .atten = ADC_ATTEN_DB_12,
        .channel = MIC_CHANNEL,
        .unit = ADC_UNIT_1,
        .bit_width = ADC_BITWIDTH_12,
    };
    const adc_continuous_config_t conv = {
        .pattern_num = 1,
        .adc_pattern = &pattern,
        .sample_freq_hz = MUSE_AUDIO_RATE * MIC_OVS,
        .conv_mode = ADC_CONV_SINGLE_UNIT_1,
        .format = ADC_DIGI_OUTPUT_FORMAT_TYPE1,
    };
    ESP_RETURN_ON_ERROR(adc_continuous_config(s_adc, &conv), TAG, "mic adc config");

    /* Data only: no bit clock or word select. */
    i2s_chan_config_t spk_chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    spk_chan.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&spk_chan, &s_spk_tx, NULL), TAG, "speaker channel");
    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE * SPK_UP),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_GPIO_UNUSED,
            .ws = I2S_GPIO_UNUSED,
            .dout = SPEAKER,
            .din = I2S_GPIO_UNUSED,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_spk_tx, &std_cfg), TAG, "speaker i2s");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_spk_tx), TAG, "speaker on");
    s_spk_buf = xStreamBufferCreate(SPK_BUF, 1);
    ESP_RETURN_ON_FALSE(s_spk_buf && xTaskCreatePinnedToCore(spk_task, "speaker", 2560, NULL, SPK_PRIORITY, NULL,
                                                             MUSE_AUDIO_CORE) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "speaker task");

    static const audio_codec_data_if_t spk_if = { .enable = spk_enable, .write = spk_write };
    static const audio_codec_data_if_t mic_if = { .enable = mic_enable, .read = mic_read };
    esp_codec_dev_cfg_t out_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_OUT, .data_if = &spk_if };
    esp_codec_dev_cfg_t in_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_IN, .data_if = &mic_if };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    return *spk && *mic ? ESP_OK : ESP_FAIL;
}

/* The chime once Muse can be reached, and the power-off when unused: both
 * from the input task's poll. */
static void housekeeping(void)
{
    static bool chimed;
    static TickType_t checked;
    TickType_t now = xTaskGetTickCount();
    if (now - checked < pdMS_TO_TICKS(100)) {
        return;
    }
    checked = now;
    muse_link_state_t link = muse_link_state();
    if (!chimed && link == MUSE_LINK_ONLINE) {
        chimed = true;
        muse_voice_request_ready_chime();
    }
    static bool off;
    float t;
    if (!off && (link == MUSE_LINK_ONLINE || link == MUSE_LINK_CONNECTING || link == MUSE_LINK_OFFLINE)
        && muse_state_on_battery_real() && muse_state_mode(&t) == MUSE_MODE_IDLE && !muse_voice_reply_holds_panel()
        && !muse_chat_reply_pending()
        && muse_state_idle_secs() > AUTO_OFF_S) {
        off = true;
        ESP_LOGI(TAG, "unused for %d s on battery: off", AUTO_OFF_S);
        muse_input_request_power_off();
    }
}

static unsigned poll_buttons(void)
{
    housekeeping();
    /* Each key's press counts from its own key's evidence. */
    unsigned talk = muse_input_press_seen_for(muse_gpio_button_poll(&s_talk));
    unsigned aux = muse_input_press_seen_for(muse_gpio_button_poll(&s_aux) << 2);
    return talk | aux;
}

/* The IP5306 reports the charge in quarters and no voltage. It has no USB
 * flag either: charging or charged stands for it. */
static esp_err_t read_power(muse_power_t *out)
{
    if (!s_ip5306) {
        out->battery_mv = 0;
        out->battery_pct = -1;
        return ESP_OK;
    }
    uint8_t charge, full, level;
    ESP_RETURN_ON_ERROR(ip5306_read(0x70, &charge), TAG, "ip5306 charge");
    ESP_RETURN_ON_ERROR(ip5306_read(0x71, &full), TAG, "ip5306 full");
    ESP_RETURN_ON_ERROR(ip5306_read(0x78, &level), TAG, "ip5306 level");
    out->usb = (charge & 0x08) != 0;
    out->charging = out->usb && !(full & 0x08);
    out->battery_mv = 0;
    switch (level >> 4) {
    case 0x0: out->battery_pct = 100; break;
    case 0x8: out->battery_pct = 75; break;
    case 0xC: out->battery_pct = 50; break;
    case 0xE: out->battery_pct = 25; break;
    default: out->battery_pct = 0; break;
    }
    return ESP_OK;
}

/*
 * Deep sleep: the IP5306 can't be told to cut the power, only the red button
 * can (pressed twice). The middle or right button starts the board again; the
 * boost stays on (ip5306_init) so they can.
 */
static esp_err_t power_off(void)
{
    set_brightness(0);
    esp_lcd_panel_disp_on_off(s_panel, false);
    esp_lcd_panel_disp_sleep(s_panel, true);
    for (size_t i = 0; i < sizeof(s_held_low) / sizeof(s_held_low[0]); i++) {
        rtc_gpio_init(s_held_low[i]);
        rtc_gpio_set_direction(s_held_low[i], RTC_GPIO_MODE_OUTPUT_ONLY);
        rtc_gpio_set_level(s_held_low[i], 0);
        rtc_gpio_hold_en(s_held_low[i]);
    }
    while (gpio_get_level(BTN_B) == 0 || gpio_get_level(BTN_C) == 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    ESP_RETURN_ON_ERROR(esp_sleep_enable_ext0_wakeup(BTN_B, 0), TAG, "middle button wake");
    /* ext1 on the ESP32 can't wake on any-low; one pin all-low is the same. */
    ESP_RETURN_ON_ERROR(esp_sleep_enable_ext1_wakeup_io(BIT64(BTN_C), ESP_EXT1_WAKEUP_ALL_LOW), TAG,
                        "right button wake");
    esp_deep_sleep_start();
    return ESP_FAIL;
}

/* SAFE mode (muse_board_t.safe_display_off): the backlight off (active high). */
static void safe_display_off(void)
{
    release_held();
    muse_board_pin_hold(LCD_BL, 0);
}

/* The SAFE key (muse_board_t.safe_key): the talk button, on the board's own pull-up. */
static bool safe_key(void)
{
    return muse_gpio_safe_key(BTN_B, false);
}

static const muse_board_t s_board = {
    .name = "M5Stack Fire",
    .width = LCD_W,
    .height = LCD_H,
    .round = false,
    .touch = false,
    .diagonal_in = 2.0f,
    .talk_button = "middle",
    .aux_button = "right",
    .talk_hint = { LV_ALIGN_BOTTOM_MID, 0, -4 },
    .aux_hint = { LV_ALIGN_BOTTOM_RIGHT, -46, -4 },   /* above button C */
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .safe_display_off = safe_display_off,
    .panel_sleep = panel_sleep,
    .audio_init = audio_init,
    .i2s_ready_at_init = true,   /* the ADC's and the speaker's buffers, both allocated there */
    .mic_slot = 0,
    .set_mic_gain = set_mic_gain,
    .poll_buttons = poll_buttons,
    .read_power = read_power,
    .charged = MUSE_CHARGED_NONE,
    .power_off = power_off,
    .safe_key = safe_key,
};

/* Home Link's app_main starts Muse with this board (main/main.c). */
const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
