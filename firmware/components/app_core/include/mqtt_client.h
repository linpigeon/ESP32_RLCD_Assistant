/**
 * @file mqtt_client.h
 * @brief 极简 MQTT 3.1.1 客户端（多主题订阅 + QoS 1 发布）。
 *
 * 支持范围：
 *   · MQTT 3.1.1，明文 TCP，不支持 TLS / WebSocket
 *   · QoS 0 / 1 的 PUBLISH 接收，QoS 1 会回 PUBACK
 *   · QoS 1 发布；PUBACK 由 poll() 异步确认，不阻塞等待
 *   · 不做遗嘱、retained、QoS 2
 *
 * 所有函数由同一个任务串行调用，内部无锁。connect() 完成首个主题订阅；
 * 其它主题用 mqtt_client_subscribe() 追加。单包上限 MQTT_MAX_PACKET。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MQTT_MAX_PACKET     8192
#define MQTT_TOPIC_MAX      96
#define MQTT_CLIENT_ID_MAX  40

/** 连接参数。字符串在 connect() 期间被读取，之后不再引用。 */
typedef struct {
    const char *host;
    uint16_t    port;
    const char *client_id;
    const char *user;
    const char *pass;
    const char *topic;
    uint16_t    keepalive_s;
} mqtt_config_t;

/** 收到 PUBLISH 时的回调；payload 不保证以 '\0' 结尾，长度看 len。 */
typedef void (*mqtt_msg_cb_t)(const char *topic, const uint8_t *payload, int len, void *user);

typedef struct mqtt_client mqtt_client_t;

mqtt_client_t *mqtt_client_new(void);
void mqtt_client_free(mqtt_client_t *c);

/** 连接、完成 CONNACK，并订阅 cfg->topic（QoS 1）。 */
esp_err_t mqtt_client_connect(mqtt_client_t *c, const mqtt_config_t *cfg, int timeout_ms);

/** 追加订阅一个主题（QoS 1），用于连接后、发布查询前。 */
esp_err_t mqtt_client_subscribe(mqtt_client_t *c, const char *topic, int timeout_ms);

/**
 * 发布一条 QoS 1、非 retained 消息。
 * 返回 ESP_OK 只表示报文已发出；随后必须继续 poll()，并用
 * mqtt_client_puback_received() 检查 broker 的 PUBACK。
 */
esp_err_t mqtt_client_publish(mqtt_client_t *c, const char *topic,
                              const void *payload, size_t len,
                              int timeout_ms, uint16_t *out_packet_id);

/** 检查指定发布包是否已收到 PUBACK。 */
bool mqtt_client_puback_received(const mqtt_client_t *c, uint16_t packet_id);

/** 处理一次网络事件；ESP_ERR_TIMEOUT 表示这段时间没有包。 */
esp_err_t mqtt_client_poll(mqtt_client_t *c, int timeout_ms,
                           mqtt_msg_cb_t cb, void *user);

esp_err_t mqtt_client_ping(mqtt_client_t *c);
void mqtt_client_close(mqtt_client_t *c);
int64_t mqtt_client_last_rx_ms(const mqtt_client_t *c);

#ifdef __cplusplus
}
#endif
