/**
 * @file bsp_shtc3.h
 * @brief 板载 SHTC3 高精度温湿度传感器（I2C 0x70）。
 *
 * 用途：左下状态栏的「室内温湿度」。
 * 注意：该芯片会自发热，读数比真实环境温度高约 0.3~1°C；
 *       且靠近屏幕/CPU，长时间运行后偏高更明显。UI 上标注为「室内」，
 *       如需精确值应在代码里做偏移补偿（见 BSP_SHTC3_TEMP_OFFSET）。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_SHTC3_ADDR          0x70
#define BSP_SHTC3_TEMP_OFFSET   (-0.5f)   /* 自发热补偿，实测后可调 */

/** @brief 初始化传感器（唤醒 + 软复位 + 读 ID 自检）。 */
esp_err_t bsp_shtc3_init(void);

/**
 * @brief 触发一次测量并读取温湿度（阻塞，约 20ms）。
 *
 * 内部会唤醒 → 测量 → 休眠，适合「每 10 秒读一次」的低频场景。
 *
 * @param out_temp_c  温度（℃，已做偏移补偿）
 * @param out_rh      相对湿度（%RH）
 */
esp_err_t bsp_shtc3_read(float *out_temp_c, float *out_rh);

/** @brief 上一次读取是否成功过（用于 UI 判断要不要显示 "--"）。 */
bool bsp_shtc3_is_ok(void);

#ifdef __cplusplus
}
#endif
