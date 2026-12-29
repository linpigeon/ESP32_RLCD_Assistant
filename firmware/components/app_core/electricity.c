/**
 * @file electricity.c
 * @brief 电费 MQTT：兼容定时报告，并实现 command/response 主动查询。
 *
 * 主动查询流程：先订阅 response，再以 QoS 1 发布 command；按 requestId
 * 关联响应并对重复响应去重。10 秒无响应时使用同一 requestId/payload 重试，
 * 最多重试 2 次。失败响应和超时都保留最后一次有效余额。
 */

#include "electricity.h"

#include <stdio.h>
#include <string.h>

#include "app_state.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "net_config.h"
#include "net_services.h"
#include "proactive_alert.h"

static const char *TAG = "elec";

#define ELEC_TASK_STACK_BYTES   8192
#define ELEC_TASK_PRIO          3
#define ELEC_TASK_CORE          0

#define ELEC_CONNECT_TIMEOUT_MS 8000
#define ELEC_SUBSCRIBE_TIMEOUT_MS 5000
#define ELEC_PUBLISH_TIMEOUT_MS 3000
#define ELEC_PING_INTERVAL_MS   25000
#define ELEC_RX_TIMEOUT_MS      90000
#define ELEC_RECONNECT_MIN_S    5
#define ELEC_RECONNECT_MAX_S    30
#define ELEC_RESPONSE_TIMEOUT_MS 10000
#define ELEC_MAX_RETRIES        2
#define ELEC_REQUEST_ID_LEN     40
#define ELEC_QUERY_PAYLOAD_LEN  192

static app_config_t s_own_cfg;
static mqtt_config_t s_mqtt;
static volatile bool s_reconfig_req;

static bool s_pending;
static char s_request_id[ELEC_REQUEST_ID_LEN];
static char s_query_payload[ELEC_QUERY_PAYLOAD_LEN];
static int64_t s_attempt_ms;
static int64_t s_first_attempt_ms;
static uint8_t s_retry_count;
static uint16_t s_publish_id;
static bool s_publish_ack_seen;
static int64_t s_next_query_ms;

static void clear_pending(void)
{
    s_pending = false;
    s_request_id[0] = '\0';
    s_query_payload[0] = '\0';
    s_attempt_ms = 0;
    s_first_attempt_ms = 0;
    s_retry_count = 0;
    s_publish_id = 0;
    s_publish_ack_seen = false;
}

static void finish_query(void)
{
    clear_pending();
    s_next_query_ms = esp_timer_get_time() / 1000 +
                      (int64_t)s_own_cfg.mqtt_query_interval_min * 60000;
}

static const char *status_text(const char *status)
{
    if (status == NULL || status[0] == '\0') {
        return NULL;
    }
    if (strcmp(status, "normal") == 0) {
        return "正常";
    }
    if (strcmp(status, "warning") == 0) {
        return "余额不足";
    }
    if (strcmp(status, "overdue") == 0) {
        return "已欠费";
    }
    if (strcmp(status, "abnormal") == 0) {
        return "异常";
    }
    return status;
}

static bool alert_matches_room(const cJSON *item, const char *room_verify, const char *room_name)
{
    if (item == NULL) {
        return false;
    }
    const bool has_verify = (room_verify != NULL && room_verify[0] != '\0');
    const bool has_name = (room_name != NULL && room_name[0] != '\0');
    if (cJSON_IsString(item) && item->valuestring != NULL) {
        if (has_verify && strstr(item->valuestring, room_verify) != NULL) return true;
        if (has_name && strstr(item->valuestring, room_name) != NULL) return true;
        return (!has_verify && !has_name);
    }
    if (!cJSON_IsObject(item)) {
        return false;
    }
    const cJSON *jv = cJSON_GetObjectItemCaseSensitive(item, "roomVerify");
    if (cJSON_IsString(jv) && jv->valuestring != NULL && jv->valuestring[0] != '\0') {
        return has_verify && strcmp(jv->valuestring, room_verify) == 0;
    }
    static const char *const kNameKeys[] = { "name", "roomName", "room" };
    for (size_t i = 0; i < sizeof(kNameKeys) / sizeof(kNameKeys[0]); i++) {
        const cJSON *jn = cJSON_GetObjectItemCaseSensitive(item, kNameKeys[i]);
        if (cJSON_IsString(jn) && jn->valuestring != NULL && jn->valuestring[0] != '\0') {
            if (has_name && (strcmp(jn->valuestring, room_name) == 0 ||
                             strstr(jn->valuestring, room_name) != NULL ||
                             strstr(room_name, jn->valuestring) != NULL)) {
                return true;
            }
            if (has_verify && strstr(jn->valuestring, room_verify) != NULL) {
                return true;
            }
            return false;
        }
    }
    return false;
}

