/**
 * @file app_state.h
 * @brief 全局状态中枢：各任务把自己的数据写进来，UI 只从这里读。
 *
 * 为什么需要它：
 *   传感器任务(核0)、网络任务(核0)、UI 任务(核1) 之间不能直接互相调用，
 *   否则会出现 LVGL 跨线程访问、以及"读到半更新数据"的问题。
 *   这里用一个互斥锁保护的结构体做唯一数据源，读写都走快照。
 *
 * 使用约定：
 *   · 写入方：app_state_lock() → 改字段 → app_state_unlock()
 *   · 读取方：用 app_state_snapshot() 拿一份拷贝，不要在持锁期间做 IO
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 天气
 * ========================================================================== */
#define WEATHER_DAYS_MAX        3
#define WEATHER_TEXT_LEN        24
#define WEATHER_ALERT_MAX       3
#define WEATHER_ALERT_TYPE_LEN  36
#define WEATHER_ALERT_TITLE_LEN 72
#define WEATHER_ALERT_DESC_LEN  160
#define WEATHER_ICON_CODE_LEN   8

/** 单日预报 */
typedef struct {
    char    date[12];                        /**< "2026-10-14" */
    char    weekday[8];                      /**< "周三" */
    int16_t temp_max;                        /**< 最高温 ℃ */
    int16_t temp_min;                        /**< 最低温 ℃ */
    char    text_day[WEATHER_TEXT_LEN];      /**< "多云" */
    char    text_night[WEATHER_TEXT_LEN];    /**< "晴" */
    char    icon_day[WEATHER_ICON_CODE_LEN];   /**< 和风图标代码，如 "101" */
    char    icon_night[WEATHER_ICON_CODE_LEN];
    int16_t humidity;                        /**< 相对湿度 % */
    int16_t pop;                             /**< 降水概率 %（v1 是 0~1 小数，已换算） */
    int16_t wind_scale;                      /**< 风力等级（取上限） */
    char    wind_dir[16];                    /**< "东北风" */
    int16_t uv_index;                        /**< 紫外线指数 */
} weather_day_t;

/** 当前实况 */
typedef struct {
    int16_t temp;                            /**< 温度 ℃ */
    int16_t feels_like;                      /**< 体感 ℃ */
    int16_t humidity;                        /**< 相对湿度 % */
    char    text[WEATHER_TEXT_LEN];          /**< "多云" */
    char    icon[WEATHER_ICON_CODE_LEN];     /**< 图标代码 */
    int16_t wind_scale;
    char    wind_dir[16];
    int16_t pressure;                        /**< 气压 hPa */
    int16_t vis;                             /**< 能见度 km */
    bool    valid;
} weather_now_t;

/** 气象预警 */
typedef struct {
    char    title[WEATHER_ALERT_TITLE_LEN];  /**< "临桂区气象台更新大风蓝色预警信号" */
    char    type[WEATHER_ALERT_TYPE_LEN];    /**< "大风" / "地质灾害气象风险" */
    char    severity[16];                    /**< minor/moderate/severe/extreme */
    char    color[12];                       /**< blue/yellow/orange/red/... */
    char    expire[24];                      /**< 失效时间 */
    bool    active;
} weather_alert_t;

typedef struct {
    weather_now_t  now;
    weather_day_t  days[WEATHER_DAYS_MAX];
    uint8_t        day_count;                /**< 实际拿到的天数 */
    weather_alert_t alerts[WEATHER_ALERT_MAX];
    uint8_t        alert_count;
    char           city[32];                 /**< 显示用城市名 */
    int64_t        updated_at;               /**< 上次成功更新的 Unix 时间，0=从未 */
    bool           fetching;                 /**< 正在请求中（UI 显示刷新动画/提示） */
    int            last_error;               /**< 0=正常，否则为 HTTP/解析错误码 */
} app_weather_t;

/* ==========================================================================
 * 环境 / 电源
 * ========================================================================== */
