/**
 * @file bsp_battery.c
 * @brief 电池电压采集与电量估算实现。
 */

#include "bsp_battery.h"

#include <math.h>
#include <string.h>

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "battery";

static adc_oneshot_unit_handle_t s_adc = NULL;
static adc_cali_handle_t s_cali = NULL;
static bool s_cali_ok = false;

static float s_voltage = 0.0f;         /* 平滑后电压 */
static uint8_t s_percent = 0;          /* 平滑后电量 */
static bool s_have_sample = false;

/* 充电判断用的历史电压 */
static float s_last_voltage = 0.0f;
static bool s_charging = false;

/* -------------------------------------------------------------------------- */
esp_err_t bsp_battery_init(void)
{
    if (s_adc != NULL) {
        return ESP_OK;
    }

    const adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = BSP_BAT_ADC_UNIT,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    esp_err_t err = adc_oneshot_new_unit(&unit_cfg, &s_adc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "adc_oneshot_new_unit: %s", esp_err_to_name(err));
        return err;
    }

    const adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, BSP_BAT_ADC_CHANNEL, &chan_cfg),
                        TAG, "config_channel");

    /* 曲线拟合校准；部分芯片/IDF 配置下不可用，退化即可 */
    const adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = BSP_BAT_ADC_UNIT,
        .chan = BSP_BAT_ADC_CHANNEL,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali) == ESP_OK) {
        s_cali_ok = true;
        ESP_LOGI(TAG, "ADC 校准已启用 (曲线拟合)");
    } else {
        s_cali_ok = false;
        ESP_LOGW(TAG, "ADC 校准不可用，使用线性换算 (12bit, 12dB, 满量程≈3.1V)");
    }

    ESP_LOGI(TAG, "电池采集就绪: ADC%d_CH%d, 分压比 %.1f", BSP_BAT_ADC_UNIT + 1,
             BSP_BAT_ADC_CHANNEL, BSP_BAT_DIVIDER);
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
static float read_voltage_raw(void)
{
    int acc = 0;
    int n = 0;

    for (int i = 0; i < 8; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc, BSP_BAT_ADC_CHANNEL, &raw) != ESP_OK) {
            continue;
        }
        int mv = 0;
        if (s_cali_ok && adc_cali_raw_to_voltage(s_cali, raw, &mv) == ESP_OK) {
            acc += mv;
        } else {
            /* 无校准：12bit @12dB 满量程约 3100mV */
            acc += (int)((float)raw * 3100.0f / 4095.0f);
        }
        n++;
    }

    if (n == 0) {
        return 0.0f;
    }
    return ((float)acc / (float)n) * 0.001f * BSP_BAT_DIVIDER;
}

static uint8_t voltage_to_percent(float v)
{
    if (v <= BSP_BAT_V_EMPTY) {
        return 0;
    }
    if (v >= BSP_BAT_V_FULL) {
        return 100;
    }
    return (uint8_t)(((v - BSP_BAT_V_EMPTY) / (BSP_BAT_V_FULL - BSP_BAT_V_EMPTY)) * 100.0f + 0.5f);
}

esp_err_t bsp_battery_sample(float *out_voltage, uint8_t *out_percent)
{
    if (s_adc == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const float v = read_voltage_raw();
    if (v <= 0.1f) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    if (!s_have_sample) {
        s_voltage = v;
        s_have_sample = true;
    } else {
        /* 一阶低通：兼顾跟随速度与抖动抑制 */
        s_voltage = s_voltage * 0.6f + v * 0.4f;
    }

    s_percent = voltage_to_percent(s_voltage);

    /* 充电启发式：电压接近满且仍在上升 */
    if (s_last_voltage > 0.0f) {
        s_charging = (s_voltage > 4.05f) && (s_voltage > s_last_voltage + 0.002f);
    }
    s_last_voltage = s_voltage;

    if (out_voltage) {
        *out_voltage = s_voltage;
    }
    if (out_percent) {
        *out_percent = s_percent;
    }
    return ESP_OK;
}

float bsp_battery_voltage(void)
{
    return s_voltage;
}

uint8_t bsp_battery_percent(void)
{
    return s_percent;
}

bool bsp_battery_is_charging(void)
{
    return s_charging;
}
