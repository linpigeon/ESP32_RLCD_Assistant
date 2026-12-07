/**
 * @file sd_log.h
 * @brief 运行日志落 SD 卡：/sdcard/log/app.log（256KB 轮转，共 2 份）。
 *
 * 数据流：
 *   esp_log → log_capture.c 的钩子（环形缓冲）→ sd_log_feed() → 8KB PSRAM
 *   StreamBuffer → sdlog 任务（低优先级）→ 4KB 批量追加写 app.log。
 *
 * 约束（都为此处的实现设定了边界）：
 *   · sd_log_feed() 在日志钩子里被调用，**不能阻塞、不能 malloc、不能碰 Flash**；
 *     中断上下文直接返回；暂停期间直接丢弃。
 *   · 写失败 / 无卡 / 未挂载时丢弃并限频告警（30 秒一条），不得崩溃。
 *   · 每批写完立刻 fclose()，保证掉电后文件内容可读。
 *   · sdlog 任务自己产生的日志不会再入队（xTaskGetCurrentTaskHandle 比较），
 *     否则会出现"写日志失败→打日志→又写日志"的递归。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 启动 SD 日志任务（幂等）。无卡时只启动任务并降级丢弃，不影响启动。 */
void sd_log_start(void);

/** 暂停落盘（例如 OTA 读写期间）：暂停期间的新日志直接丢弃，不占缓冲。 */
void sd_log_pause(void);

/** 恢复落盘。与 sd_log_pause() 成对调用，可在任意 return 分支重复调用。 */
void sd_log_resume(void);

/** @return true 表示 sdlog 任务已成功创建并存活。 */
bool sd_log_is_running(void);

/** 与日志写批/轮转互斥地读取 app.log 尾部，out 由调用方提供。 */
esp_err_t sd_log_read_tail(char *out, size_t cap, size_t tail, size_t *out_len);

/**
 * @brief 日志钩子入口：把一行日志放进待写队列。
 *
 * @param line 日志文本（不一定以 '\n' 结尾）
 * @param len  字节数
 *
 * 该函数在中断上下文、暂停期间、未启动时都安全（直接返回）；
 * 队列满时丢弃这一行，不阻塞调用者。
 */
void sd_log_feed(const char *line, size_t len);

#ifdef __cplusplus
}
#endif
