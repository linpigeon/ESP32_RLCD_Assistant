/**
 * @file bsp_shtc3.c
 * @brief SHTC3 温湿度传感器驱动。
 *
 * 命令表（来自 SHTC3 datasheet）：
 *   0x3517  唤醒
 *   0xEFC8  测量 T first, RH second（时钟拉伸关，polling）
 *   0xB098  软复位
 *   0xEFC8 / 0x7CA2 ...
 *   0x305C  读取 ID
 *   0xB098  休眠
 *
 * 数据格式：温度 16bit -> T = 175 * raw / 65536 - 45
 *           湿度 16bit -> RH = 100 * raw / 65536
 * 每 2 字节后跟 1 字节 CRC（多项式 0x31，初值 0xFF）。
 */

#include "bsp_shtc3.h"

#include "bsp_i2c.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "shtc3";

#define SHTC3_CMD_WAKEUP   0x3517
#define SHTC3_CMD_SLEEP    0xB098
#define SHTC3_CMD_SOFTRESET 0x805D
#define SHTC3_CMD_READ_ID  0xEFC8
/* 测量命令：T first / RH first，时钟拉伸(stretch)使能/禁止，共 4 种组合。
 * 这里用 clock stretching 版本，读回 6 字节后由发送停止位结束测量。 */
#define SHTC3_CMD_MEAS_T_RH_STRETCH 0x7CA2

#define SHTC3_CRC_POLY     0x31

static i2c_master_dev_handle_t s_dev = NULL;
static bool s_ok = false;

/* -------------------------------------------------------------------------- */
static uint8_t shtc3_crc(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ SHTC3_CRC_POLY) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

static esp_err_t shtc3_send_cmd(uint16_t cmd)
{
    const uint8_t buf[2] = { (uint8_t)(cmd >> 8), (uint8_t)(cmd & 0xFF) };
    return i2c_master_transmit(s_dev, buf, 2, pdMS_TO_TICKS(100));
}

/* -------------------------------------------------------------------------- */
esp_err_t bsp_shtc3_init(void)
{
    if (s_dev != NULL) {
        return ESP_OK;
    }

    esp_err_t err = bsp_i2c_add_device(BSP_SHTC3_ADDR, BSP_I2C_FREQ_HZ, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "挂载设备失败: %s", esp_err_to_name(err));
        return err;
    }

    /* 唤醒 → 软复位 → 再唤醒（datasheet 推荐的初始化顺序） */
    if ((err = shtc3_send_cmd(SHTC3_CMD_WAKEUP)) != ESP_OK) {
        ESP_LOGE(TAG, "唤醒失败: %s", esp_err_to_name(err));
        goto fail;
    }
    vTaskDelay(pdMS_TO_TICKS(50));

    if ((err = shtc3_send_cmd(SHTC3_CMD_SOFTRESET)) != ESP_OK) {
        ESP_LOGE(TAG, "软复位失败: %s", esp_err_to_name(err));
        goto fail;
    }
    vTaskDelay(pdMS_TO_TICKS(30));

    /* 读 ID 自检：按 Sensirion SHTC3 手册，有效 ID 满足 (raw & 0x083F) == 0x0807 */
    if ((err = shtc3_send_cmd(SHTC3_CMD_WAKEUP)) != ESP_OK) {
        goto fail;
    }
    vTaskDelay(pdMS_TO_TICKS(20));

    uint8_t id[3] = {0};
    const uint8_t cmd[2] = { (uint8_t)(SHTC3_CMD_READ_ID >> 8), (uint8_t)(SHTC3_CMD_READ_ID & 0xFF) };
    err = i2c_master_transmit_receive(s_dev, cmd, 2, id, 3, 100);
    if (err == ESP_OK && shtc3_crc(id, 2) == id[2]) {
        const uint16_t raw = (uint16_t)((id[0] << 8) | id[1]);
        s_ok = ((raw & 0x083Fu) == 0x0807u);
        ESP_LOGI(TAG, "ID=0x%04X (mask 0x083F == 0x0807 → %s)", raw, s_ok ? "OK" : "不匹配");
    } else {
        ESP_LOGW(TAG, "ID 读取/校验失败: %s", esp_err_to_name(err));
        s_ok = false;
    }

    /* 保持唤醒状态，等第一次测量；空闲时由 read() 负责休眠 */
    return ESP_OK;

fail:
    if (s_dev != NULL) {
        (void)i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    s_ok = false;
    return err;
}

bool bsp_shtc3_is_ok(void)
{
    return s_ok;
}

esp_err_t bsp_shtc3_read(float *out_temp_c, float *out_rh)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err;

    if ((err = shtc3_send_cmd(SHTC3_CMD_WAKEUP)) != ESP_OK) {
        s_ok = false;
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(2));

    if ((err = shtc3_send_cmd(SHTC3_CMD_MEAS_T_RH_STRETCH)) != ESP_OK) {
        ESP_LOGW(TAG, "启动测量失败: %s", esp_err_to_name(err));
        s_ok = false;
        goto sleep;
    }

    /* 时钟拉伸模式下芯片会持续拉住 SCL 直到转换完成（约 12.1ms），
     * 随后一次读回 6 字节。这里留一点余量即可。 */
    vTaskDelay(pdMS_TO_TICKS(15));

    uint8_t raw[6] = {0};
    err = i2c_master_receive(s_dev, raw, sizeof(raw), pdMS_TO_TICKS(100));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "读取失败: %s", esp_err_to_name(err));
        s_ok = false;
        goto sleep;
    }
    if (shtc3_crc(&raw[0], 2) != raw[2] || shtc3_crc(&raw[3], 2) != raw[5]) {
        ESP_LOGW(TAG, "CRC 校验失败");
        s_ok = false;
        err = ESP_ERR_INVALID_CRC;
        goto sleep;
    }

    {
        const uint16_t raw_t = (uint16_t)((raw[0] << 8) | raw[1]);
        const uint16_t raw_h = (uint16_t)((raw[3] << 8) | raw[4]);

        if (out_temp_c) {
            *out_temp_c = 175.0f * (float)raw_t / 65536.0f - 45.0f + BSP_SHTC3_TEMP_OFFSET;
        }
        if (out_rh) {
            float rh = 100.0f * (float)raw_h / 65536.0f;
            if (rh < 0.0f)   rh = 0.0f;
            if (rh > 100.0f) rh = 100.0f;
            *out_rh = rh;
        }
    }
    s_ok = true;
    err = ESP_OK;

sleep:
    (void)shtc3_send_cmd(SHTC3_CMD_SLEEP);
    return err;
}
