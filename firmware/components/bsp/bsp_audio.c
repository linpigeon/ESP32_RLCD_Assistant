#include "bsp_audio.h"

#include <string.h>

#include "bsp_i2c.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/i2s_tdm.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"

#define AUDIO_GPIO_MCLK GPIO_NUM_16
#define AUDIO_GPIO_BCLK GPIO_NUM_9
#define AUDIO_GPIO_WS GPIO_NUM_45
#define AUDIO_GPIO_DIN GPIO_NUM_10
#define AUDIO_GPIO_DOUT GPIO_NUM_8
#define AUDIO_GPIO_PA GPIO_NUM_46

static const char *TAG = "bsp_audio";
static esp_codec_dev_handle_t s_input;
static esp_codec_dev_handle_t s_output;

esp_err_t bsp_audio_init(void)
{
    if (s_input != NULL && s_output != NULL) {
        return ESP_OK;
    }
    esp_err_t err = bsp_i2c_init();
    if (err != ESP_OK) {
        return err;
    }
    i2c_master_bus_handle_t bus = bsp_i2c_bus();
    if (bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 240;
    chan_cfg.auto_clear_after_cb = true;
    i2s_chan_handle_t tx_handle = NULL;
    i2s_chan_handle_t rx_handle = NULL;
    const audio_codec_data_if_t *data_if = NULL;
    const audio_codec_gpio_if_t *gpio_if = NULL;
    const audio_codec_ctrl_if_t *out_ctrl = NULL;
    const audio_codec_ctrl_if_t *in_ctrl = NULL;
    const audio_codec_if_t *out_codec = NULL;
    const audio_codec_if_t *in_codec = NULL;
    esp_codec_dev_handle_t out_dev = NULL;
    esp_codec_dev_handle_t in_dev = NULL;
    bool in_opened = false;
    bool out_opened = false;

    err = i2s_new_channel(&chan_cfg, &tx_handle, &rx_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "创建 I2S 通道失败: %s", esp_err_to_name(err));
        goto fail;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(BSP_AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = AUDIO_GPIO_MCLK,
            .bclk = AUDIO_GPIO_BCLK,
            .ws = AUDIO_GPIO_WS,
            .dout = AUDIO_GPIO_DOUT,
            .din = I2S_GPIO_UNUSED,
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    err = i2s_channel_init_std_mode(tx_handle, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "配置 I2S 播放失败: %s", esp_err_to_name(err));
        goto fail;
    }

    i2s_tdm_config_t tdm_cfg = {
        .clk_cfg = I2S_TDM_CLK_DEFAULT_CONFIG(BSP_AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_TDM_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO,
            I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
        .gpio_cfg = {
            .mclk = AUDIO_GPIO_MCLK,
            .bclk = AUDIO_GPIO_BCLK,
            .ws = AUDIO_GPIO_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = AUDIO_GPIO_DIN,
        },
    };
    tdm_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    tdm_cfg.clk_cfg.bclk_div = 8;
    err = i2s_channel_init_tdm_mode(rx_handle, &tdm_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "配置 I2S 录音失败: %s", esp_err_to_name(err));
        goto fail;
    }

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = rx_handle,
        .tx_handle = tx_handle,
    };
    data_if = audio_codec_new_i2s_data(&i2s_cfg);
    gpio_if = audio_codec_new_gpio();
    if (data_if == NULL || gpio_if == NULL) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = I2C_NUM_0,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = bus,
    };
    out_ctrl = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (out_ctrl == NULL) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }
    es8311_codec_cfg_t out_cfg = {
        .ctrl_if = out_ctrl,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = -1,
        .use_mclk = true,
        .hw_gain = { .pa_voltage = 5.0f, .codec_dac_voltage = 3.3f },
    };
    out_codec = es8311_codec_new(&out_cfg);
    if (out_codec == NULL) {
        err = ESP_FAIL;
        goto fail;
    }
    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = out_codec,
        .data_if = data_if,
    };
    out_dev = esp_codec_dev_new(&dev_cfg);

    i2c_cfg.addr = ES7210_CODEC_DEFAULT_ADDR;
    in_ctrl = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (in_ctrl == NULL) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }
    es7210_codec_cfg_t in_cfg = {
        .ctrl_if = in_ctrl,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4,
    };
    in_codec = es7210_codec_new(&in_cfg);
    if (in_codec == NULL) {
        err = ESP_FAIL;
        goto fail;
    }
    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
    dev_cfg.codec_if = in_codec;
    in_dev = esp_codec_dev_new(&dev_cfg);
    if (in_dev == NULL || out_dev == NULL) {
        err = ESP_FAIL;
        goto fail;
    }

    esp_codec_dev_sample_info_t fs = {
        .sample_rate = BSP_AUDIO_SAMPLE_RATE,
        .channel = 2,
        .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0) | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1),
        .bits_per_sample = 16,
    };
    if (esp_codec_dev_open(in_dev, &fs) != ESP_CODEC_DEV_OK) {
        err = ESP_FAIL;
        goto fail;
    }
    in_opened = true;
    (void)esp_codec_dev_set_in_gain(in_dev, 36.0f);
    fs.channel = 2;
    fs.channel_mask = 0;
    if (esp_codec_dev_open(out_dev, &fs) != ESP_CODEC_DEV_OK) {
        err = ESP_FAIL;
        goto fail;
    }
    out_opened = true;

    const gpio_config_t pa_cfg = {
        .pin_bit_mask = 1ULL << AUDIO_GPIO_PA,
        .mode = GPIO_MODE_OUTPUT,
    };
    err = gpio_config(&pa_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "配置功放使能脚失败: %s", esp_err_to_name(err));
        goto fail;
    }

    /* 全部步骤成功后才发布全局句柄，避免半初始化状态下重试误报 ESP_OK */
    s_input = in_dev;
    s_output = out_dev;
    bsp_audio_set_volume(75);
    bsp_audio_set_playing(false);
    ESP_LOGI(TAG, "ES7210 + ES8311 已初始化，%d Hz / 16 bit", BSP_AUDIO_SAMPLE_RATE);
    return ESP_OK;

