/**
 * @file net_config.h
 * @brief 联网与天气相关的编译期默认值 + NVS 配置读写。
 *
 * 这些值是「开机默认」，运行期可被 NVS 里的用户配置覆盖。
 * 首次烧录后请通过内置网页（需要管理令牌，见 web_server.c）或 menuconfig
 * 配置 WiFi SSID/密码 与 和风天气 API Key，否则界面会显示「未连接」与「--」。
 *
 * ⚠ 这里**不再**内置任何真实 Wi-Fi 密码 / 天气 Key 兜底值。默认值只从
 *   Kconfig（CONFIG_APP_*）取；没有 Kconfig 时为空串。真实凭据只应存在于
 *   用户自己的 sdkconfig / NVS 里，不要提交到仓库。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Wi-Fi 默认值（首次上电使用，之后以 NVS 为准）
 * ========================================================================== */
#ifdef CONFIG_APP_WIFI_SSID
#define APP_WIFI_SSID_DEFAULT       CONFIG_APP_WIFI_SSID
#else
#define APP_WIFI_SSID_DEFAULT       ""
#endif

#ifdef CONFIG_APP_WIFI_PASSWORD
#define APP_WIFI_PASSWORD_DEFAULT   CONFIG_APP_WIFI_PASSWORD
#else
#define APP_WIFI_PASSWORD_DEFAULT   ""
#endif

/* ==========================================================================
 * 和风天气（QWeather）
 *
 * 接口说明（2024 之后和风全面转向 JWT/API KEY + 专属 API Host）：
 *   · 每日预报  GET {host}/v7/weather/3d?location={loc}
 *   · 实时天气  GET {host}/v7/weather/now?location={loc}
 *   · 天气预警  GET {host}/v7/warning/now?location={loc}
 *   鉴权二选一：
 *     A) 请求头  X-QW-Api-Key: <key>          ← 本工程默认，简单
 *     B) 请求头  Authorization: Bearer <jwt>  ← 更安全，需设备上做 Ed25519 签名
 *
 * API Host 形如 "abcdefg.re.qweatherapi.com"（在控制台「设置」里查看），
 * 免费订阅也可继续使用 devapi.qweather.com。
 *
 * 这些值优先从 Kconfig 取（menuconfig → 天气/时钟/日程助手 配置），
 * 未配置时为空 / 官方默认 Host。运行期还可以被 NVS 里的配置覆盖。
 * ========================================================================== */
#ifdef CONFIG_APP_QWEATHER_HOST
#define APP_QWEATHER_HOST_DEFAULT   CONFIG_APP_QWEATHER_HOST
#else
#define APP_QWEATHER_HOST_DEFAULT   "devapi.qweather.com"
#endif

#ifdef CONFIG_APP_QWEATHER_KEY
#define APP_QWEATHER_KEY_DEFAULT    CONFIG_APP_QWEATHER_KEY
#else
#define APP_QWEATHER_KEY_DEFAULT    ""
#endif

/* LocationID（和风城市编号）。北京=101010100，上海=101020100，
 * 广州=101280101，深圳=101280601，金湾=101280703（珠海市金湾区）。
 * 也可直接填 "纬度,经度" 坐标。
 *
 * ★★ 注意：下面 #else 分支只是**没有 CONFIG_* 时的兜底值**！
 *    正常构建走的是 sdkconfig 里的 CONFIG_APP_QWEATHER_LOCATION，
 *    改这里的默认值**不会生效**（这是个踩过的坑）。
 *    要改配置请用 menuconfig，或直接改 sdkconfig 里的对应项。 */
#ifdef CONFIG_APP_QWEATHER_LOCATION
#define APP_QWEATHER_LOC_DEFAULT    CONFIG_APP_QWEATHER_LOCATION
#else
#define APP_QWEATHER_LOC_DEFAULT    "101280703"
#endif

