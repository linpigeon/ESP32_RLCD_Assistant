#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VOICE_ENDPOINT_LEN  128
#define VOICE_KEY_LEN       96
#define VOICE_MODEL_LEN     48
#define VOICE_VOICE_LEN     48
#define VOICE_MODE_LEN      16

typedef struct {
    bool    enabled;
    char    wake_mode[VOICE_MODE_LEN];          /**< "esp_sr" 或 "asr_wake" */
    char    asr_endpoint[VOICE_ENDPOINT_LEN];   /**< 默认 https://api.deepseek.com/v1/tools/asr */
    char    chat_endpoint[VOICE_ENDPOINT_LEN];  /**< 默认 https://api.deepseek.com/chat/completions */
    char    chat_model[VOICE_MODEL_LEN];        /**< 默认 deepseek-flash */
    char    api_key[VOICE_KEY_LEN];             /**< 留空时自动复用 quota_config.deepseek_key */
    bool    web_search;
    bool    thinking;
    bool    continuous;
    char    tts_endpoint[VOICE_ENDPOINT_LEN];   /**< 可选 OpenAI 兼容 HTTPS TTS；留空则纯屏显+Man! */
    char    tts_key[VOICE_KEY_LEN];
    char    tts_model[VOICE_MODEL_LEN];
    char    tts_voice[VOICE_VOICE_LEN];
    uint8_t volume;                             /**< 扬声器音量 0..100 */
} voice_config_t;

void voice_config_defaults(voice_config_t *out);
esp_err_t voice_config_init(void);
esp_err_t voice_config_load(voice_config_t *out);
esp_err_t voice_config_save(const voice_config_t *cfg);
bool voice_config_https_url_valid(const char *url, bool allow_empty);
bool voice_config_wake_mode_valid(const char *mode);
bool voice_config_resolve_api_key(const voice_config_t *cfg, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
