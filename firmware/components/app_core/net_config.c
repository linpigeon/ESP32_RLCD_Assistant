/**
 * @file net_config.c
 * @brief 运行期配置的 NVS 读写 + 一致快照。
 *
 * 并发模型：
 *   · s_io_mutex     串行化 NVS load/save/初始化（可能阻塞在 Flash 上）；
 *   · s_active_mutex 只保护内存里的 s_active 副本，持锁时间只有一次结构体拷贝。
 *
 * 读方永远通过 net_config_snapshot() 拿自己的副本，不会在保存配置时
 * 看到"前半段是新值、后半段是旧值"的混合状态。
 */

#include "net_config.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "cfg";

#define CFG_NVS_NS   "appcfg"
#define CFG_NVS_KEY  "cfg"

/* 当前生效配置的副本：load/save 成功后发布，供其它模块取快照。 */
static app_config_t s_active;
static bool         s_active_valid = false;

/* 静态互斥锁：不依赖堆，也不需要在 app_main 之前创建。 */
static StaticSemaphore_t s_io_mutex_buf;
static StaticSemaphore_t s_active_mutex_buf;
static SemaphoreHandle_t s_io_mutex = NULL;
static SemaphoreHandle_t s_active_mutex = NULL;
static portMUX_TYPE      s_lock_init_mux = portMUX_INITIALIZER_UNLOCKED;

static bool s_nvs_init_done = false;
static esp_err_t s_nvs_init_err = ESP_ERR_INVALID_STATE;

static void config_locks_init(void)
{
    if (s_io_mutex != NULL && s_active_mutex != NULL) {
        return;
    }
    portENTER_CRITICAL(&s_lock_init_mux);
    if (s_io_mutex == NULL) {
        s_io_mutex = xSemaphoreCreateMutexStatic(&s_io_mutex_buf);
    }
    if (s_active_mutex == NULL) {
        s_active_mutex = xSemaphoreCreateMutexStatic(&s_active_mutex_buf);
    }
    portEXIT_CRITICAL(&s_lock_init_mux);
}

/* -------------------------------------------------------------------------- */
static void copy_str(char *dst, size_t dst_len, const char *src)
{
    if (dst == NULL || dst_len == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    strncpy(dst, src, dst_len - 1);
    dst[dst_len - 1] = '\0';
}

void net_config_defaults(app_config_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->magic = APP_CONFIG_MAGIC;
    copy_str(out->wifi_ssid, sizeof(out->wifi_ssid), APP_WIFI_SSID_DEFAULT);
    copy_str(out->wifi_password, sizeof(out->wifi_password), APP_WIFI_PASSWORD_DEFAULT);
    copy_str(out->qweather_host, sizeof(out->qweather_host), APP_QWEATHER_HOST_DEFAULT);
    copy_str(out->qweather_key, sizeof(out->qweather_key), APP_QWEATHER_KEY_DEFAULT);
    copy_str(out->qweather_loc, sizeof(out->qweather_loc), APP_QWEATHER_LOC_DEFAULT);
    copy_str(out->qweather_city, sizeof(out->qweather_city), APP_QWEATHER_CITY_DEFAULT);
    out->weather_interval_min = 30;
    out->time_24h = 1;
    /* v2：服务地址默认值 */
    copy_str(out->mqtt_host, sizeof(out->mqtt_host), APP_ELEC_HOST_DEFAULT);
    out->mqtt_port = (uint16_t)APP_ELEC_PORT_DEFAULT;
    copy_str(out->mqtt_topic, sizeof(out->mqtt_topic), APP_ELEC_TOPIC_DEFAULT);
    copy_str(out->mqtt_user, sizeof(out->mqtt_user), APP_ELEC_USER_DEFAULT);
    copy_str(out->mqtt_pass, sizeof(out->mqtt_pass), APP_ELEC_PASS_DEFAULT);
    copy_str(out->mqtt_command_topic, sizeof(out->mqtt_command_topic), APP_ELEC_COMMAND_TOPIC_DEFAULT);
    copy_str(out->mqtt_response_topic, sizeof(out->mqtt_response_topic), APP_ELEC_RESPONSE_TOPIC_DEFAULT);
    out->mqtt_query_interval_min = APP_ELEC_QUERY_INTERVAL_DEFAULT;
    copy_str(out->ntp1, sizeof(out->ntp1), APP_SNTP_SERVER_1);
    copy_str(out->ntp2, sizeof(out->ntp2), APP_SNTP_SERVER_2);
    copy_str(out->ntp3, sizeof(out->ntp3), APP_SNTP_SERVER_3);
}

esp_err_t net_config_nvs_init(void)
{
    config_locks_init();
    if (s_io_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xSemaphoreTake(s_io_mutex, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_nvs_init_done) {
        xSemaphoreGive(s_io_mutex);
        return ESP_OK;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "默认 NVS 需要重新初始化 (%s)，执行擦除", esp_err_to_name(err));
        const esp_err_t erase_err = nvs_flash_erase();
        if (erase_err == ESP_OK) {
            err = nvs_flash_init();
        } else {
            ESP_LOGE(TAG, "擦除默认 NVS 失败: %s", esp_err_to_name(erase_err));
            err = erase_err;
        }
    }

    s_nvs_init_done = (err == ESP_OK);
    s_nvs_init_err = err;
    xSemaphoreGive(s_io_mutex);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "默认 NVS 初始化失败: %s（后续调用可重试）", esp_err_to_name(err));
    }
    return err;
}