typedef struct {
    float   temp_c;              /**< 室内温度 */
    float   humidity;            /**< 室内湿度 %RH */
    bool    valid;
} app_indoor_t;

/** 电源来源（顶部横幅的叶子图标、主频策略都看它） */
typedef enum {
    APP_SRC_UNKNOWN = 0,         /**< 刚上电，还没判断出来 */
    APP_SRC_USB,                 /**< 插着 USB：全速 */
    APP_SRC_BATTERY,             /**< 电池供电：省电模式 */
} app_power_src_t;

typedef struct {
    float            voltage;     /**< 电池电压 V */
    uint8_t          percent;     /**< 0..100 */
    bool             charging;
    bool             valid;
    app_power_src_t  source;      /**< USB / 电池 */
    bool             save_mode;   /**< 省电模式生效（横幅显示叶子） */
} app_power_t;

/* ==========================================================================
 * 连接状态
 * ========================================================================== */
typedef enum {
    NET_STATE_BOOT = 0,
    NET_STATE_CONNECTING,
    NET_STATE_CONNECTED,      /**< 已连上 AP 且拿到 IP */
    NET_STATE_DISCONNECTED,
    NET_STATE_FAILED,         /**< 认证失败等需要人工介入的错误 */
} net_state_t;

typedef struct {
    net_state_t wifi_state;
    int8_t      rssi;            /**< dBm，0 表示未知 */
    char        ip[16];
    char        ssid[33];
    bool        ntp_synced;      /**< SNTP 是否已同步过 */
    int64_t     ntp_last_sync;    /**< 上次同步时间（Unix） */

    bool        ble_advertising;  /**< BLE 是否在广播（状态栏指示灯依据） */
    uint8_t     ble_clients;      /**< 已连接的 BLE 客户端数量 */
} app_net_t;

/* ==========================================================================
 * 系统 / 界面偏好
 * ========================================================================== */
/* 右栏显示"今天之后/之前的第几天"：0=今天，1=明天，-1=昨天……
   用偏移量而不是枚举，是为了支持"周条左右切换看整周课表"（§7.x）。 */
#define SCHED_DAY_OFFSET_MIN  (-14)
#define SCHED_DAY_OFFSET_MAX  (14)

typedef struct {
    bool         time_24h;        /**< true=24 小时制 */
    bool         show_seconds;    /**< 时钟是否显示秒 */
    int8_t       sched_day_offset; /**< 右栏显示哪一天：0=今天，1=明天，-1=昨天 */
    bool         celsius;         /**< true=℃ */
    uint16_t     weather_interval_min; /**< 天气刷新周期（分钟） */
    uint32_t     redraw_serial;   /**< 递增序号：UI 用它判断是否需要全量重绘 */
} app_prefs_t;

/* ==========================================================================
 * 电费（MQTT 定时报告 + command/response 主动查询）
 * ========================================================================== */
#define ELEC_ROOM_LEN    24
#define ELEC_STATUS_LEN  12

/**
 * 电费数据来自 MQTT electricity_report 或 electricity_response：
 *   {"type":"electricity_report","timestamp":"...",
 *    "rooms":[{"name":"...","balance":100,"usage":50,"status":"normal"}],
 *    "lowBalanceAlerts":[]}
 * 主动查询响应使用相同的 rooms 元素，但不带 lowBalanceAlerts。
 *
 * balance / usage 的单位：发送端把 balance 当作电量（kWh，界面里叫「度」），
 * usage 是本期用量，两者同单位。本工程与发送端保持一致，余额也按「度」显示；
 * 若要换单位，改 view_clock.c 的 update_elec() 里的格式串即可。
 */
