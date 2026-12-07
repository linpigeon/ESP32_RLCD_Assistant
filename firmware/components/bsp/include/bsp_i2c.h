/**
 * @file bsp_i2c.h
 * @brief 板载 I2C 总线（SHTC3 温湿度 + PCF85063 RTC 共用）。
 *
 *   SDA = GPIO13   SCL = GPIO14   400kHz
 */

#pragma once

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_I2C_SDA_PIN   GPIO_NUM_13
#define BSP_I2C_SCL_PIN   GPIO_NUM_14
#define BSP_I2C_FREQ_HZ   400000

/** @brief 创建 I2C 主机总线（幂等，重复调用只返回已有句柄）。 */
esp_err_t bsp_i2c_init(void);

/** @brief 取总线句柄，未初始化时返回 NULL。 */
i2c_master_bus_handle_t bsp_i2c_bus(void);

/**
 * @brief 在总线上挂一个从设备。
 *
 * @param addr7        7bit 地址
 * @param freq_hz      该设备使用的时钟（0 = 默认 400k）
 * @param out_dev      输出设备句柄
 */
esp_err_t bsp_i2c_add_device(uint8_t addr7, uint32_t freq_hz, i2c_master_dev_handle_t *out_dev);

/**
 * @brief 扫描总线，把应答的地址打印到日志。仅用于 Bring-up 排障。
 *
 * @return 找到的设备数量
 */
int bsp_i2c_scan(void);

#ifdef __cplusplus
}
#endif