static bool extract_room(const cJSON *root, app_elec_t *e)
{
    const cJSON *rooms = cJSON_GetObjectItemCaseSensitive(root, "rooms");
    const cJSON *room = cJSON_IsArray(rooms) ? cJSON_GetArrayItem(rooms, 0) : NULL;
    if (!cJSON_IsObject(room)) {
        return false;
    }

    memset(e, 0, sizeof(*e));
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(room, "name");
    if (cJSON_IsString(j) && j->valuestring != NULL) {
        (void)strlcpy(e->room, j->valuestring, sizeof(e->room));
    }
    const cJSON *jrv = cJSON_GetObjectItemCaseSensitive(room, "roomVerify");
    const char *room_verify = (cJSON_IsString(jrv) && jrv->valuestring != NULL) ? jrv->valuestring : "";

    const cJSON *balance = cJSON_GetObjectItemCaseSensitive(room, "balance");
    const cJSON *usage = cJSON_GetObjectItemCaseSensitive(room, "usage");
    if (!cJSON_IsNumber(balance) || !cJSON_IsNumber(usage)) {
        return false;
    }
    e->balance = (float)balance->valuedouble;
    e->usage = (float)usage->valuedouble;

    j = cJSON_GetObjectItemCaseSensitive(room, "status");
    if (cJSON_IsString(j) && j->valuestring != NULL) {
        (void)strlcpy(e->status, j->valuestring, sizeof(e->status));
    } else {
        (void)strlcpy(e->status, "normal", sizeof(e->status));
    }

    /* 仅统计归属于 rooms[0] 本房间的 lowBalanceAlerts，避免多房间报文中隔壁低余额误报 */
    const cJSON *alerts = cJSON_GetObjectItemCaseSensitive(root, "lowBalanceAlerts");
    if (cJSON_IsArray(alerts)) {
        uint16_t matched = 0;
        const cJSON *el = NULL;
        cJSON_ArrayForEach(el, alerts) {
            if (alert_matches_room(el, room_verify, e->room)) {
                matched++;
            }
        }
        e->alert_count = (uint8_t)((matched > 255U) ? 255U : matched);
    }
    /* 统一以本地可配阈值（proactive.elec_low_kwh）判断低电费，
     * 避免上游 MQTT 定时报文自身 40 度预警导致状态栏和语音告警误触发 */
    const float low_thresh = (float)proactive_alert_get_elec_low_kwh();
    e->low = (e->balance <= low_thresh);
    return true;
}

static void commit_room(const app_elec_t *e, const char *source)
{
    app_state_elec_commit(e);
    const int cents = (int)(e->balance * 100.0f + (e->balance >= 0.0f ? 0.5f : -0.5f));
    const int abs_cents = (cents < 0) ? -cents : cents;
    ESP_LOGI(TAG, "%s电费: %s 余额 %s%d.%02d，状态 %s，告警 %u 条",
             source, e->room[0] ? e->room : "(未命名)",
             (cents < 0) ? "-" : "", abs_cents / 100, abs_cents % 100,
             status_text(e->status) ? status_text(e->status) : "?",
             (unsigned)e->alert_count);
}