/** 在 s_active_mutex 内发布一份完整配置；调用方不得持有 io 锁。 */
static void active_publish(const app_config_t *cfg)
{
    if (s_active_mutex == NULL) {
        return;
    }
    if (xSemaphoreTake(s_active_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_active = *cfg;
        s_active_valid = true;
        xSemaphoreGive(s_active_mutex);
    } else {
        ESP_LOGW(TAG, "配置发布锁超时，保留当前生效配置");
    }
}

esp_err_t net_config_snapshot(app_config_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    config_locks_init();

    app_config_t tmp;
    bool valid = false;
    if (s_active_mutex == NULL ||
        xSemaphoreTake(s_active_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        net_config_defaults(out);
        return ESP_ERR_TIMEOUT;
    }
    valid = s_active_valid;
    if (valid) {
        tmp = s_active;
    }
    xSemaphoreGive(s_active_mutex);

    if (valid) {
        *out = tmp;
        return ESP_OK;
    }
    net_config_defaults(out);
    return ESP_ERR_NOT_FOUND;
}

esp_err_t net_config_load(app_config_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    config_locks_init();
    const esp_err_t nerr = net_config_nvs_init();
    if (nerr != ESP_OK) {
        net_config_defaults(out);
        active_publish(out);
        ESP_LOGW(TAG, "NVS 不可用 (%s)，使用默认配置", esp_err_to_name(nerr));
        return ESP_ERR_NOT_FOUND;
    }

    app_config_t result;
    net_config_defaults(&result);

    app_config_t stored;
    net_config_defaults(&stored);
    size_t len = sizeof(stored);
    esp_err_t err;

    if (xSemaphoreTake(s_io_mutex, portMAX_DELAY) != pdTRUE) {
        net_config_defaults(out);
        active_publish(out);
        return ESP_ERR_TIMEOUT;
    }

    nvs_handle_t h;
    err = nvs_open(CFG_NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        err = nvs_get_blob(h, CFG_NVS_KEY, &stored, &len);
        nvs_close(h);
    }

    xSemaphoreGive(s_io_mutex);

    /* len <= sizeof：允许"旧固件存的短 blob"，缺的尾巴已经由 defaults 填好。
       len > sizeof：新固件存的结构体更大，当前固件读不懂，按无配置处理。 */
    if (err != ESP_OK || len < sizeof(uint32_t) || len > sizeof(stored) ||
        stored.magic != APP_CONFIG_MAGIC) {
        active_publish(&result);
        *out = result;
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "NVS 命名空间不存在，使用默认配置（SSID/Key 可能为空）");
        } else {
            ESP_LOGW(TAG, "配置无效或缺失，使用默认值 (err=%s len=%u)",
                     esp_err_to_name(err), (unsigned)len);
        }
        return ESP_ERR_NOT_FOUND;
    }

    result = stored;
    /* 兜底：NVS 里可能有空串，用默认值补齐可选项 */
    if (result.mqtt_host[0] == '\0') {
        copy_str(result.mqtt_host, sizeof(result.mqtt_host), APP_ELEC_HOST_DEFAULT);
    }
    if (result.mqtt_port == 0) {
        result.mqtt_port = (uint16_t)APP_ELEC_PORT_DEFAULT;
    }
    if (result.mqtt_topic[0] == '\0') {
        copy_str(result.mqtt_topic, sizeof(result.mqtt_topic), APP_ELEC_TOPIC_DEFAULT);
    }
    if (result.mqtt_command_topic[0] == '\0') {
        copy_str(result.mqtt_command_topic, sizeof(result.mqtt_command_topic), APP_ELEC_COMMAND_TOPIC_DEFAULT);
    }
    if (result.mqtt_response_topic[0] == '\0') {
        copy_str(result.mqtt_response_topic, sizeof(result.mqtt_response_topic), APP_ELEC_RESPONSE_TOPIC_DEFAULT);
    }
    if (result.mqtt_query_interval_min < 1 || result.mqtt_query_interval_min > 1440) {
        result.mqtt_query_interval_min = APP_ELEC_QUERY_INTERVAL_DEFAULT;
    }
    if (result.ntp1[0] == '\0') {
        copy_str(result.ntp1, sizeof(result.ntp1), APP_SNTP_SERVER_1);
    }
    if (result.qweather_host[0] == '\0') {
        copy_str(result.qweather_host, sizeof(result.qweather_host), APP_QWEATHER_HOST_DEFAULT);
    }
    if (result.qweather_loc[0] == '\0') {
        copy_str(result.qweather_loc, sizeof(result.qweather_loc), APP_QWEATHER_LOC_DEFAULT);
    }
    if (result.weather_interval_min < 5) {
        result.weather_interval_min = 30;
    }

    active_publish(&result);
    *out = result;

    ESP_LOGI(TAG, "配置已载入: ssid='%s' host='%s' loc='%s' 间隔=%u 分钟 24h=%d",
             result.wifi_ssid[0] ? result.wifi_ssid : "(空)",
             result.qweather_host, result.qweather_loc,
             result.weather_interval_min, result.time_24h);
    return ESP_OK;
}