fail:
    if (out_opened && out_dev != NULL) {
        (void)esp_codec_dev_close(out_dev);
    }
    if (in_opened && in_dev != NULL) {
        (void)esp_codec_dev_close(in_dev);
    }
    if (out_dev != NULL) {
        esp_codec_dev_delete(out_dev);
    }
    if (in_dev != NULL) {
        esp_codec_dev_delete(in_dev);
    }
    if (out_codec != NULL) {
        audio_codec_delete_codec_if(out_codec);
    }
    if (in_codec != NULL) {
        audio_codec_delete_codec_if(in_codec);
    }
    if (out_ctrl != NULL) {
        audio_codec_delete_ctrl_if(out_ctrl);
    }
    if (in_ctrl != NULL) {
        audio_codec_delete_ctrl_if(in_ctrl);
    }
    if (data_if != NULL) {
        audio_codec_delete_data_if(data_if);
    }
    if (gpio_if != NULL) {
        audio_codec_delete_gpio_if(gpio_if);
    }
    if (tx_handle != NULL) {
        (void)i2s_del_channel(tx_handle);
    }
    if (rx_handle != NULL) {
        (void)i2s_del_channel(rx_handle);
    }
    return err;
}

int bsp_audio_read(int16_t *samples, int max_samples)
{
    if (s_input == NULL || samples == NULL || max_samples <= 0) {
        return -1;
    }
    int bytes = max_samples * (int)sizeof(int16_t);
    return esp_codec_dev_read(s_input, samples, bytes) == ESP_CODEC_DEV_OK ? max_samples : -1;
}

int bsp_audio_write(const int16_t *samples, int sample_count)
{
    if (s_output == NULL || samples == NULL || sample_count <= 0) {
        return -1;
    }
    return esp_codec_dev_write(s_output, (void *)samples, sample_count * (int)sizeof(int16_t)) == ESP_CODEC_DEV_OK
        ? sample_count : -1;
}

void bsp_audio_set_playing(bool playing)
{
    (void)gpio_set_level(AUDIO_GPIO_PA, playing ? 1 : 0);
}

void bsp_audio_set_volume(int volume)
{
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    if (s_output != NULL) {
        (void)esp_codec_dev_set_out_vol(s_output, volume);
    }
}
