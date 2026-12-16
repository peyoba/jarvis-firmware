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
 * Espressif ESP32-S31-Korvo-1:
 * - 4.3 inch 800x480 RGB LCD panel (16-bit RGB565)
 * - GT1151 capacitive touch on shared I2C (SDA=0, SCL=1)
 * - ES8389 audio codec on I2S0 with onboard speaker and dual mics
 * - BOOT button on GPIO0 (talk button), PA control on GPIO7
 * Source: https://github.com/espressif/esp-dev-kits/tree/master/examples/esp32-s31-korvo
 */
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "es8389_codec.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_touch_gt1151.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_mem.h"

static const char *TAG = "board_korvo_1";

#define I2C_SDA_GPIO GPIO_NUM_0
#define I2C_SCL_GPIO GPIO_NUM_1

#define LCD_H_RES 800
#define LCD_V_RES 480
#define LCD_PCLK_HZ (26 * 1000 * 1000)

#define LCD_HSYNC_GPIO GPIO_NUM_44
#define LCD_VSYNC_GPIO GPIO_NUM_45
#define LCD_DE_GPIO    GPIO_NUM_43
#define LCD_PCLK_GPIO  GPIO_NUM_40
#define LCD_DISP_GPIO  GPIO_NUM_NC

#define I2S_MCLK_GPIO  GPIO_NUM_2
#define I2S_SCLK_GPIO  GPIO_NUM_3
#define I2S_WS_GPIO    GPIO_NUM_4
#define I2S_DOUT_GPIO  GPIO_NUM_5
#define I2S_DIN_GPIO   GPIO_NUM_6
#define PA_CTRL_GPIO   GPIO_NUM_7

#define BOOT_BUTTON_GPIO GPIO_NUM_61

static const gpio_num_t s_lcd_data_pins[16] = {
    GPIO_NUM_8,  /* B3 */
    GPIO_NUM_9,  /* B4 */
    GPIO_NUM_10, /* B5 */
    GPIO_NUM_11, /* B6 */
    GPIO_NUM_12, /* B7 */
    GPIO_NUM_13, /* G2 */
    GPIO_NUM_14, /* G3 */
    GPIO_NUM_15, /* G4 */
    GPIO_NUM_16, /* G5 */
    GPIO_NUM_17, /* G6 */
    GPIO_NUM_18, /* G7 */
    GPIO_NUM_19, /* R3 */
    GPIO_NUM_33, /* R4 */
    GPIO_NUM_34, /* R5 */
    GPIO_NUM_35, /* R6 */
    GPIO_NUM_36, /* R7 */
};

static i2c_master_bus_handle_t s_i2c_bus;
static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_touch_io;
static esp_lcd_touch_handle_t s_touch;
static i2s_chan_handle_t s_audio_tx_chan;
static i2s_chan_handle_t s_audio_rx_chan;
static esp_codec_dev_handle_t s_spk, s_mic;
static muse_gpio_button_t s_boot;