static void on_message(const char *topic, const uint8_t *payload, int len, void *user)
{
    (void)user;
    cJSON *root = cJSON_ParseWithLength((const char *)payload, (size_t)len);
    if (root == NULL) {
        ESP_LOGW(TAG, "JSON 解析失败（%d 字节）", len);
        return;
    }

    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    const char *type_text = cJSON_IsString(type) ? type->valuestring : "";
    if (strcmp(type_text, "electricity_report") == 0 &&
        strcmp(topic, s_own_cfg.mqtt_topic) == 0) {
        app_elec_t e;
        if (extract_room(root, &e)) {
            commit_room(&e, "定时");
        } else {
            ESP_LOGW(TAG, "定时报告没有有效 rooms[]");
        }
        cJSON_Delete(root);
        return;
    }

    if (strcmp(type_text, "electricity_response") != 0 ||
        strcmp(topic, s_mqtt.topic) != 0) {
        ESP_LOGD(TAG, "忽略非目标电费报文（type=%s）", type_text[0] ? type_text : "?");
        cJSON_Delete(root);
        return;
    }

    const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "requestId");
    if (!s_pending || !cJSON_IsString(id) || strcmp(id->valuestring, s_request_id) != 0) {
        ESP_LOGD(TAG, "忽略迟来或重复的查询响应");
        cJSON_Delete(root);
        return;
    }

    const cJSON *success = cJSON_GetObjectItemCaseSensitive(root, "success");
    if (cJSON_IsTrue(success)) {
        app_elec_t e;
        if (extract_room(root, &e)) {
            commit_room(&e, "查询");
            app_state_svc(APP_SVC_MQTT, true,
                          (uint32_t)(esp_timer_get_time() / 1000 - s_first_attempt_ms), 0, NULL);
        } else {
            ESP_LOGW(TAG, "查询成功响应没有有效 rooms[]");
            app_state_svc(APP_SVC_MQTT, false, 0, ESP_FAIL, "查询响应缺少有效房间");
        }
    } else {
        const cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(error, "code");
        char safe_code[48] = "query_failed";
        if (cJSON_IsString(code) && code->valuestring != NULL && code->valuestring[0] != '\0') {
            size_t j = 0;
            for (size_t i = 0; code->valuestring[i] != '\0' && j + 1 < sizeof(safe_code); i++) {
                const unsigned char ch = (unsigned char)code->valuestring[i];
                if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.') {
                    safe_code[j++] = (char)ch;
                }
            }
            if (j > 0) {
                safe_code[j] = '\0';
            }
        }
        ESP_LOGW(TAG, "电费查询失败: %s", safe_code);
        app_state_svc(APP_SVC_MQTT, false, 0, ESP_FAIL, safe_code);
    }
    finish_query();
    cJSON_Delete(root);
}

static void elec_build_config(void)
{
    (void)net_config_snapshot(&s_own_cfg);
    s_mqtt.host  = s_own_cfg.mqtt_host;
    s_mqtt.port  = s_own_cfg.mqtt_port;
    s_mqtt.topic = s_own_cfg.mqtt_response_topic;
    s_mqtt.user  = s_own_cfg.mqtt_user;
    s_mqtt.pass  = s_own_cfg.mqtt_pass;
    s_mqtt.client_id = "RLCD-Elec";
    s_mqtt.keepalive_s = 60;
}

static const char *mqtt_err_text(esp_err_t err)
{
    switch (err) {
    case ESP_OK:                 return "";
    case ESP_ERR_INVALID_ARG:    return "地址或主题为空";
    case ESP_ERR_INVALID_STATE:  return "客户端状态错误";
    case ESP_ERR_TIMEOUT:        return "连接超时（端口不通或被挡）";
    case ESP_ERR_NOT_FOUND:      return "域名解析失败";
    case ESP_ERR_NO_MEM:         return "内存不足";
    default:                     return "broker 拒绝或连接被重置";
    }
}

void electricity_reconfigure(void)
{
    s_reconfig_req = true;
}

static void elec_sleep_ms(int ms)
{
    for (int slept = 0; slept < ms; slept += 500) {
        if (s_reconfig_req) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

static esp_err_t query_send(mqtt_client_t *client, bool new_request)
{
    const int64_t now = esp_timer_get_time() / 1000;
    if (new_request) {
        clear_pending();
        (void)snprintf(s_request_id, sizeof(s_request_id), "esp32-%08lx",
                       (unsigned long)esp_random());
        (void)snprintf(s_query_payload, sizeof(s_query_payload),
                       "{\"cmd\":\"query\",\"requestId\":\"%s\"}", s_request_id);
        s_first_attempt_ms = now;
    }

    uint16_t packet_id = 0;
    const esp_err_t err = mqtt_client_publish(client, s_own_cfg.mqtt_command_topic,
                                               s_query_payload, strlen(s_query_payload),
                                               ELEC_PUBLISH_TIMEOUT_MS, &packet_id);
    if (err != ESP_OK) {
        return err;
    }
    s_pending = true;
    s_publish_id = packet_id;
    s_publish_ack_seen = false;
    s_attempt_ms = now;
    if (!new_request) {
        s_retry_count++;
    }
    ESP_LOGI(TAG, "已发布电费查询 %s（第 %u 次）", s_request_id,
             (unsigned)(s_retry_count + 1));
    return ESP_OK;
}

static void query_tick(mqtt_client_t *client)
{
    const int64_t now = esp_timer_get_time() / 1000;
    if (!s_pending) {
        if (now >= s_next_query_ms) {
            const esp_err_t err = query_send(client, true);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "查询发布失败: %s", esp_err_to_name(err));
                clear_pending();
                s_next_query_ms = now + 30000;
            }
        }
        return;
    }

    if (!s_publish_ack_seen && mqtt_client_puback_received(client, s_publish_id)) {
        s_publish_ack_seen = true;
        ESP_LOGD(TAG, "查询 %s 已收到 PUBACK", s_request_id);
    }
    if (now - s_attempt_ms < ELEC_RESPONSE_TIMEOUT_MS) {
        return;
    }
    if (s_retry_count < ELEC_MAX_RETRIES) {
        ESP_LOGW(TAG, "查询 %s 响应超时，使用同一指令重试", s_request_id);
        const esp_err_t err = query_send(client, false);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "重试发布失败: %s", esp_err_to_name(err));
            app_state_svc(APP_SVC_MQTT, false, 0, (int)err, "查询重试发布失败");
            finish_query();
        }
        return;
    }

    ESP_LOGW(TAG, "查询 %s 多次无响应，保留上次余额", s_request_id);
    app_state_svc(APP_SVC_MQTT, false, 0, ESP_ERR_TIMEOUT, "查询响应超时");
    finish_query();
}