/* 界面显示的城市名。同样：sdkconfig 里的 CONFIG_APP_QWEATHER_CITY_NAME 优先。
 *
 * 另外，天气拉到数据后界面会**优先显示和风 GeoAPI 返回的地名**
 * （GeoAPI location[0].name，如"金湾"），这里只作为还没拉到天气时的回退值。
 * 所以配置写错也不会一直显示错的。 */
#ifdef CONFIG_APP_QWEATHER_CITY_NAME
#define APP_QWEATHER_CITY_DEFAULT   CONFIG_APP_QWEATHER_CITY_NAME
#else
#define APP_QWEATHER_CITY_DEFAULT   "金湾"
#endif

/* 刷新周期（分钟） */
#ifdef CONFIG_APP_WEATHER_INTERVAL_MIN
#define APP_WEATHER_INTERVAL_DEFAULT    CONFIG_APP_WEATHER_INTERVAL_MIN
#else
#define APP_WEATHER_INTERVAL_DEFAULT    30
#endif

/* ==========================================================================
 * 电费提醒（MQTT 订阅）
 *
 * 兼容 electricity/reminder 的 electricity_report 定时报告，并通过
 * electricity/reminder/command 与 response 主题主动查询。两条通道都解析
 * rooms[0] 的 name / balance / usage / status。
 * ========================================================================== */
#ifdef CONFIG_APP_ELEC_MQTT_HOST
#define APP_ELEC_HOST_DEFAULT       CONFIG_APP_ELEC_MQTT_HOST
#else
#define APP_ELEC_HOST_DEFAULT       "frp-pen.com"
#endif

#ifdef CONFIG_APP_ELEC_MQTT_PORT
#define APP_ELEC_PORT_DEFAULT       CONFIG_APP_ELEC_MQTT_PORT
#else
#define APP_ELEC_PORT_DEFAULT       12065
#endif

#ifdef CONFIG_APP_ELEC_MQTT_TOPIC
#define APP_ELEC_TOPIC_DEFAULT      CONFIG_APP_ELEC_MQTT_TOPIC
#else
#define APP_ELEC_TOPIC_DEFAULT      "electricity/reminder"
#endif

#define APP_ELEC_COMMAND_TOPIC_DEFAULT  "electricity/reminder/command"
#define APP_ELEC_RESPONSE_TOPIC_DEFAULT "electricity/reminder/response"
#define APP_ELEC_QUERY_INTERVAL_DEFAULT 5

#ifdef CONFIG_APP_ELEC_MQTT_USER
#define APP_ELEC_USER_DEFAULT       CONFIG_APP_ELEC_MQTT_USER
#else
#define APP_ELEC_USER_DEFAULT       ""
#endif

#ifdef CONFIG_APP_ELEC_MQTT_PASSWORD
#define APP_ELEC_PASS_DEFAULT       CONFIG_APP_ELEC_MQTT_PASSWORD
#else
#define APP_ELEC_PASS_DEFAULT       ""
#endif

#ifdef CONFIG_APP_ELEC_LOW_KWH
#define APP_ELEC_LOW_KWH_DEFAULT   CONFIG_APP_ELEC_LOW_KWH
#else
#define APP_ELEC_LOW_KWH_DEFAULT   0
#endif

/* 传感器采样周期（秒） */
#ifdef CONFIG_APP_SENSOR_INTERVAL_SEC
#define APP_SENSOR_INTERVAL_SEC         CONFIG_APP_SENSOR_INTERVAL_SEC
#else
#define APP_SENSOR_INTERVAL_SEC         10
#endif

#ifdef CONFIG_APP_BATTERY_INTERVAL_SEC
#define APP_BATTERY_INTERVAL_SEC        CONFIG_APP_BATTERY_INTERVAL_SEC
#else
#define APP_BATTERY_INTERVAL_SEC        30
#endif

/* 时区 */
#ifdef CONFIG_APP_TIMEZONE_STRING
#define APP_TIMEZONE                    CONFIG_APP_TIMEZONE_STRING
#else
#define APP_TIMEZONE                    "CST-8"
#endif

