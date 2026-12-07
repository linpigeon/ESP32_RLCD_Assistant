#include "quota_config.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bsp_sdcard.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define QUOTA_DIR       BSP_SDCARD_MOUNT_POINT "/secure"
#define QUOTA_PATH      QUOTA_DIR "/provider.json"
#define QUOTA_TMP_PATH  QUOTA_PATH ".tmp"
#define QUOTA_BAK_PATH  QUOTA_PATH ".bak"
#define QUOTA_FILE_MAX  4096

static const char *TAG = "quota_cfg";
static SemaphoreHandle_t s_io_mux;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;

static bool quota_io_lock(void)
{
    if (s_io_mux == NULL) {
        SemaphoreHandle_t m = xSemaphoreCreateMutex();
        if (m == NULL) {
            return false;
        }
        portENTER_CRITICAL(&s_init_mux);
        if (s_io_mux == NULL) {
            s_io_mux = m;
            m = NULL;
        }
        portEXIT_CRITICAL(&s_init_mux);
        if (m != NULL) {
            vSemaphoreDelete(m);
        }
    }
    return xSemaphoreTake(s_io_mux, pdMS_TO_TICKS(5000)) == pdTRUE;
}

static void quota_io_unlock(void)
{
    if (s_io_mux != NULL) {
        xSemaphoreGive(s_io_mux);
    }
}

static void copy_text(char *dst, size_t cap, const char *src)
{
    if (cap == 0) {
        return;
    }
    (void)snprintf(dst, cap, "%s", src ? src : "");
}

void quota_config_defaults(quota_config_t *out)
{
    memset(out, 0, sizeof(*out));
    copy_text(out->kimi_endpoint, sizeof(out->kimi_endpoint), "https://api.kimi.com/coding/v1/usages");
    copy_text(out->deepseek_endpoint, sizeof(out->deepseek_endpoint), "https://api.deepseek.com/user/balance");
    out->deepseek_initial = 10.0f;
    out->interval_min = 30;
}

bool quota_config_endpoint_valid(const char *endpoint)
{
    if (endpoint == NULL || strncmp(endpoint, "https://", 8) != 0 || strlen(endpoint) >= QUOTA_ENDPOINT_LEN) {
        return false;
    }
    const char *host = endpoint + 8;
    return *host != '\0' && *host != '/' && strchr(host, '@') == NULL && strchr(host, ' ') == NULL;
}

static void read_string(const cJSON *root, const char *key, char *dst, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsString(v) && v->valuestring != NULL && strlen(v->valuestring) < cap) {
        copy_text(dst, cap, v->valuestring);
    }
}

