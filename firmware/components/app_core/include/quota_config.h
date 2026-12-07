#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QUOTA_ENDPOINT_LEN 96
#define QUOTA_KEY_LEN      96

typedef struct {
    char     kimi_endpoint[QUOTA_ENDPOINT_LEN];
    char     kimi_key[QUOTA_KEY_LEN];
    char     deepseek_endpoint[QUOTA_ENDPOINT_LEN];
    char     deepseek_key[QUOTA_KEY_LEN];
    float    deepseek_initial;           /**< 百分比基准余额，充值增加时自动重置 */
    float    deepseek_last_balance;      /**< 上次成功查询的总余额 */
    bool     deepseek_last_valid;
    uint16_t interval_min;
} quota_config_t;

void quota_config_defaults(quota_config_t *out);
esp_err_t quota_config_init(void);
esp_err_t quota_config_load(quota_config_t *out);
esp_err_t quota_config_save(const quota_config_t *cfg);
bool quota_config_endpoint_valid(const char *endpoint);

#ifdef __cplusplus
}
#endif