esp_err_t net_config_save(const app_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    config_locks_init();
    const esp_err_t nerr = net_config_nvs_init();
    if (nerr != ESP_OK) {
        return nerr;
    }

    app_config_t tmp = *cfg;
    tmp.magic = APP_CONFIG_MAGIC;

    if (xSemaphoreTake(s_io_mutex, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(CFG_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, CFG_NVS_KEY, &tmp, sizeof(tmp));
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }

    /* 读回校验：只有确认 NVS 里存的就是这一份完整配置，才发布到内存。
     * 这样写失败 / 截断时旧配置保持生效，不会出现"内存新、Flash 旧"。 */
    if (err == ESP_OK) {
        nvs_handle_t vh;
        err = nvs_open(CFG_NVS_NS, NVS_READONLY, &vh);
        if (err == ESP_OK) {
            app_config_t check;
            size_t check_len = sizeof(check);
            err = nvs_get_blob(vh, CFG_NVS_KEY, &check, &check_len);
            if (err == ESP_OK &&
                (check_len != sizeof(tmp) || memcmp(&check, &tmp, sizeof(tmp)) != 0)) {
                ESP_LOGE(TAG, "配置读回不一致（写入 %u 字节，读回 %u 字节）",
                         (unsigned)sizeof(tmp), (unsigned)check_len);
                err = ESP_ERR_INVALID_STATE;
            }
            nvs_close(vh);
        }
    }

    xSemaphoreGive(s_io_mutex);

    if (err == ESP_OK) {
        active_publish(&tmp);
        ESP_LOGI(TAG, "配置已保存");
    } else {
        ESP_LOGE(TAG, "保存失败: %s（当前生效配置保持不变）", esp_err_to_name(err));
    }
    return err;
}