static void elec_task(void *arg)
{
    (void)arg;
    mqtt_client_t *client = mqtt_client_new();
    if (client == NULL) {
        ESP_LOGE(TAG, "mqtt_client_new 失败，电费功能不可用");
        vTaskDelete(NULL);
        return;
    }

    elec_build_config();
    ESP_LOGI(TAG, "电费查询: mqtt://%s:%u command=%s response=%s",
             s_mqtt.host, (unsigned)s_mqtt.port,
             s_own_cfg.mqtt_command_topic, s_own_cfg.mqtt_response_topic);
    int backoff_s = ELEC_RECONNECT_MIN_S;

    for (;;) {
        if (s_reconfig_req) {
            s_reconfig_req = false;
            mqtt_client_close(client);
            app_state_elec_link(false);
            clear_pending();
            elec_build_config();
            ESP_LOGI(TAG, "MQTT 配置已更新，准备重连");
            backoff_s = ELEC_RECONNECT_MIN_S;
        }

        if (!net_is_connected()) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        const int64_t t_conn = esp_timer_get_time() / 1000;
        esp_err_t err = mqtt_client_connect(client, &s_mqtt, ELEC_CONNECT_TIMEOUT_MS);
        if (err == ESP_OK && strcmp(s_own_cfg.mqtt_topic, s_mqtt.topic) != 0) {
            err = mqtt_client_subscribe(client, s_own_cfg.mqtt_topic, ELEC_SUBSCRIBE_TIMEOUT_MS);
        }
        if (err != ESP_OK) {
            app_state_svc(APP_SVC_MQTT, false, 0, (int)err, mqtt_err_text(err));
            ESP_LOGW(TAG, "连接/订阅失败(%s)，%d 秒后重试", mqtt_err_text(err), backoff_s);
            mqtt_client_close(client);
            elec_sleep_ms(backoff_s * 1000);
            backoff_s = (backoff_s * 2 > ELEC_RECONNECT_MAX_S) ? ELEC_RECONNECT_MAX_S
                                                               : backoff_s * 2;
            continue;
        }

        backoff_s = ELEC_RECONNECT_MIN_S;
        clear_pending();
        s_next_query_ms = 0;
        app_state_elec_link(true);
        app_state_svc(APP_SVC_MQTT, true,
                      (uint32_t)(esp_timer_get_time() / 1000 - t_conn), 0, NULL);
        int64_t last_ping_ms = esp_timer_get_time() / 1000;

        for (;;) {
            err = mqtt_client_poll(client, 1000, on_message, NULL);
            if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
                ESP_LOGW(TAG, "收包出错 (%s)，准备重连", esp_err_to_name(err));
                break;
            }
            if (!net_is_connected() || s_reconfig_req) {
                break;
            }

            const int64_t now = esp_timer_get_time() / 1000;
            query_tick(client);
            if (now - last_ping_ms >= ELEC_PING_INTERVAL_MS) {
                last_ping_ms = now;
                if (mqtt_client_ping(client) != ESP_OK) {
                    ESP_LOGW(TAG, "PING 发送失败，准备重连");
                    break;
                }
            }
            if (now - mqtt_client_last_rx_ms(client) > ELEC_RX_TIMEOUT_MS) {
                ESP_LOGW(TAG, "超过 %d 秒没收到任何报文，重连", ELEC_RX_TIMEOUT_MS / 1000);
                break;
            }
        }

        clear_pending();
        app_state_elec_link(false);
        app_state_svc(APP_SVC_MQTT, false, 0, 0, "连接断开，重连中");
        mqtt_client_close(client);
        elec_sleep_ms(2000);
    }
}

esp_err_t electricity_start(void)
{
    if (xTaskCreatePinnedToCore(elec_task, "elec", ELEC_TASK_STACK_BYTES, NULL,
                                ELEC_TASK_PRIO, NULL, ELEC_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "创建电费任务失败");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