typedef struct {
    bool     valid;                     /**< 是否收到过有效报文 */
    bool     low;                       /**< 余额告警（status 非 normal / 有 alerts / 低于本地阈值） */
    float    balance;                   /**< 余额 */
    float    usage;                     /**< 本期用量（源数据字段） */
    char     room[ELEC_ROOM_LEN];       /**< 房间/表名（rooms[0].name） */
    char     status[ELEC_STATUS_LEN];   /**< "normal" / "warning" / "overdue" */
    uint8_t  alert_count;               /**< lowBalanceAlerts 数组长度 */
    bool     link_up;                   /**< MQTT 当前是否在线（调试/日志用） */
    int64_t  updated_at;                /**< 最近一条报文的本地接收时间 */
} app_elec_t;

/* ==========================================================================
 * 外部服务连通性（天气 API / MQTT / NTP）
 *
 * 网页控制台要显示"通没通 / 多少毫秒 / 失败原因"，所以每个外部依赖
 * 在每次尝试后都往这里写一条。三个服务各自的写入方：
 *   · 天气  weather_client.c 的 weather_client_refresh()
 *   · MQTT  electricity.c 的 elec_task()
 *   · NTP   net_services.c 的 sntp_sync_cb()
 * ========================================================================== */
typedef enum {
    APP_SVC_WEATHER = 0,    /**< 和风天气 HTTPS */
    APP_SVC_MQTT,           /**< 电费 MQTT broker */
    APP_SVC_NTP,            /**< SNTP 校时 */
    APP_SVC_COUNT
} app_svc_id_t;

#define APP_SVC_REASON_LEN 64

typedef struct {
    bool     attempted;     /**< 是否尝试过（false = 还没发起过） */
    bool     ok;            /**< 最近一次尝试是否成功 */
    bool     pending;       /**< 已发起、还没拿到结果（如"等待校时响应"） */
    uint32_t latency_ms;    /**< 最近一次成功的耗时（毫秒），0 = 未知 */
    int      code;          /**< 最近一次失败的原始错误码 */
    int64_t  at;            /**< 最近一次成功的时间（Unix），0 = 从未成功 */
    uint32_t seq;           /**< 每更新一次 +1；"保存后重连测试"靠它判断有没有新结果 */
    char     reason[APP_SVC_REASON_LEN];   /**< 失败原因（中文）；成功时为空串 */
} app_svc_t;

/* ==========================================================================
 * 上位机状态（HTTP 增量推送；不写 NVS）
 * ========================================================================== */
#define HOST_NAME_LEN        32
#define HOST_SESSION_LEN     33
#define HOST_UNIT_LEN        8
#define HOST_AI_STATE_LEN     12
#define HOST_AI_MESSAGE_LEN   193
#define HOST_QUOTA_PREF_LEN   12
#define HOST_AGENT_NAME_LEN   16
#define HOST_AGENT_STATE_LEN  20
#define HOST_AGENT_DETAIL_LEN 64
#define HOST_MEDIA_TITLE_LEN 64
#define HOST_MEDIA_ARTIST_LEN 48
#define HOST_MEDIA_SOURCE_LEN 16
#define HOST_MEDIA_STATE_LEN 9
#define HOST_STALE_MS        30000

typedef enum {
    HOST_VIEW_OVERVIEW = 0,
    HOST_VIEW_RESOURCES,
    HOST_VIEW_QUOTAS,
    HOST_VIEW_AI,
    HOST_VIEW_MEDIA,
} app_host_view_t;

typedef struct {
    bool     known;
    float    remaining;
    bool     total_known;
    float    total;
    bool     percent_valid;
    float    percent;
    int64_t  reset_at;               /**< Unix 秒；0 = 未提供 */
    char     unit[HOST_UNIT_LEN];
    bool     used_tokens_known;       /**< 仅响应明确提供 Token 用量时为 true */
    uint64_t used_tokens;
    char     agent_state[HOST_AGENT_STATE_LEN]; /**< 并行 Agent 状态："idle"/"working"/"waiting_approval"/"completed" */
    char     agent_detail[32];                  /**< 并行 Agent 简短状态摘要（如工具名/任务摘要） */
} app_host_provider_t;

