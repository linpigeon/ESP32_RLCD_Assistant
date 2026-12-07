/**
 * @file json_mem.h
 * @brief 把 cJSON 的分配器切到 PSRAM（在 app_main 最早期调用一次）。
 *
 * 背景见 json_mem.c 顶部注释：cJSON 默认用内部 RAM，194 条日程的
 * 解析树/打印缓冲约 100KB，会把内部堆吃光，导致 Wi-Fi 任务分配失败 abort。
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 用 cJSON_InitHooks() 注册"PSRAM 优先、内部 RAM 兜底"的 malloc/free。
 *
 * ★ 必须在**第一次使用 cJSON 之前**调用：cJSON 的 hook 是全局状态，
 *   中途切换会让前后分配的内存由不同分配器释放（堆立刻崩）。
 *   重复调用是安全的（幂等覆盖同一组 hook）。
 */
void app_json_mem_init(void);

#ifdef __cplusplus
}
#endif
