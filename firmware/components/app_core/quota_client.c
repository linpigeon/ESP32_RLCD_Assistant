#include "quota_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_state.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "net_services.h"
#include "quota_config.h"

#define QUOTA_BODY_MAX   (16 * 1024)
#define QUOTA_HTTP_MS    12000

static const char *TAG = "quota";
static SemaphoreHandle_t s_cfg_mux;
static quota_config_t s_cfg;
static uint32_t s_cfg_gen;
static bool s_cfg_ready;
static bool s_refresh = true;
static int64_t s_next_ms;

static bool time_is_sane(void)
{
    return (int64_t)time(NULL) > 1700000000LL;
}

static double json_number(const cJSON *obj, const char *key, bool *ok)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(v)) {
        *ok = true;
        return v->valuedouble;
    }
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        char *end = NULL;
        const double value = strtod(v->valuestring, &end);
        if (end != NULL && end != v->valuestring && *end == '\0') {
            *ok = true;
            return value;
        }
    }
    *ok = false;
    return 0.0;
}

static int32_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int)doe - 719468;
}

static int64_t iso8601_to_unix(const char *text)
{
    int y = 0, mon = 0, d = 0, h = 0, min = 0, sec = 0;
    char sep = '\0';
    int consumed = 0;
    if (text == NULL || sscanf(text, "%4d-%2d-%2d%c%2d:%2d:%2d%n",
                               &y, &mon, &d, &sep, &h, &min, &sec, &consumed) != 7 ||
        (sep != 'T' && sep != 't') ||
        mon < 1 || mon > 12 || d < 1 || d > 31 ||
        h < 0 || h > 23 || min < 0 || min > 59 || sec < 0 || sec > 60) {
        return 0;
    }
    int offset_min = 0;
    const char *tz = text + consumed;
    if (*tz == '.') {
        tz++;
        while (*tz >= '0' && *tz <= '9') {
            tz++;
        }
    }
    if (*tz == '+' || *tz == '-') {
        int oh = 0, om = 0;
        if ((sscanf(tz + 1, "%2d:%2d", &oh, &om) == 2 ||
             sscanf(tz + 1, "%2d%2d", &oh, &om) == 2) &&
            oh >= 0 && oh <= 23 && om >= 0 && om <= 59) {
            offset_min = oh * 60 + om;
            if (*tz == '-') {
                offset_min = -offset_min;
            }
        }
    }
    return (int64_t)days_from_civil(y, mon, d) * 86400 +
           h * 3600 + min * 60 + sec - offset_min * 60;
}

static int64_t json_reset_time(const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(v)) {
        return iso8601_to_unix(v->valuestring);
    }
    if (cJSON_IsNumber(v)) {
        return (int64_t)v->valuedouble;
    }
    return 0;
}

