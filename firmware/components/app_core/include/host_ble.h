#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HOST_BLE_NUS_SERVICE_UUID "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define HOST_BLE_NUS_RX_UUID      "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
#define HOST_BLE_NUS_TX_UUID      "6e400003-b5a3-f393-e0a9-e50e24dcca9e"

/** 在 Bluedroid 和 GAP 初始化完成后注册主机 GATT 服务。 */
esp_err_t host_ble_start(void);

#ifdef __cplusplus
}
#endif