esp_err_t quota_config_load(quota_config_t *out)
{
    quota_config_defaults(out);
    if (!bsp_sdcard_is_mounted()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!quota_io_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    FILE *f = fopen(QUOTA_PATH, "rb");
    if (f == NULL && errno == ENOENT) {
        /* 掉电发生在 .bak → .tmp 重命名间隙时，从 .bak 自动恢复 */
        struct stat st;
        if (stat(QUOTA_BAK_PATH, &st) == 0 && rename(QUOTA_BAK_PATH, QUOTA_PATH) == 0) {
            ESP_LOGW(TAG, "检测到遗留备份，已自动恢复 %s", QUOTA_PATH);
            f = fopen(QUOTA_PATH, "rb");
        }
    }
    if (f == NULL) {
        quota_io_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    char *buf = heap_caps_malloc(QUOTA_FILE_MAX + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(QUOTA_FILE_MAX + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        fclose(f);
        quota_io_unlock();
        return ESP_ERR_NO_MEM;
    }
    const size_t n = fread(buf, 1, QUOTA_FILE_MAX, f);
    const bool bad = ferror(f) || (n == QUOTA_FILE_MAX && !feof(f));
    fclose(f);
    quota_io_unlock();
    if (bad) {
        heap_caps_free(buf);
        return ESP_ERR_INVALID_SIZE;
    }
    buf[n] = '\0';
    cJSON *root = cJSON_ParseWithLength(buf, n);
    heap_caps_free(buf);
    if (root == NULL) {
        ESP_LOGW(TAG, "额度配置 JSON 损坏，使用默认值");
        return ESP_ERR_INVALID_ARG;
    }
    read_string(root, "kimi_endpoint", out->kimi_endpoint, sizeof(out->kimi_endpoint));
    read_string(root, "kimi_key", out->kimi_key, sizeof(out->kimi_key));
    read_string(root, "deepseek_endpoint", out->deepseek_endpoint, sizeof(out->deepseek_endpoint));
    read_string(root, "deepseek_key", out->deepseek_key, sizeof(out->deepseek_key));
    const cJSON *iv = cJSON_GetObjectItemCaseSensitive(root, "interval_min");
    if (cJSON_IsNumber(iv) && iv->valueint >= 1 && iv->valueint <= 1440) {
        out->interval_min = (uint16_t)iv->valueint;
    }
    const cJSON *initial = cJSON_GetObjectItemCaseSensitive(root, "deepseek_initial");
    if (cJSON_IsNumber(initial) && initial->valuedouble > 0.0 && initial->valuedouble <= 1000000.0) {
        out->deepseek_initial = (float)initial->valuedouble;
    }
    const cJSON *last = cJSON_GetObjectItemCaseSensitive(root, "deepseek_last_balance");
    if (cJSON_IsNumber(last) && last->valuedouble >= 0.0 && last->valuedouble <= 1000000000.0) {
        out->deepseek_last_balance = (float)last->valuedouble;
        out->deepseek_last_valid = true;
    }
    cJSON_Delete(root);
    if (!quota_config_endpoint_valid(out->kimi_endpoint) ||
        !quota_config_endpoint_valid(out->deepseek_endpoint)) {
        quota_config_defaults(out);
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t quota_config_init(void)
{
    quota_config_t cfg;
    const esp_err_t err = quota_config_load(&cfg);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "已载入额度查询配置：Kimi=%s DeepSeek=%s 周期=%u分钟",
                 cfg.kimi_key[0] ? "已设置" : "未设置",
                 cfg.deepseek_key[0] ? "已设置" : "未设置",
                 (unsigned)cfg.interval_min);
        if (cfg.deepseek_last_valid) {
            ESP_LOGI(TAG, "DeepSeek 上次余额 %.2f，百分比基准 %.2f",
                     (double)cfg.deepseek_last_balance, (double)cfg.deepseek_initial);
        }
    }
    return err;
}

static esp_err_t write_json_atomic(const char *text, size_t len)
{
    FILE *f = fopen(QUOTA_TMP_PATH, "wb");
    if (f == NULL) {
        return ESP_FAIL;
    }
    bool ok = fwrite(text, 1, len, f) == len;
    if (ok && (fflush(f) != 0 || fsync(fileno(f)) != 0)) {
        ok = false;
    }
    if (fclose(f) != 0) {
        ok = false;
    }
    if (!ok) {
        remove(QUOTA_TMP_PATH);
        return ESP_FAIL;
    }

    struct stat st;
    const bool had_old = stat(QUOTA_PATH, &st) == 0;
    remove(QUOTA_BAK_PATH);
    if (had_old && rename(QUOTA_PATH, QUOTA_BAK_PATH) != 0) {
        remove(QUOTA_TMP_PATH);
        return ESP_FAIL;
    }
    if (rename(QUOTA_TMP_PATH, QUOTA_PATH) != 0) {
        if (had_old) {
            (void)rename(QUOTA_BAK_PATH, QUOTA_PATH);
        }
        remove(QUOTA_TMP_PATH);
        return ESP_FAIL;
    }
    remove(QUOTA_BAK_PATH);
    return ESP_OK;
}

esp_err_t quota_config_save(const quota_config_t *cfg)
{
    if (cfg == NULL || cfg->interval_min < 1 || cfg->interval_min > 1440 ||
        !(cfg->deepseek_initial > 0.0f && cfg->deepseek_initial <= 1000000.0f) ||
        (cfg->deepseek_last_valid &&
         !(cfg->deepseek_last_balance >= 0.0f && cfg->deepseek_last_balance <= 1000000000.0f)) ||
        !quota_config_endpoint_valid(cfg->kimi_endpoint) ||
        !quota_config_endpoint_valid(cfg->deepseek_endpoint) ||
        !bsp_sdcard_is_mounted()) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)bsp_sdcard_ensure_dirs();
    if (mkdir(QUOTA_DIR, 0775) != 0 && errno != EEXIST) {
        return ESP_FAIL;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(root, "kimi_endpoint", cfg->kimi_endpoint);
    cJSON_AddStringToObject(root, "kimi_key", cfg->kimi_key);
    cJSON_AddStringToObject(root, "deepseek_endpoint", cfg->deepseek_endpoint);
    cJSON_AddStringToObject(root, "deepseek_key", cfg->deepseek_key);
    cJSON_AddNumberToObject(root, "deepseek_initial", cfg->deepseek_initial);
    if (cfg->deepseek_last_valid) {
        cJSON_AddNumberToObject(root, "deepseek_last_balance", cfg->deepseek_last_balance);
    }
    cJSON_AddNumberToObject(root, "interval_min", cfg->interval_min);
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (text == NULL) {
        return ESP_ERR_NO_MEM;
    }
    const size_t len = strlen(text);
    esp_err_t err = ESP_ERR_INVALID_SIZE;
    if (len < QUOTA_FILE_MAX) {
        if (!quota_io_lock()) {
            err = ESP_ERR_TIMEOUT;
        } else {
            err = write_json_atomic(text, len);
            quota_io_unlock();
        }
    }
    free(text);
    return err;
}