typedef struct {
    bool     valid;
    char     title[HOST_MEDIA_TITLE_LEN];
    char     artist[HOST_MEDIA_ARTIST_LEN];
    char     source[HOST_MEDIA_SOURCE_LEN];
    char     state[HOST_MEDIA_STATE_LEN];
} app_host_media_t;

typedef struct {
    bool     valid;
    char     session_id[HOST_SESSION_LEN];
    uint32_t seq;
    char     hostname[HOST_NAME_LEN];
    bool     cpu_valid;
    bool     memory_valid;
    bool     gpu_valid;
    bool     net_up_valid;
    bool     net_down_valid;
    float    cpu_percent;
    float    memory_percent;
    float    gpu_percent;
    float    net_up_kbps;
    float    net_down_kbps;
    app_host_provider_t kimi;
    app_host_provider_t kimi_5h;
    app_host_provider_t deepseek;
    app_host_provider_t gemini;
    app_host_provider_t gemini_5h;
    char     preferred_quota[HOST_QUOTA_PREF_LEN]; /**< "gemini" 或 "kimi"，手动切换主显示额度 */
    bool     quota_local;              /**< 本机查询结果优先于上位机转发 */
    bool     ai_local;                 /**< 本机独立语音状态优先于上位机转发 */
    bool     agent_valid;              /**< 上位机是否上报了 Agent 运行状态 */
    char     agent_name[HOST_AGENT_NAME_LEN];      /**< 当前 Agent 名称（如 "Gemini" / "DeepSeek"） */
    char     agent_state[HOST_AGENT_STATE_LEN];    /**< "idle"/"working"/"waiting_approval"/"completed" */
    char     agent_detail[HOST_AGENT_DETAIL_LEN];  /**< 当前工作状态/任务摘要 */
    app_host_media_t media;
    app_host_view_t view;
    char     ai_state[HOST_AI_STATE_LEN];
    char     ai_message[HOST_AI_MESSAGE_LEN];
    int64_t  received_ms;
} app_host_t;

/* ==========================================================================
 * 汇总快照
 * ========================================================================== */
typedef struct {
    int64_t       wall_time;      /**< 当前 Unix 时间（快照时刻） */
    struct tm     local;          /**< 本地时间（已按 TZ 转换） */
    app_weather_t weather;
    app_indoor_t  indoor;
    app_power_t   power;
    app_net_t     net;
    app_elec_t    elec;
    app_svc_t     svc[APP_SVC_COUNT];   /**< 天气 / MQTT / NTP 的连通性 */
    app_host_t    host;                 /**< 上位机推送（易失，收到后 30 秒有效） */
    app_prefs_t   prefs;
} app_snapshot_t;

/* ==========================================================================
 * 接口
 * ========================================================================== */

/** @brief 创建状态中枢（互斥锁 + 默认值）。 */
esp_err_t app_state_init(void);

/** @brief 取全局锁。所有写操作必须持锁。 */
bool app_state_lock(int timeout_ms);

/** @brief 释放全局锁。 */
void app_state_unlock(void);

/** @brief 直接访问内部结构（仅在持锁期间有效，不要保存指针）。 */
app_snapshot_t *app_state_raw(void);

/**
 * @brief 拷贝一份完整快照。
 *
 * 内部会刷新 wall_time / local 字段。这是 UI 唯一推荐的数据获取方式。
 */
void app_state_snapshot(app_snapshot_t *out);

/** 上位机增量合并由 HTTP handler 完成；提交时检查同会话序号并替换完整状态。 */
esp_err_t app_state_host_snapshot(app_host_t *out);
esp_err_t app_state_host_commit(const app_host_t *status);

/** 本机额度查询：index 0=Kimi月度，1=Kimi 5小时，2=DeepSeek。 */
void app_state_quota_provider_update(int index, const app_host_provider_t *provider);
void app_state_quota_clear(void);

/** 本机独立语音状态更新（离线于 PC 时同样在 RLCD AI 卡片实时显示）。 */
void app_state_local_voice_update(bool active, const char *state, const char *message);

