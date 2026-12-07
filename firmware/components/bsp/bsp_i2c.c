/**
 * @file bsp_i2c.c
 * @brief 板载 I2C 总线实现（ESP-IDF 5.2+ 新版 i2c_master 驱动）。
 */

#include "bsp_i2c.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "i2c";

static i2c_master_bus_handle_t s_bus = NULL;

esp_err_t bsp_i2c_init(void)
{
    if (s_bus != NULL) {
        return ESP_OK;
    }

    const i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = BSP_I2C_SDA_PIN,
        .scl_io_num = BSP_I2C_SCL_PIN,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags = {
            .enable_internal_pullup = true,
            .allow_pd = false,
        },
    };

    esp_err_t err = i2c_new_master_bus(&cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "I2C0 就绪 SDA=%d SCL=%d %dHz", BSP_I2C_SDA_PIN, BSP_I2C_SCL_PIN, BSP_I2C_FREQ_HZ);
    return ESP_OK;
}

i2c_master_bus_handle_t bsp_i2c_bus(void)
{
    return s_bus;
}

esp_err_t bsp_i2c_add_device(uint8_t addr7, uint32_t freq_hz, i2c_master_dev_handle_t *out_dev)
{
    if (s_bus == NULL || out_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr7,
        .scl_speed_hz = freq_hz ? freq_hz : BSP_I2C_FREQ_HZ,
        .scl_wait_us = 0,
        .flags = { .disable_ack_check = false },
    };
    return i2c_master_bus_add_device(s_bus, &cfg, out_dev);
}

int bsp_i2c_scan(void)
{
    if (s_bus == NULL) {
        ESP_LOGW(TAG, "总线未初始化");
        return 0;
    }

    int found = 0;
    ESP_LOGI(TAG, "扫描 I2C 总线 ...");
    for (uint8_t addr = 0x08; addr < 0x78; addr++) {
        /* 用 0 字节探测：只做地址应答检查 */
        if (i2c_master_probe(s_bus, addr, 50) == ESP_OK) {
            ESP_LOGI(TAG, "  发现设备 0x%02X", addr);
            found++;
        }
    }
    ESP_LOGI(TAG, "扫描完成，共 %d 个设备", found);
    return found;
}
