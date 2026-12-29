/**
 * @file utodo_client.h
 * @brief UniversityToDo 统一云服务端（cloud-server）板端客户端：
 *        支持一次性配对码换取设备 Token、定时拉取 /v1/device-brief 融合待办摘要，
 *        以及通过原生 POST /v1/sync 语音新建自建待办与勾选完成标记。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UTODO_URL_LEN        128
#define UTODO_TOKEN_LEN       96
#define UTODO_DEVID_LEN       40
#define UTODO_MAX_ITEMS       12
#define UTODO_ID_LEN          56
#define UTODO_TITLE_LEN       76
#define UTODO_META_LEN         44
#define UTODO_ERR_LEN          64
#define UTODO_ALERT_TITLE_LEN    64
#define UTODO_ALERT_BODY_LEN    384
#define UTODO_NOTIF_HISTORY_MAX   5

typedef struct {
    bool     enabled;
    char     server_url[UTODO_URL_LEN];
    char     token[UTODO_TOKEN_LEN];
    char     device_id[UTODO_DEVID_LEN];
    uint16_t interval_min;
    bool     push_tts_enabled;  /**< 收到云推送时是否自动语音播报 */
    bool     schedule_sync_enabled; /**< 自动从云端同步课表到本地日程 */
    uint8_t  dnd_start_hour;    /**< 免打扰开始小时 0..23（与结束相同表示关闭） */
    uint8_t  dnd_end_hour;      /**< 免打扰结束小时 0..23 */
} utodo_config_t;

typedef struct {
    char    kind[16];
    char    title[UTODO_ALERT_TITLE_LEN];
    char    body[160];
    int64_t received_at;        /**< Unix 秒时间戳 */
} utodo_notif_t;

typedef struct {
    char    id[UTODO_ID_LEN];
    char    title[UTODO_TITLE_LEN];
    char    meta[UTODO_META_LEN];
    int64_t due_at_ms;          /**< UTC 毫秒时间戳；0 = 无截止时间 */
    uint8_t priority;           /**< 0=low, 1=normal, 2=high, 3=urgent */
    bool    overdue;
    bool    is_platform;
} utodo_item_t;

typedef struct {
    bool         configured;
    bool         valid;
    bool         sse_online;
    bool         schedule_synced;
    int32_t      server_rev;
    int64_t      synced_ms;     /**< esp_timer_get_time() / 1000 */
    uint16_t     total_pending;
    uint16_t     overdue_count;
    uint16_t     due_today_count;
    uint16_t     due_3d_count;
    uint16_t     schedule_count;
    uint8_t      count;
    utodo_item_t items[UTODO_MAX_ITEMS];
    char         last_err[UTODO_ERR_LEN];
    uint32_t     version;       /**< 每次数据更新递增，供 UI 变更检测 */
} utodo_snapshot_t;

esp_err_t utodo_client_init(void);
void utodo_client_get_config(utodo_config_t *out);
esp_err_t utodo_client_save_config(const utodo_config_t *cfg);
bool utodo_client_url_valid(const char *url);

/** @brief 标记立即刷新（由 net_ops 循环中的 utodo_client_tick() 执行）。 */
void utodo_client_request_refresh(void);

/** @brief 由 net_ops 周期调用：联网且校时后按间隔拉取 /v1/device-brief。 */
void utodo_client_tick(void);

/** @brief 立即同步一次 /v1/device-brief（可在 net_ops / httpd / voice_net 同步调用）。 */
esp_err_t utodo_client_sync_now(char *err_out, size_t err_cap);

/** @brief 立即从 /v1/device-schedule 拉取展开课表并原子写入本地日程。 */
esp_err_t utodo_client_sync_schedule_now(char *err_out, size_t err_cap);

/** @brief 使用一次性配对码调用 POST /v1/auth/pair-exchange 换取独立设备 Token 并落盘。 */
esp_err_t utodo_client_pair(const char *server_url, const char *pair_code,
                            char *err_out, size_t err_cap);

/** @brief 通过 POST /v1/sync 新建一条自建待办（manual_todo）并刷新本地摘要。 */
esp_err_t utodo_client_create_todo(const char *title, int64_t due_at_ms,
                                   const char *priority, const char *note,
                                   char *err_out, size_t err_cap);

/** @brief 通过 POST /v1/sync 写入 local_flag (done:<id>) 并刷新本地摘要。 */
esp_err_t utodo_client_mark_done(const char *todo_id, bool done,
                                 char *err_out, size_t err_cap);

typedef struct {
    bool configured;
    bool valid;
    bool sse_online;
    bool has_error;
} utodo_status_brief_t;

/** @brief 读取当前待办摘要快照（线程安全；结构体约 2.3 KB，勿放小栈）。 */
void utodo_client_get_snapshot(utodo_snapshot_t *out);

/** @brief 读取轻量云同步状态摘要（供顶栏状态图标高频查询，无大栈开销）。 */
void utodo_client_get_brief(utodo_status_brief_t *out);

/** @brief 触发板端屏显提醒弹窗（云推送与主动简报/异常告警共用，KEY 短按可关闭）。 */
void utodo_client_show_alert(const char *title, const char *body, uint32_t ttl_ms);

/** @brief 查询当前是否有生效中的云推送提醒弹窗（自动 10 秒过期）。 */
bool utodo_client_get_alert(char *title_out, size_t title_cap,
                            char *body_out, size_t body_cap,
                            int *rem_sec_out);

/** @brief 手动关闭当前云推送提醒弹窗（如短按 KEY）。 */
void utodo_client_dismiss_alert(void);

/** @brief 读取最近收到的云推送历史（最新在前，供 DeepSeek 语音回看）。 */
size_t utodo_client_get_history(utodo_notif_t *out, size_t max_items);

/** @brief 触发一次本地云推送测试（写入历史 + 弹 10s 卡片 + 按配置播报 TTS）。 */
void utodo_client_trigger_test_push(const char *title, const char *body);

#ifdef __cplusplus
}
#endif
