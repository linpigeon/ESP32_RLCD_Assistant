/**
 * @file proactive_alert.h
 * @brief 主动语音简报（早安/晚间）与本地异常告警引擎（气象预警/电费/低电量/室内环境）。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PROACTIVE_TEXT_LEN 384

typedef enum {
    PROACTIVE_BRIEF_AUTO = 0,
    PROACTIVE_BRIEF_MORNING,
    PROACTIVE_BRIEF_EVENING,
} proactive_brief_kind_t;

typedef struct {
    bool    morning_enabled;    /**< 早安简报开关（默认开） */
    uint8_t morning_hour;       /**< 早安时间：时 (0..23，默认 8) */
    uint8_t morning_min;        /**< 早安时间：分 (0..59，默认 0) */
    bool    evening_enabled;    /**< 晚间明日预告开关（默认开） */
    uint8_t evening_hour;       /**< 晚间时间：时 (0..23，默认 22) */
    uint8_t evening_min;        /**< 晚间时间：分 (0..59，默认 0) */
    bool     alert_weather;      /**< 气象预警新增主动播报（默认开） */
    bool     alert_elec;         /**< 宿舍电费低余额主动告警（默认开） */
    uint16_t elec_low_kwh;       /**< 电费低余额阈值 度 (0..200，默认 15；<=此值触发) */
    bool     alert_battery;      /**< 设备低电量主动告警（默认开） */
    uint8_t battery_low_pct;    /**< 低电量阈值 % (5..50，默认 15) */
    bool    alert_indoor;       /**< 室内温湿度异常告警（默认关，防误报） */
    bool    tts_enabled;        /**< 启用语音播报（关闭时仅弹屏显通知） */
    uint8_t dnd_start_hour;     /**< 免打扰开始小时 (0..23，默认 23) */
    uint8_t dnd_end_hour;       /**< 免打扰结束小时 (0..23，默认 8；起止相同则关闭) */
} proactive_config_t;

typedef struct {
    bool     morning_done_today;
    bool     evening_done_today;
    uint16_t alerts_today;
    int64_t  last_brief_at;
    int64_t  last_alert_at;
    char     last_brief_text[PROACTIVE_TEXT_LEN];
    char     last_alert_text[160];
} proactive_status_t;

/** @brief 初始化模块并从 NVS 加载配置（开机调用一次）。 */
esp_err_t proactive_alert_init(void);

/** @brief 读取当前配置副本（线程安全）。 */
void proactive_alert_get_config(proactive_config_t *out);

/** @brief 读取当前电费低余额报警阈值（度，线程安全）。 */
uint16_t proactive_alert_get_elec_low_kwh(void);

/** @brief 保存配置到 NVS 并立即生效（线程安全，兼容 PSRAM 栈调用）。 */
esp_err_t proactive_alert_save_config(const proactive_config_t *cfg);

/** @brief 读取运行态快照（供 /api/proactive/config 与 /api/state）。 */
void proactive_alert_get_status(proactive_status_t *out);

/** @brief 由 net_ops 主循环周期调用（约 5 秒一次）：检查定时简报与异常状态跳变。 */
void proactive_alert_tick(void);

/**
 * @brief 立即生成并触发一次语音简报（弹窗 + 语音播报，支持手动触发与自动定时复用）。
 * @param kind        PROACTIVE_BRIEF_AUTO 根据当前小时自动选早安/晚间
 * @param ignore_dnd  true 表示手动触发，忽略免打扰时段限制
 * @param out_text    可选，返回生成的简报正文
 * @param out_cap     out_text 缓冲区容量
 */
esp_err_t proactive_alert_trigger_brief(proactive_brief_kind_t kind, bool ignore_dnd,
                                        char *out_text, size_t out_cap);

/** @brief 立即触发一条测试异常告警（弹窗 + 语音播报，验证通道）。 */
esp_err_t proactive_alert_trigger_test_alert(char *out_text, size_t out_cap);

#ifdef __cplusplus
}
#endif
