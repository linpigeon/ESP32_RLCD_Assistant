/**
 * @file log_capture.h
 * @brief 把 ESP_LOG 的输出抄一份进环形缓冲，供内置网页查看。
 *
 * 实现方式：用 `esp_log_set_vprintf()` 接管日志输出，先格式化到栈缓冲，
 * 再（1）写进 PSRAM 里的环形缓冲，（2）调用原来的输出函数照常打到串口。
 * 所以串口行为完全不变，网页只是多了一个"旁路"。
 *
 * 为什么值得做：这块板子挂着设备上时看不到串口，出问题只能拔下来插线。
 * 有了它，浏览器里就能看到最近十几 KB 的开机日志和运行日志。
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动日志捕获（幂等）。
 *
 * @param ring_bytes 环形缓冲大小，建议 8~32 KB。缓冲从 PSRAM 分配，
 *                   PSRAM 不可用时退回内部 RAM；分配失败返回 ESP_ERR_NO_MEM。
 */
esp_err_t log_capture_start(size_t ring_bytes);

/**
 * @brief 取最近的日志尾部（按行对齐，不会从半行开始）。
 *
 * @param out    输出缓冲
 * @param cap    输出缓冲容量
 * @return       实际写入的字节数（不含结尾 '\0'）
 */
size_t log_capture_tail(char *out, size_t cap);

/** @brief 累计写入的字节数（网页用它判断有没有新日志）。 */
uint32_t log_capture_total(void);

#ifdef __cplusplus
}
#endif