/* ==========================================================================
 * NTP
 * ========================================================================== */
#define APP_SNTP_SERVER_1   "ntp.aliyun.com"
#define APP_SNTP_SERVER_2   "cn.pool.ntp.org"
#define APP_SNTP_SERVER_3   "time.cloudflare.com"

/* ==========================================================================
 * 运行期配置（存 NVS 命名空间 "appcfg"）
 * ========================================================================== */
typedef struct {
    uint32_t magic;                          /**< 校验用魔数 */
    char     wifi_ssid[33];
    char     wifi_password[65];
    char     qweather_host[64];
    char     qweather_key[64];
    char     qweather_loc[32];
    char     qweather_city[32];
    uint16_t weather_interval_min;            /**< 天气刷新周期（分钟） */
    uint8_t  time_24h;                        /**< 1=24 小时制 */
    uint8_t  _pad[3];

    /* ---- v2：运行期可改的服务地址（网页控制台 §17.5）----
     *
     * ★ 只能在结构体**末尾追加**字段：NVS 里存的是整个结构体的 blob，
     *   字段一旦移位，老设备升级后读出来的就是错位的字符串。
     *   net_config_load() 允许"旧 blob 比新结构体短"，缺的尾巴用默认值补。 */
    char     mqtt_host[64];                   /**< MQTT broker 主机 */
    uint16_t mqtt_port;                       /**< MQTT 端口 */
    char     mqtt_topic[64];                  /**< 订阅主题 */
    char     mqtt_user[32];                   /**< 用户名（可空） */
    char     mqtt_pass[32];                   /**< 密码（可空） */
    char     ntp1[48];                        /**< SNTP 服务器 1 */
    char     ntp2[48];                        /**< SNTP 服务器 2 */
    char     ntp3[48];                        /**< SNTP 服务器 3 */
    char     mqtt_command_topic[64];          /**< 设备查询发布主题 */
    char     mqtt_response_topic[64];         /**< 查询响应订阅主题 */
    uint16_t mqtt_query_interval_min;         /**< 主动查询周期（分钟） */
} app_config_t;

#define APP_CONFIG_MAGIC  0x524C4344u   /* "RLCD" */

/**
 * @brief 初始化默认 NVS 分区（幂等）。
 *
 * ★ 必须在 net_config_load() / 任何 nvs_open() 之前调用一次。
 *   遇到 ESP_ERR_NVS_NO_FREE_PAGES 或 ESP_ERR_NVS_NEW_VERSION_FOUND 时
 *   会擦除并重试；重复调用直接返回上次结果。
 */
esp_err_t net_config_nvs_init(void);

/**
 * @brief 载入配置：先填默认值，再用 NVS 覆盖。
 *
 * 读到的配置在内部加锁发布；调用方拿到的是**自己的副本**。
 *
 * @param out  输出配置
 * @return ESP_OK 表示读到过用户配置；ESP_ERR_NOT_FOUND 表示用的默认值。
 */
esp_err_t net_config_load(app_config_t *out);

/**
 * @brief 保存配置到 NVS。
 *
 * 只有 NVS 写入并读回校验成功后，才会更新当前生效配置；
 * 失败时旧配置保持不变，调用方应把错误报告给用户。
 */
esp_err_t net_config_save(const app_config_t *cfg);

/** @brief 恢复默认值（不写 NVS）。 */
void net_config_defaults(app_config_t *out);

/**
 * @brief 取当前生效配置的一致快照（拷贝）。
 *
 * 各模块（electricity / net_services / web_server）都应使用本函数，
 * 不要长期保存指向内部数组的指针——保存配置会整体替换内部结构体。
 *
 * @param out 输出副本，不能为 NULL。
 * @return ESP_OK 表示已有生效配置；ESP_ERR_NOT_FOUND 表示还没 load 过，
 *         此时 out 已填好默认值。
 */
esp_err_t net_config_snapshot(app_config_t *out);

#ifdef __cplusplus
}
#endif