/* --- 便捷写入接口（内部自动加锁） -------------------------------------- */

void app_state_set_indoor(float temp_c, float humidity, bool valid);
void app_state_set_power(float voltage, uint8_t percent, bool charging, bool valid);

/** 设置电源来源（同时更新省电模式标志；UI 的叶子图标依据它）。 */
void app_state_set_power_source(app_power_src_t src, bool save_mode);
void app_state_set_wifi(net_state_t state, int8_t rssi, const char *ip, const char *ssid);
void app_state_set_ntp(bool synced);
void app_state_set_ble(bool advertising, uint8_t clients);

/** @brief 标记天气开始/结束拉取。 */
void app_state_weather_begin(void);
void app_state_weather_fail(int err);

/**
 * @brief 预置城市名（还没拉到天气时界面显示用）。
 *
 * app_state_init() 里的默认值是硬编码的占位；本函数用配置里的真实城市名
 * 覆盖它，避免"配置是金湾、界面却显示北京"这种明显不对的初值。
 * 拉到天气后，weather_client 会再用和风 GeoAPI 返回的地名覆盖一次。
 */
void app_state_set_city(const char *city);

/**
 * @brief 提交一次成功的天气更新。
 *
 * @param w  已填好的天气数据（本函数会整体拷贝并加锁）
 */
void app_state_weather_commit(const app_weather_t *w);

/**
 * @brief 提交一条电费报文（MQTT 收到后调用）。
 *
 * 只覆盖数据字段；link_up 由 app_state_elec_link() 单独维护，
 * 这样断线时界面还能继续显示最后一次的余额。
 */
void app_state_elec_commit(const app_elec_t *e);

/** @brief 阈值变更后立即按新阈值刷新当前电费的 low 标志并触发重绘。 */
void app_state_elec_refresh_low(float low_kwh);

/** @brief 标记电费 MQTT 链路是否在线（只影响日志/诊断，不影响显示）。 */
void app_state_elec_link(bool up);

/**
 * @brief 记录一次外部服务的连通性尝试。
 *
 * @param id          APP_SVC_WEATHER / APP_SVC_MQTT / APP_SVC_NTP
 * @param ok          true = 本次成功
 * @param latency_ms  成功时的耗时（毫秒）；失败传 0
 * @param code        失败时的原始错误码（成功传 0）
 * @param reason      失败原因（中文，一句话）；成功传 NULL
 *
 * 成功时清空 reason 并刷新 at/latency；失败时保留上次成功的 at。
 */
void app_state_svc(app_svc_id_t id, bool ok, uint32_t latency_ms, int code,
                   const char *reason);

/**
 * @brief 标记"已发起、还没结果"（例如刚重启了 SNTP，正在等服务器响应）。
 *
 * 不增加 seq —— 网页上的"保存后重连测试"要等真正的结果，不能被"已发起"骗过去。
 */
void app_state_svc_pending(app_svc_id_t id, const char *reason);

/** @brief 取某个服务当前的 seq（测试前记基线用）。 */
uint32_t app_state_svc_seq(app_svc_id_t id);

/** @brief 修改界面偏好（只传需要改的字段，其余保持）。 */
void app_state_update_prefs(const app_prefs_t *patch);

/** @brief 切换右栏日程视图（今日/明日），返回切换后的值。 */
/**
 * @brief 右栏显示日期前后移动 delta 天（KEY/BOOT 单击用）。
 *
 * 结果被夹在 [SCHED_DAY_OFFSET_MIN, SCHED_DAY_OFFSET_MAX]；
 * 偏移量 0 表示今天。
 */
void app_state_sched_day_step(int delta);

/** @brief 回到今天（偏移量清零）。 */
void app_state_sched_day_reset(void);

/** @brief 切换 12/24 小时制，返回切换后的值。 */
bool app_state_toggle_hour_format(void);

/** @brief 把 "2026-10-14" 转成 "周三"。 */
void app_state_date_to_weekday(const char *date_iso, char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