static esp_err_t init(void)
{
    /* Mute audio amplifier initially */
    const gpio_config_t pa_cfg = {
        .pin_bit_mask = 1ULL << PA_CTRL_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&pa_cfg);
    gpio_set_level(PA_CTRL_GPIO, 0);

    /* Initialize shared I2C master bus */
    const i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = I2C_SDA_GPIO,
        .scl_io_num = I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c_cfg, &s_i2c_bus), TAG, "i2c bus init");

    /* Initialize BOOT button */
    return muse_gpio_button_init(&s_boot, BOOT_BUTTON_GPIO);
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    esp_lcd_rgb_panel_config_t panel_cfg = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .timings = {
            .pclk_hz = LCD_PCLK_HZ,
            .h_res = LCD_H_RES,
            .v_res = LCD_V_RES,
            .hsync_pulse_width = 1,
            .hsync_back_porch = 40,
            .hsync_front_porch = 20,
            .vsync_pulse_width = 1,
            .vsync_back_porch = 10,
            .vsync_front_porch = 5,
            .flags = {
                .pclk_active_neg = true,
            },
        },
        .data_width = 16,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = 3,
        .dma_burst_size = 128,
        .hsync_gpio_num = LCD_HSYNC_GPIO,
        .vsync_gpio_num = LCD_VSYNC_GPIO,
        .de_gpio_num = LCD_DE_GPIO,
        .pclk_gpio_num = LCD_PCLK_GPIO,
        .disp_gpio_num = LCD_DISP_GPIO,
        .flags = {
            .fb_in_psram = true,
        },
    };

    for (int i = 0; i < 16; i++) {
        panel_cfg.data_gpio_nums[i] = s_lcd_data_pins[i];
    }
    for (int i = 16; i < ESP_LCD_RGB_BUS_WIDTH_MAX; i++) {
        panel_cfg.data_gpio_nums[i] = GPIO_NUM_NC;
    }

    if (esp_lcd_new_rgb_panel(&panel_cfg, &s_panel) != ESP_OK) {
        ESP_LOGE(TAG, "new rgb panel failed");
        return NULL;
    }
    if (esp_lcd_panel_reset(s_panel) != ESP_OK || esp_lcd_panel_init(s_panel) != ESP_OK) {
        ESP_LOGE(TAG, "init rgb panel failed");
        return NULL;
    }

    esp_lv_adapter_config_t adapter_config = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_config.task_core_id = MUSE_UI_CORE;
    adapter_config.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_config) != ESP_OK) {
        ESP_LOGE(TAG, "lvgl adapter init failed");
        return NULL;
    }

    esp_lv_adapter_display_config_t disp_cfg = ESP_LV_ADAPTER_DISPLAY_RGB_DEFAULT_CONFIG(
        s_panel, NULL, LCD_H_RES, LCD_V_RES, ESP_LV_ADAPTER_ROTATE_0);
    disp_cfg.tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_RGB;
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    if (!disp) {
        ESP_LOGE(TAG, "register RGB display failed");
        return NULL;
    }

    /* Touch initialization */
    const esp_lcd_touch_config_t touch_config = {
        .x_max = LCD_H_RES - 1,
        .y_max = LCD_V_RES - 1,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = GPIO_NUM_NC,
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = 0,
            .mirror_x = 0,
            .mirror_y = 0,
        },
    };
    esp_lcd_panel_io_i2c_config_t touch_io_config = {
        .dev_addr = ESP_LCD_TOUCH_IO_I2C_GT1151_ADDRESS,
        .on_color_trans_done = NULL,
        .user_ctx = NULL,
        .control_phase_bytes = 1,
        .dc_bit_offset = 0,
        .lcd_cmd_bits = 16,
        .lcd_param_bits = 0,
        .flags = {
            .dc_low_on_data = 0,
            .disable_control_phase = 1,
        },
        .scl_speed_hz = 400 * 1000,
    };
    if (esp_lcd_new_panel_io_i2c(s_i2c_bus, &touch_io_config, &s_touch_io) == ESP_OK) {
        if (esp_lcd_touch_new_i2c_gt1151(s_touch_io, &touch_config, &s_touch) == ESP_OK) {
            esp_lv_adapter_touch_config_t touch_adapter_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, s_touch);
            *touch = esp_lv_adapter_register_touch(&touch_adapter_cfg);
        } else {
            ESP_LOGW(TAG, "GT1151 touch create failed");
        }
    } else {
        ESP_LOGW(TAG, "GT1151 panel IO create failed");
    }

    if (esp_lv_adapter_start() != ESP_OK) {
        ESP_LOGE(TAG, "lvgl adapter start failed");
        return NULL;
    }

    ESP_LOGI(TAG, "Display and touch ready (800x480)");
    return disp;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void display_unlock(void)
{
    esp_lv_adapter_unlock();
}

