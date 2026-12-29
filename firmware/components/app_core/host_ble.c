#include "host_ble.h"

#include <string.h>

#include "app_state.h"
#include "esp_gap_ble_api.h"
#include "esp_gatt_common_api.h"
#include "esp_gatts_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host_protocol.h"

#define HOST_BLE_WORKER_STACK 8192
#define HOST_BLE_QUEUE_LEN    4

typedef struct {
    uint16_t conn_id;
    uint16_t len;
    uint8_t  data[HOST_PACKET_MAX_SIZE];
} host_ble_rx_t;

static const char *TAG = "host_ble";
static bool s_started;
static volatile bool s_ready;
static volatile bool s_notify;
static uint8_t s_state;
static volatile esp_gatt_if_t s_gatts_if = ESP_GATT_IF_NONE;
static uint16_t s_service_handle;
static uint16_t s_rx_handle;
static uint16_t s_tx_handle;
static uint16_t s_cccd_handle;
static volatile uint16_t s_conn_id = 0xffff;
static QueueHandle_t s_rx_queue;
static TaskHandle_t s_rx_task;

static uint8_t s_service_uuid[16] = {
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e,
};
static uint8_t s_rx_uuid[16] = {
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e,
};
static uint8_t s_tx_uuid[16] = {
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e,
};