static esp_err_t http_json_get(const char *url, const char *key, cJSON **out)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = QUOTA_HTTP_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
        .buffer_size = 2048,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    char auth[QUOTA_KEY_LEN + 8];
    (void)snprintf(auth, sizeof(auth), "Bearer %s", key);
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "Accept-Encoding", "identity");

    esp_err_t err = esp_http_client_open(client, 0);
    if (err == ESP_OK) {
        if (esp_http_client_fetch_headers(client) < 0) {
            err = ESP_FAIL;
        } else {
            const int status = esp_http_client_get_status_code(client);
            if (status != 200) {
                ESP_LOGW(TAG, "额度接口 HTTP %d", status);
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                return status == 401 || status == 403 ? ESP_ERR_INVALID_ARG : ESP_FAIL;
            }
        }
    }

    char *body = NULL;
    if (err == ESP_OK) {
        body = heap_caps_malloc(QUOTA_BODY_MAX + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (body == NULL) {
            body = heap_caps_malloc(QUOTA_BODY_MAX + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (body == NULL) {
            err = ESP_ERR_NO_MEM;
        }
    }
    size_t used = 0;
    if (err == ESP_OK) {
        for (;;) {
            if (used == QUOTA_BODY_MAX) {
                char extra = 0;
                const int probe = esp_http_client_read(client, &extra, 1);
                if (probe > 0) {
                    err = ESP_ERR_INVALID_SIZE;
                } else if (probe < 0 || !esp_http_client_is_complete_data_received(client)) {
                    err = ESP_FAIL;
                }
                break;
            }
            const int n = esp_http_client_read(client, body + used, QUOTA_BODY_MAX - used);
            if (n < 0) {
                err = ESP_FAIL;
                break;
            }
            if (n == 0) {
                if (!esp_http_client_is_complete_data_received(client)) {
                    err = ESP_FAIL;
                }
                break;
            }
            used += (size_t)n;
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (err != ESP_OK) {
        free(body);
        return err;
    }
    body[used] = '\0';
    *out = cJSON_ParseWithLength(body, used);
    free(body);
    return *out == NULL ? ESP_ERR_INVALID_ARG : ESP_OK;
}

static esp_err_t fetch_kimi_window(const char *url, const char *key,
                                   app_host_provider_t *month, app_host_provider_t *five_hour)
{
    cJSON *root = NULL;
    const esp_err_t err = http_json_get(url, key, &root);
    if (err != ESP_OK) {
        return err;
    }
    const cJSON *usages = cJSON_GetObjectItemCaseSensitive(root, "usages");
    const cJSON *monthly = cJSON_GetObjectItemCaseSensitive(usages, "limit_month_total");
    const cJSON *five = cJSON_GetObjectItemCaseSensitive(usages, "limit_5h");
    bool month_ok = false, five_ok = false;
    if (cJSON_IsObject(monthly)) {
        const double used = json_number(monthly, "used_ratio", &month_ok);
        if (month_ok && used >= 0.0 && used <= 1.0) {
            memset(month, 0, sizeof(*month));
            month->known = true;
            month->percent_valid = true;
            month->percent = (float)((1.0 - used) * 100.0);
            month->reset_at = json_reset_time(monthly, "reset_time");
            (void)snprintf(month->unit, sizeof(month->unit), "%%");
        } else {
            month_ok = false;
        }
    }
    if (cJSON_IsObject(five)) {
        const double used = json_number(five, "used_ratio", &five_ok);
        if (five_ok && used >= 0.0 && used <= 1.0) {
            memset(five_hour, 0, sizeof(*five_hour));
            five_hour->known = true;
            five_hour->percent_valid = true;
            five_hour->percent = (float)((1.0 - used) * 100.0);
            five_hour->reset_at = json_reset_time(five, "reset_time");
            (void)snprintf(five_hour->unit, sizeof(five_hour->unit), "%%");
        } else {
            five_ok = false;
        }
    }
    cJSON_Delete(root);
    return month_ok || five_ok ? ESP_OK : ESP_ERR_INVALID_ARG;
}

static esp_err_t fetch_deepseek(const char *url, const char *key,
                                app_host_provider_t *provider)
{
    cJSON *root = NULL;
    const esp_err_t err = http_json_get(url, key, &root);
    if (err != ESP_OK) {
        return err;
    }
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "balance_infos");
    const cJSON *selected = NULL;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, items) {
        if (cJSON_IsObject(item) && selected == NULL) {
            selected = item;
        }
        const cJSON *currency = cJSON_GetObjectItemCaseSensitive(item, "currency");
        if (cJSON_IsString(currency) && strcmp(currency->valuestring, "CNY") == 0) {
            selected = item;
            break;
        }
    }

    bool ok = false;
    if (selected != NULL) {
        const double balance = json_number(selected, "total_balance", &ok);
        if (ok && balance >= 0.0) {
            memset(provider, 0, sizeof(*provider));
            provider->known = true;
            provider->remaining = (float)balance;
            const cJSON *currency = cJSON_GetObjectItemCaseSensitive(selected, "currency");
            (void)snprintf(provider->unit, sizeof(provider->unit), "%s",
                           cJSON_IsString(currency) ? currency->valuestring : "CNY");
        } else {
            ok = false;
        }
    }
    cJSON_Delete(root);
    return ok ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t quota_client_init(void)
{
    if (s_cfg_mux == NULL) {
        s_cfg_mux = xSemaphoreCreateMutex();
    }
    (void)quota_config_init();
    quota_client_reload();
    return ESP_OK;
}

void quota_client_reload(void)
{
    quota_config_t tmp;
    (void)quota_config_load(&tmp);
    const bool empty = (tmp.kimi_key[0] == '\0' && tmp.deepseek_key[0] == '\0');
    if (s_cfg_mux != NULL && xSemaphoreTake(s_cfg_mux, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_cfg = tmp;
        s_cfg_gen++;
        s_cfg_ready = true;
        s_refresh = true;
        s_next_ms = 0;
        xSemaphoreGive(s_cfg_mux);
    } else if (s_cfg_mux == NULL) {
        s_cfg = tmp;
        s_cfg_gen++;
        s_cfg_ready = true;
        s_refresh = true;
        s_next_ms = 0;
    }
    if (empty) {
        app_state_quota_clear();
    }
}

void quota_client_refresh_now(void)
{
    if (s_cfg_mux != NULL && xSemaphoreTake(s_cfg_mux, pdMS_TO_TICKS(500)) == pdTRUE) {
        s_refresh = true;
        s_next_ms = 0;
        xSemaphoreGive(s_cfg_mux);
    }
}

void quota_client_tick(void)
{
    if (!net_is_connected() || !time_is_sane()) {
        return;
    }
    const int64_t now = esp_timer_get_time() / 1000;
    quota_config_t cfg;
    uint32_t gen = 0;
    bool should_run = false;
    if (s_cfg_mux == NULL || xSemaphoreTake(s_cfg_mux, pdMS_TO_TICKS(200)) != pdTRUE) {
        return;
    }
    if (s_cfg_ready && (s_refresh || now >= s_next_ms)) {
        cfg = s_cfg;
        gen = s_cfg_gen;
        s_refresh = false;
        if (cfg.kimi_key[0] == '\0' && cfg.deepseek_key[0] == '\0') {
            s_next_ms = now + 60000;
        } else {
            s_next_ms = now + (int64_t)cfg.interval_min * 60000LL;
            should_run = true;
        }
    }
    xSemaphoreGive(s_cfg_mux);
    if (!should_run) {
        return;
    }

    if (cfg.kimi_key[0] != '\0') {
        app_host_provider_t month = {0}, five = {0};
        const esp_err_t err = fetch_kimi_window(cfg.kimi_endpoint, cfg.kimi_key, &month, &five);
        if (err == ESP_OK) {
            if (month.known) {
                app_state_quota_provider_update(0, &month);
            }
            if (five.known) {
                app_state_quota_provider_update(1, &five);
            }
            ESP_LOGI(TAG, "Kimi 额度查询成功，月度 reset=%lld，5H reset=%lld",
                     (long long)month.reset_at, (long long)five.reset_at);
        } else {
            ESP_LOGW(TAG, "Kimi 额度查询失败: %s（保留上次结果）", esp_err_to_name(err));
        }
    }
    if (cfg.deepseek_key[0] != '\0') {
        app_host_provider_t provider = {0};
        const esp_err_t err = fetch_deepseek(cfg.deepseek_endpoint, cfg.deepseek_key, &provider);
        if (err == ESP_OK) {
            (void)gen;
            app_state_quota_provider_update(2, &provider);
            ESP_LOGI(TAG, "DeepSeek 余额 %.2f%s", (double)provider.remaining, provider.unit);
        } else {
            ESP_LOGW(TAG, "DeepSeek 余额查询失败: %s（保留上次结果）", esp_err_to_name(err));
        }
    }
}
