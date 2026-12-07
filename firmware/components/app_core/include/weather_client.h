/**
 * @file weather_client.h
 * @brief 和风天气（QWeather）数据拉取 —— **Web API v1**。
 *
 * 一次刷新会发四个请求（都走 HTTPS，串行）：
 *   0. GET {host}/geo/v2/city/lookup?location={LocationID}
 *        仅当配置里给的是 LocationID 时；把城市编号换成经纬度后缓存。
 *   1. GET {host}/weather/v1/current/{lat}/{lon}?lang=zh    实时天气
 *   2. GET {host}/weather/v1/daily/{lat}/{lon}?days=3&lang=zh 每日预报
 *   3. GET {host}/weatheralert/v1/current/{lat}/{lon}?lang=zh 生效中的预警
 *
 * 结果合并后写进 app_state。失败不影响已有数据，只更新 last_error。
 *
 * ⚠ 两个容易踩的点（都真踩过）：
 *   · 路径里的经纬度是**两段独立参数**（/{lat}/{lon}），不是 "lat,lon"，
 *     写成逗号形式会 404。
 *   · 和风 API 均使用 **gzip**，必须解压后再交给 cJSON，
 *     否则表现是"HTTP 200 但 JSON 解析失败"。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "net_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 错误码（负数为本地错误，正数为 HTTP 状态码 / 和风业务码） */
typedef enum {
    WEATHER_OK              = 0,
    WEATHER_ERR_NO_CONFIG   = -1,   /**< 没配置 API Key */
    WEATHER_ERR_NO_NET      = -2,   /**< 未联网 */
    WEATHER_ERR_HTTP        = -3,   /**< HTTP 层失败 */
    WEATHER_ERR_TLS         = -4,   /**< TLS 失败（证书/时间） */
    WEATHER_ERR_PARSE       = -5,   /**< JSON 解析失败 */
    WEATHER_ERR_API         = -6,   /**< 和风返回的 code != 200 */
} weather_err_t;

/** @brief 保存配置（内部拷贝），后续 refresh 使用。 */
void weather_client_init(const app_config_t *cfg);

/**
 * @brief 拉取一次天气（阻塞，典型 1~3 秒）。
 *
 * 成功时写入 app_state 并返回 WEATHER_OK；
 * 失败时只更新 app_state 的 last_error，保留上一次的数据。
 *
 * @note 不要从 UI 任务直接调用，请放到网络任务的队列里。
 */
weather_err_t weather_client_refresh(void);

/** @brief 重新应用配置（Host / Key / 位置 / 城市 / 刷新周期）。
 *
 *  网页控制台改完地址后调用：会重置已缓存的经纬度，下一轮 refresh 生效。
 *  不触发立即刷新——由调用方决定（net_task 会自己发现手动刷新标志）。
 */
esp_err_t weather_client_apply_config(const app_config_t *cfg);

/** @brief 最近一次刷新的耗时（毫秒）。 */
uint32_t weather_client_last_duration_ms(void);

/** @brief 最近一次 HTTP 状态码（0 = 本轮没走到 HTTP 层）。 */
int weather_client_last_http_status(void);

/** @brief 和风返回的业务 code（"200" 为正常），排障用。 */
const char *weather_client_last_api_code(void);

#ifdef __cplusplus
}
#endif
