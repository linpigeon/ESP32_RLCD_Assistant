#include "voice_config.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bsp_sdcard.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "quota_config.h"

#define VOICE_DIR       BSP_SDCARD_MOUNT_POINT "/secure"
#define VOICE_PATH      VOICE_DIR "/voice.json"
#define VOICE_TMP_PATH  VOICE_PATH ".tmp"
#define VOICE_BAK_PATH  VOICE_PATH ".bak"
#define VOICE_FILE_MAX  4096

static const char *TAG = "voice_cfg";
static SemaphoreHandle_t s_io_mux;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;

static bool voice_io_lock(void)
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

static void voice_io_unlock(void)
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

void voice_config_defaults(voice_config_t *out)
{
    memset(out, 0, sizeof(*out));
    out->enabled = true;
    copy_text(out->wake_mode, sizeof(out->wake_mode), "esp_sr");
    copy_text(out->asr_endpoint, sizeof(out->asr_endpoint), "https://api.deepseek.com/v1/tools/asr");
    copy_text(out->chat_endpoint, sizeof(out->chat_endpoint), "https://api.deepseek.com/chat/completions");
    copy_text(out->chat_model, sizeof(out->chat_model), "deepseek-flash");
    out->web_search = true;
    out->thinking = false;
    out->continuous = true;
    copy_text(out->tts_endpoint, sizeof(out->tts_endpoint), "https://api.deepseek.com/v1/tools/tts");
    copy_text(out->tts_model, sizeof(out->tts_model), "tts-1");
    copy_text(out->tts_voice, sizeof(out->tts_voice), "stella");
    out->volume = 75;
}

bool voice_config_https_url_valid(const char *url, bool allow_empty)
{
    if (url == NULL || url[0] == '\0') {
        return allow_empty;
    }
    if (strncmp(url, "https://", 8) != 0 || strlen(url) >= VOICE_ENDPOINT_LEN) {
        return false;
    }
    const char *host = url + 8;
    return *host != '\0' && *host != '/' && strchr(host, '@') == NULL &&
           strchr(host, ' ') == NULL && strchr(host, '\r') == NULL && strchr(host, '\n') == NULL;
}

bool voice_config_wake_mode_valid(const char *mode)
{
    if (mode == NULL) {
        return false;
    }
    return strcmp(mode, "esp_sr") == 0 || strcmp(mode, "asr_wake") == 0;
}

bool voice_config_resolve_api_key(const voice_config_t *cfg, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (cfg != NULL && cfg->api_key[0] != '\0') {
        copy_text(out, cap, cfg->api_key);
        return out[0] != '\0';
    }
    quota_config_t qcfg;
    if (quota_config_load(&qcfg) == ESP_OK && qcfg.deepseek_key[0] != '\0') {
        copy_text(out, cap, qcfg.deepseek_key);
        return out[0] != '\0';
    }
    return false;
}

static void read_str(const cJSON *root, const char *key, char *dst, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsString(v) && v->valuestring != NULL && strlen(v->valuestring) < cap) {
        copy_text(dst, cap, v->valuestring);
    }
}

static void read_bool(const cJSON *root, const char *key, bool *dst)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsBool(v)) {
        *dst = cJSON_IsTrue(v);
    }
}

