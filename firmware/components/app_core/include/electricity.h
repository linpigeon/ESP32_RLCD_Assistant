/**
 * @file electricity.h
 * @brief 电费 MQTT 定时报告与 command/response 主动查询。
 *
 * 旧通道订阅 electricity/reminder 的 electricity_report；主动查询向
 * electricity/reminder/command 发布 query，并订阅 response 主题。
 * 两条通道都解析 rooms[0] 并提交 app_state。查询使用 requestId 去重，
 * 超时以相同指令重试，失败保留最后有效数据。
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 启动电费后台任务（核 0，优先级 3，栈 8KB）。 */
esp_err_t electricity_start(void);

/** 网页或上位机修改 MQTT 配置后，通知后台任务重连。 */
void electricity_reconfigure(void);

#ifdef __cplusplus
}
#endif