static void set_brightness(int pct)
{
    (void)pct;
}

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    const i2s_std_config_t i2s_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_MCLK_GPIO,
            .bclk = I2S_SCLK_GPIO,
            .ws = I2S_WS_GPIO,
            .dout = I2S_DOUT_GPIO,
            .din = I2S_DIN_GPIO,
        },
    };

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_audio_tx_chan, &s_audio_rx_chan), TAG, "i2s new channel");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_audio_tx_chan, &i2s_cfg), TAG, "i2s tx init");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_audio_rx_chan, &i2s_cfg), TAG, "i2s rx init");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_audio_tx_chan), TAG, "i2s tx enable");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_audio_rx_chan), TAG, "i2s rx enable");

    audio_codec_i2s_cfg_t i2s_data_cfg = {
        .port = I2S_NUM_0,
        .tx_handle = s_audio_tx_chan,
        .rx_handle = s_audio_rx_chan,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_data_cfg);
    ESP_RETURN_ON_FALSE(data_if, ESP_FAIL, TAG, "codec i2s data if");

    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(gpio_if, ESP_FAIL, TAG, "codec gpio if");

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = I2C_NUM_0,
        .addr = ES8389_CODEC_DEFAULT_ADDR,
        .bus_handle = s_i2c_bus,
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    ESP_RETURN_ON_FALSE(ctrl_if, ESP_FAIL, TAG, "codec i2c ctrl if");

    esp_codec_dev_hw_gain_t gain = {
        .pa_voltage = 5.0f,
        .codec_dac_voltage = 3.3f,
    };

    es8389_codec_cfg_t spk_cfg = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = PA_CTRL_GPIO,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = false,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = gain,
        .no_dac_ref = false,
    };
    const audio_codec_if_t *spk_codec_if = es8389_codec_new(&spk_cfg);
    ESP_RETURN_ON_FALSE(spk_codec_if, ESP_FAIL, TAG, "spk codec if");

    esp_codec_dev_cfg_t spk_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = spk_codec_if,
        .data_if = data_if,
    };
    *spk = s_spk = esp_codec_dev_new(&spk_dev_cfg);

    es8389_codec_cfg_t mic_cfg = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_ADC,
        .pa_pin = GPIO_NUM_NC,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = false,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = gain,
        .no_dac_ref = false,
    };
    const audio_codec_if_t *mic_codec_if = es8389_codec_new(&mic_cfg);
    ESP_RETURN_ON_FALSE(mic_codec_if, ESP_FAIL, TAG, "mic codec if");

    esp_codec_dev_cfg_t mic_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = mic_codec_if,
        .data_if = data_if,
    };
    *mic = s_mic = esp_codec_dev_new(&mic_dev_cfg);

    ESP_LOGI(TAG, "Audio codec ready: ES8389 duplex");
    return (*spk && *mic) ? ESP_OK : ESP_FAIL;
}

static unsigned poll_buttons(void)
{
    return muse_gpio_button_poll(&s_boot);
}

static esp_err_t power_off(void)
{
    if (s_spk) {
        esp_codec_dev_close(s_spk);
    }
    if (s_mic) {
        esp_codec_dev_close(s_mic);
    }
    gpio_set_level(PA_CTRL_GPIO, 0);
    if (LCD_DISP_GPIO != GPIO_NUM_NC) {
        gpio_set_level(LCD_DISP_GPIO, 0);
    }
    esp_deep_sleep_start();
    return ESP_FAIL;
}

static const muse_board_t s_board = {
    .name = "ESP32-S31-Korvo-1",
    .width = LCD_H_RES,
    .height = LCD_V_RES,
    .round = false,
    .touch = true,
    .diagonal_in = 4.3f,
    .talk_button = "boot",
    .talk_hint = { LV_ALIGN_TOP_LEFT, 8, 8 },
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = display_unlock,
    .set_brightness = set_brightness,
    .audio_init = audio_init,
    .mic_slot = -1,
    .poll_buttons = poll_buttons,
    .power_off = power_off,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
