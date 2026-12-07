/**
 * @file pm_ctl.h
 * @brief 电源管理（DFS）的薄封装。
 *
 * 结论先说（详见 docs/power_plan.md §8）：
 *   · ESP-IDF 的频率调节**不是按负载**，而是按 **PM 锁**：
 *     `esp_pm_impl_switch_mode()` 取"当前允许的最低模式"，没人持锁就降到
 *     min_freq_mhz。想"忙时高频"就得在忙的那段代码前后持锁。
 *   · WiFi / BLE / SPI 驱动自己会持锁，所以它们干活时频率会自己上去。
 *   · 我们的 LVGL 渲染不持锁就会永远跑在 80 MHz（199ms → 约 600ms），
 *     所以 bsp_lvgl 里渲染前后加了 `ESP_PM_CPU_FREQ_MAX` 锁（带滞回）。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 打开 DFS：满载 240 MHz，空闲 80 MHz。
 *
 * 不进 light sleep（那要 tickless idle + PSRAM half-sleep，风险另算）。
 * 未开启 CONFIG_PM_ENABLE 时是空实现，返回 ESP_OK。
 */
esp_err_t pm_ctl_start(void);

/** @brief 当前 CPU 频率（MHz）。没开 PM 时返回编译期默认值。 */
int pm_ctl_cpu_mhz(void);

/**
 * @brief 取"平均主频"与各档位占比（来自 esp_pm 的模式统计）。
 *
 * ★ 为什么不用瞬时 `esp_clk_cpu_freq()`：任何任务被唤醒时，中断都会先把
 *   rtos 锁拿回去 → 那一刻读到的必然是 240 MHz。实测 PM 统计里 33~43%
 *   时间在 80 MHz，但任务里怎么采都是 240 —— 纯观测者效应。
 *
 * @param avg_mhz  输出：按时间加权的平均主频（无数据时给当前值）
 * @param p80      输出：80 MHz 档位占比（%），可为 NULL
 * @param p240     输出：240 MHz 档位占比（%），可为 NULL
 */
void pm_ctl_freq_stats(int *avg_mhz, int *p80, int *p240);

/**
 * @brief 最近一次采样窗口内的平均主频（MHz）。
 *
 * 内部用 esp_pm 的模式时间做**两帧差分**，所以是"最近这一秒到底跑在多少"，
 * 而不是开机以来的累计平均。每调用一次前进一帧，建议 1 Hz 调用。
 */
int pm_ctl_recent_mhz(void);

/**
 * @brief 起一个后台任务，持 ESP_PM_CPU_FREQ_MAX 锁跑 ms 毫秒（测试用）。
 *
 * @param ms    持续时长（毫秒），会被夹到 [100, 30000]
 * @param core  绑到哪个核（0 或 1）
 * @param busy  true = 同时做满载计算；false = 只持锁不干活
 *
 * 用来在网页上直观看到 DFS 被拉高的过程：busy=false 时 CPU% 几乎不变但主频
 * 会立刻变 240；busy=true 时 CPU% 和主频一起上去。
 * 任务是一次性的，跑完自行删除；已有测试在跑时返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t pm_ctl_stress_start(int ms, int core, bool busy);

/** @brief 当前是否有测试在跑（网页显示用）。 */
bool pm_ctl_stress_running(void);

/* ==========================================================================
 * 活动窗口：决定"这一段时间要不要把频率拉满"
 *
 * 设计（来自用户）：完成首轮取数后进入空闲态，主频保持 80MHz，只留读秒与网页；
 * 按键、网页请求、定时刷新、全屏重绘这些"有活干"的时刻才临时拉高频率。
 * ========================================================================== */

/** 开一个活动窗口：ms 毫秒内 pm_ctl_is_active() 返回 true。 */
void pm_ctl_activity_ping(uint32_t ms);

/** 当前是否处于活动窗口内。 */
bool pm_ctl_is_active(void);

/** 活动窗口的总次数 / 累计时长（排障用）。 */
void pm_ctl_activity_stats(uint32_t *count, uint32_t *total_ms);

/**
 * @brief 切换手动省电模式，只调整 Wi-Fi 与界面刷新；CPU 始终固定 240 MHz。
 *
 * @param save true = 开启省电，false = 正常模式
 */
void pm_ctl_set_power_save(bool save);

/** @brief 当前是否处于省电模式。 */
bool pm_ctl_power_save(void);

/**
 * @brief 临时开关 light-sleep（排障/实验用，默认关）。
 *
 * 只有 CONFIG_PM_ENABLE + tickless 都开着才有意义。开之前请确认：
 * 屏幕能正常刷新、Wi-Fi 不断线 —— 这两件事在 light-sleep 下没有文档保证。
 */
void pm_ctl_set_light_sleep(bool on);

/** @brief 当前 light-sleep 是否开启。 */
bool pm_ctl_light_sleep(void);

/**
 * @brief 强制开关 light-sleep（**跳过"Wi-Fi 已连接"保护**，仅测试用）。
 *
 * 之前 `pm_ctl_set_light_sleep()` 在"Wi-Fi 连着"时会拒绝；但 `esp_wifi_stop()`
 * 之后 `net_is_connected()` 要等事件回调才变 false，所以测试接口里总是被拒 ——
 * 这解释了为什么 PM 统计里 light_sleep_counts 一直是 0。
 */
void pm_ctl_light_sleep_force(bool on);

/** @brief DFS 是否生效。 */
bool pm_ctl_enabled(void);

/** @brief 下限频率（MHz），用于网页展示；未开启时等于上限。 */
int pm_ctl_min_mhz(void);

/** @brief 核 0/1 的 idle 钩子被调用次数（排障：0 表示 idle 钩子链没跑）。 */
void pm_ctl_idle_hits(uint32_t *core0, uint32_t *core1);

/**
 * @brief 把 esp_pm 的模式统计与持锁清单打进日志（需要 CONFIG_PM_PROFILING=y）。
 *
 * 输出示例：
 *   Mode stats:  CPU_MAX 240MHz 1200000us(12%)  APB_MIN 80MHz 8800000us(88%)
 *   Lock bt: 0, CPU_FREQ_MAX, hold 0 times, ...
 */
void pm_ctl_dump(void);

/** @brief 把所有 esp_timer 打出来（排障 light-sleep 用）。 */
void pm_ctl_dump_timers(void);

#ifdef __cplusplus
}
#endif