static esp_ble_adv_params_t s_adv_params = {
    .adv_int_min = 0x00A0,
    .adv_int_max = 0x00F0,
    .adv_type = ADV_TYPE_IND,
    .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
    .channel_map = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

static void write_le32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static void send_ack(uint16_t conn_id, uint32_t seq, uint8_t status)
{
    if (!s_notify || conn_id == 0xffff || conn_id != s_conn_id || !s_ready) {
        return;
    }
    uint8_t ack[HOST_PACKET_ACK_SIZE] = { 'E', 'A', 'K', '1' };
    write_le32(ack + 4, seq);
    ack[8] = status;
    (void)esp_ble_gatts_send_indicate(s_gatts_if, conn_id, s_tx_handle,
                                      sizeof(ack), ack, false);
}

/** 独立工作任务：避免在仅 3072 B 栈的 Bluedroid BTC_TASK 上跑 HMAC 与 cJSON。 */
static void host_ble_worker(void *arg)
{
    (void)arg;
    for (;;) {
        host_ble_rx_t *item = NULL;
        if (xQueueReceive(s_rx_queue, &item, portMAX_DELAY) != pdTRUE || item == NULL) {
            continue;
        }
        uint8_t status = HOST_STATUS_BAD_REQUEST;
        uint32_t seq = 0;
        (void)host_protocol_handle_packet(item->data, item->len, &status, &seq);
        send_ack(item->conn_id, seq, status);
        heap_caps_free(item);
    }
}

static void host_gatts_cb(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if,
                          esp_ble_gatts_cb_param_t *param)
{
    switch (event) {
    case ESP_GATTS_REG_EVT: {
        if (param->reg.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "GATT 注册失败: %d", param->reg.status);
            return;
        }
        s_gatts_if = gatts_if;
        esp_gatt_srvc_id_t service = {
            .is_primary = true,
            .id.inst_id = 0,
            .id.uuid.len = ESP_UUID_LEN_128,
        };
        memcpy(service.id.uuid.uuid.uuid128, s_service_uuid, sizeof(s_service_uuid));
        (void)esp_ble_gatts_create_service(gatts_if, &service, 8);
        break;
    }
    case ESP_GATTS_CREATE_EVT: {
        if (param->create.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "创建 GATT 服务失败: %d", param->create.status);
            return;
        }
        s_service_handle = param->create.service_handle;
        (void)esp_ble_gatts_start_service(s_service_handle);
        esp_bt_uuid_t uuid = { .len = ESP_UUID_LEN_128 };
        memcpy(uuid.uuid.uuid128, s_rx_uuid, sizeof(s_rx_uuid));
        (void)esp_ble_gatts_add_char(s_service_handle, &uuid, ESP_GATT_PERM_WRITE,
                                     ESP_GATT_CHAR_PROP_BIT_WRITE | ESP_GATT_CHAR_PROP_BIT_WRITE_NR,
                                     NULL, NULL);
        break;
    }
    case ESP_GATTS_ADD_CHAR_EVT: {
        if (param->add_char.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "添加 GATT 特征失败: %d", param->add_char.status);
            return;
        }
        if (s_state == 0) {
            s_state = 1;
            s_rx_handle = param->add_char.attr_handle;
            esp_bt_uuid_t uuid = { .len = ESP_UUID_LEN_128 };
            memcpy(uuid.uuid.uuid128, s_tx_uuid, sizeof(s_tx_uuid));
            (void)esp_ble_gatts_add_char(s_service_handle, &uuid, 0,
                                         ESP_GATT_CHAR_PROP_BIT_NOTIFY, NULL, NULL);
        } else if (s_state == 1) {
            s_state = 2;
            s_tx_handle = param->add_char.attr_handle;
            esp_bt_uuid_t uuid = {
                .len = ESP_UUID_LEN_16,
                .uuid.uuid16 = ESP_GATT_UUID_CHAR_CLIENT_CONFIG,
            };
            (void)esp_ble_gatts_add_char_descr(s_service_handle, &uuid,
                                               ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
                                               NULL, NULL);
        }
        break;
    }
    case ESP_GATTS_ADD_CHAR_DESCR_EVT:
        if (param->add_char_descr.status == ESP_GATT_OK) {
            s_cccd_handle = param->add_char_descr.attr_handle;
            s_ready = true;
            ESP_LOGI(TAG, "主机 BLE GATT 服务就绪（NUS RX/TX）");
        }
        break;
    case ESP_GATTS_WRITE_EVT: {
        const uint16_t handle = param->write.handle;
        if (handle == s_rx_handle) {
            esp_gatt_status_t gatt_status = ESP_GATT_OK;
            if (param->write.is_prep) {
                gatt_status = ESP_GATT_REQ_NOT_SUPPORTED;
            } else if (param->write.value == NULL || param->write.len == 0 ||
                       param->write.len > HOST_PACKET_MAX_SIZE) {
                gatt_status = ESP_GATT_INVALID_ATTR_LEN;
            } else if (s_rx_queue == NULL) {
                send_ack(param->write.conn_id, 0, HOST_STATUS_BUSY);
            } else {
                host_ble_rx_t *item = heap_caps_malloc(sizeof(*item), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (item == NULL) {
                    item = heap_caps_malloc(sizeof(*item), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                }
                if (item == NULL) {
                    send_ack(param->write.conn_id, 0, HOST_STATUS_BUSY);
                } else {
                    item->conn_id = param->write.conn_id;
                    item->len = param->write.len;
                    memcpy(item->data, param->write.value, param->write.len);
                    if (xQueueSend(s_rx_queue, &item, 0) != pdPASS) {
                        heap_caps_free(item);
                        send_ack(param->write.conn_id, 0, HOST_STATUS_BUSY);
                    }
                }
            }
            if (param->write.need_rsp) {
                (void)esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                                  param->write.trans_id, gatt_status, NULL);
            }
        } else {
            esp_gatt_status_t gatt_status = ESP_GATT_OK;
            if (handle == s_cccd_handle && param->write.value != NULL && param->write.len == 2) {
                s_notify = (param->write.value[0] & 1) != 0;
            } else if (handle != s_cccd_handle) {
                gatt_status = ESP_GATT_INVALID_HANDLE;
            } else {
                gatt_status = ESP_GATT_INVALID_ATTR_LEN;
            }
            if (param->write.need_rsp) {
                (void)esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                                  param->write.trans_id, gatt_status, NULL);
            }
        }
        break;
    }
    case ESP_GATTS_CONNECT_EVT:
        if (s_conn_id == 0xffff) {
            s_conn_id = param->connect.conn_id;
            s_notify = false;
            app_state_set_ble(false, 1);
            ESP_LOGI(TAG, "上位机 BLE 已连接");
        }
        break;
    case ESP_GATTS_DISCONNECT_EVT:
        if (s_conn_id != 0xffff && param->disconnect.conn_id == s_conn_id) {
            s_conn_id = 0xffff;
            s_notify = false;
            app_state_set_ble(true, 0);
            (void)esp_ble_gap_start_advertising(&s_adv_params);
            ESP_LOGI(TAG, "上位机 BLE 已断开，恢复广播");
        } else if (s_conn_id == 0xffff) {
            (void)esp_ble_gap_start_advertising(&s_adv_params);
        }
        break;
    case ESP_GATTS_MTU_EVT:
        ESP_LOGI(TAG, "BLE MTU 已协商: %u 字节", (unsigned)param->mtu.mtu);
        break;
    default:
        break;
    }
}

esp_err_t host_ble_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    if (s_rx_queue == NULL) {
        s_rx_queue = xQueueCreate(HOST_BLE_QUEUE_LEN, sizeof(host_ble_rx_t *));
        if (s_rx_queue == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_rx_task == NULL) {
        BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
            host_ble_worker, "ble_rx", HOST_BLE_WORKER_STACK, NULL, 4,
            &s_rx_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ok != pdPASS) {
            ok = xTaskCreatePinnedToCore(host_ble_worker, "ble_rx", HOST_BLE_WORKER_STACK,
                                         NULL, 4, &s_rx_task, 0);
        }
        if (ok != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    esp_err_t err = esp_ble_gatt_set_local_mtu(517);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "设置 BLE 本地 MTU(517) 失败: %s", esp_err_to_name(err));
    }
    err = esp_ble_gatts_register_callback(host_gatts_cb);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_ble_gatts_app_register(0);
    if (err != ESP_OK) {
        return err;
    }
    s_started = true;
    return ESP_OK;
}
