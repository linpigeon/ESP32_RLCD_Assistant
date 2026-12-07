/**
 * @file bsp_battery.h
 * @brief 板载 18650 电池电压采集。
 *
 * 硬件：电池电压经 1/3 分压后接到 ADC1_CH3（GPIO4）。
 *       所以实际电压 = ADC 读数 × 3。
 *
 * 电量估算采用线性近似（原厂示例同款）：
 *       3.00V → 0%      4.12V → 100%
 * 单节锂电的放电曲线并非线性，中段（3.7~3.9V）会跳变，
 * 所以这里做了滑动平均，并且 UI 只显示整数百分比。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_BAT_ADC_UNIT      ADC_UNIT_1
#define BSP_BAT_ADC_CHANNEL   ADC_CHANNEL_3   /* GPIO4 */
#define BSP_BAT_DIVIDER       3.0f            /* 1/3 分压 */

#define BSP_BAT_V_EMPTY       3.00f
#define BSP_BAT_V_FULL        4.12f

/** @brief 初始化 ADC（oneshot + 曲线拟合校准，校准不可用时退化为线性换算）。 */
esp_err_t bsp_battery_init(void);

/**
 * @brief 采样一次电池电压并更新平滑后的电量。
 *
 * 建议每 10 秒调用一次。内部做 8 次采样取均值。
 *
 * @param out_voltage  电池电压（V），可为 NULL
 * @param out_percent  电量百分比 0..100，可为 NULL
 */
esp_err_t bsp_battery_sample(float *out_voltage, uint8_t *out_percent);

/** @brief 取最近一次采样的电压（V）。未采样过返回 0。 */
float bsp_battery_voltage(void);

/** @brief 取最近一次采样的电量百分比，已做低通滤波。 */
uint8_t bsp_battery_percent(void);

/**
 * @brief 是否正在充电（依据：电压高于 4.15V 且呈上升趋势）。
 *
 * 板子没有把 CHG 指示灯接到 GPIO，无法直接读充电状态，
 * 这里用电压趋势做启发式判断，仅供参考。
 */
bool bsp_battery_is_charging(void);

#ifdef __cplusplus
}
#endif