esp_err_t voice_config_load(voice_config_t *out)
{
    voice_config_defaults(out);
    if (!bsp_sdcard_is_mounted()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!voice_io_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    FILE *f = fopen(VOICE_PATH, "rb");
    if (f == NULL && errno == ENOENT) {
        struct stat st;
        if (stat(VOICE_BAK_PATH, &st) == 0 && rename(VOICE_BAK_PATH, VOICE_PATH) == 0) {
            ESP_LOGW(TAG, "检测到遗留备份，已自动恢复 %s", VOICE_PATH);
            f = fopen(VOICE_PATH, "rb");
        }
    }
    if (f == NULL) {
        voice_io_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    char *buf = heap_caps_malloc(VOICE_FILE_MAX + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(VOICE_FILE_MAX + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        fclose(f);
        voice_io_unlock();
        return ESP_ERR_NO_MEM;
    }
    const size_t n = fread(buf, 1, VOICE_FILE_MAX, f);
    const bool bad = ferror(f) || (n == VOICE_FILE_MAX && !feof(f));
    fclose(f);
    voice_io_unlock();
    if (bad) {
        heap_caps_free(buf);
        return ESP_ERR_INVALID_SIZE;
    }
    buf[n] = '\0';
    cJSON *root = cJSON_ParseWithLength(buf, n);
    heap_caps_free(buf);
    if (root == NULL) {
        ESP_LOGW(TAG, "语音配置 JSON 损坏，使用默认值");
        return ESP_ERR_INVALID_ARG;
    }
    read_bool(root, "enabled", &out->enabled);
    read_str(root, "wake_mode", out->wake_mode, sizeof(out->wake_mode));
    read_str(root, "asr_endpoint", out->asr_endpoint, sizeof(out->asr_endpoint));
    read_str(root, "chat_endpoint", out->chat_endpoint, sizeof(out->chat_endpoint));
    read_str(root, "chat_model", out->chat_model, sizeof(out->chat_model));
    read_str(root, "api_key", out->api_key, sizeof(out->api_key));
    read_bool(root, "web_search", &out->web_search);
    read_bool(root, "thinking", &out->thinking);
    read_bool(root, "continuous", &out->continuous);
    read_str(root, "tts_endpoint", out->tts_endpoint, sizeof(out->tts_endpoint));
    read_str(root, "tts_key", out->tts_key, sizeof(out->tts_key));
    read_str(root, "tts_model", out->tts_model, sizeof(out->tts_model));
    read_str(root, "tts_voice", out->tts_voice, sizeof(out->tts_voice));
    const cJSON *vol = cJSON_GetObjectItemCaseSensitive(root, "volume");
    if (cJSON_IsNumber(vol) && vol->valueint >= 0 && vol->valueint <= 100) {
        out->volume = (uint8_t)vol->valueint;
    }
    cJSON_Delete(root);

    if (!voice_config_wake_mode_valid(out->wake_mode) ||
        !voice_config_https_url_valid(out->asr_endpoint, false) ||
        !voice_config_https_url_valid(out->chat_endpoint, false) ||
        !voice_config_https_url_valid(out->tts_endpoint, true) ||
        out->chat_model[0] == '\0') {
        voice_config_defaults(out);
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t voice_config_init(void)
{
    voice_config_t cfg;
    const esp_err_t err = voice_config_load(&cfg);
    char resolved[VOICE_KEY_LEN];
    const bool has_key = voice_config_resolve_api_key(&cfg, resolved, sizeof(resolved));
    ESP_LOGI(TAG, "板端语音配置: enabled=%d mode=%s model=%s key=%s tts=%s vol=%u",
             (int)cfg.enabled, cfg.wake_mode, cfg.chat_model,
             has_key ? "就绪" : "未设置",
             cfg.tts_endpoint[0] ? "已配置" : "纯屏显",
             (unsigned)cfg.volume);
    return err;
}

static esp_err_t write_json_atomic(const char *text, size_t len)
{
    FILE *f = fopen(VOICE_TMP_PATH, "wb");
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
        remove(VOICE_TMP_PATH);
        return ESP_FAIL;
    }
    struct stat st;
    const bool had_old = stat(VOICE_PATH, &st) == 0;
    remove(VOICE_BAK_PATH);
    if (had_old && rename(VOICE_PATH, VOICE_BAK_PATH) != 0) {
        remove(VOICE_TMP_PATH);
        return ESP_FAIL;
    }
    if (rename(VOICE_TMP_PATH, VOICE_PATH) != 0) {
        if (had_old) {
            (void)rename(VOICE_BAK_PATH, VOICE_PATH);
        }
        remove(VOICE_TMP_PATH);
        return ESP_FAIL;
    }
    remove(VOICE_BAK_PATH);
    return ESP_OK;
}

esp_err_t voice_config_save(const voice_config_t *cfg)
{
    if (cfg == NULL ||
        !voice_config_wake_mode_valid(cfg->wake_mode) ||
        !voice_config_https_url_valid(cfg->asr_endpoint, false) ||
        !voice_config_https_url_valid(cfg->chat_endpoint, false) ||
        !voice_config_https_url_valid(cfg->tts_endpoint, true) ||
        cfg->chat_model[0] == '\0' ||
        cfg->volume > 100 ||
        !bsp_sdcard_is_mounted()) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)bsp_sdcard_ensure_dirs();
    if (mkdir(VOICE_DIR, 0775) != 0 && errno != EEXIST) {
        return ESP_FAIL;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddBoolToObject(root, "enabled", cfg->enabled);
    cJSON_AddStringToObject(root, "wake_mode", cfg->wake_mode);
    cJSON_AddStringToObject(root, "asr_endpoint", cfg->asr_endpoint);
    cJSON_AddStringToObject(root, "chat_endpoint", cfg->chat_endpoint);
    cJSON_AddStringToObject(root, "chat_model", cfg->chat_model);
    cJSON_AddStringToObject(root, "api_key", cfg->api_key);
    cJSON_AddBoolToObject(root, "web_search", cfg->web_search);
    cJSON_AddBoolToObject(root, "thinking", cfg->thinking);
    cJSON_AddBoolToObject(root, "continuous", cfg->continuous);
    cJSON_AddStringToObject(root, "tts_endpoint", cfg->tts_endpoint);
    cJSON_AddStringToObject(root, "tts_key", cfg->tts_key);
    cJSON_AddStringToObject(root, "tts_model", cfg->tts_model);
    cJSON_AddStringToObject(root, "tts_voice", cfg->tts_voice);
    cJSON_AddNumberToObject(root, "volume", cfg->volume);
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (text == NULL) {
        return ESP_ERR_NO_MEM;
    }
    const size_t len = strlen(text);
    esp_err_t err = ESP_ERR_INVALID_SIZE;
    if (len < VOICE_FILE_MAX) {
        if (!voice_io_lock()) {
            err = ESP_ERR_TIMEOUT;
        } else {
            err = write_json_atomic(text, len);
            voice_io_unlock();
        }
    }
    free(text);
    return err;
}
