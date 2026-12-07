/**
 * @file bsp_rtc.h
 * @brief 板载 PCF85063 实时时钟（I2C 0x51）。
 *
 * 作用：断网时也能给出正确时间。上电后若检测到 RTC 走时正常，
 *       先用 RTC 时间给系统打底（显示层立刻有内容），
 *       等 SNTP 同步成功后再回写校正 RTC。
 *
 * 注意：
 *   · 板载 RTC 备用电池位（PH1.0 可充电电池）需自行装配，
 *     否则掉电后 RTC 会清零 —— 此时 bsp_rtc_is_valid() 返回 false。
 *   · PCF85063 里保存的是**本地墙钟**（年/月/日/时/分/秒），不是 UTC。
 *     `bsp_rtc_load_into_system()` 用 mktime()、`bsp_rtc_sync_from_system()`
 *     用 localtime_r()，两者都依赖进程 TZ；调用前必须先
 *     `net_apply_timezone()`（app_main 在读 RTC 之前完成）。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_RTC_ADDR   0x51

/** 拆解后的日历时间。week: 0=周日 ... 6=周六 */
typedef struct {
    int year;    /**< 完整年份，如 2026 */
    int month;   /**< 1..12 */
    int day;     /**< 1..31 */
    int hour;    /**< 0..23 */
    int minute;  /**< 0..59 */
    int second;  /**< 0..59 */
    int week;    /**< 0..6 */
} bsp_rtc_time_t;

/** @brief 初始化 RTC：挂载设备、清 OS 标志、使能走时。 */
esp_err_t bsp_rtc_init(void);

/**
 * @brief 判断 RTC 里的时间是否可信。
 *
 * 依据是 OS（Oscillator Stop）标志：若曾掉电，该位会被置 1，时间不可信。
 */
bool bsp_rtc_is_valid(void);

/** @brief 设置时间（会自动计算星期并清除 OS 标志）。 */
esp_err_t bsp_rtc_set(const bsp_rtc_time_t *t);

/** @brief 读取时间。 */
esp_err_t bsp_rtc_get(bsp_rtc_time_t *out);

/* --- 便利函数 ----------------------------------------------------------- */

/** @brief 用当前系统时间（time()）回写 RTC，用于 SNTP 同步后校准。 */
esp_err_t bsp_rtc_sync_from_system(void);

/** @brief 把 RTC 时间写入系统时钟（settimeofday），用于开机快速起钟。 */
esp_err_t bsp_rtc_load_into_system(void);

/** @brief 由年月日推算星期（0=周日）。 */
int bsp_rtc_weekday(int year, int month, int day);

#ifdef __cplusplus
}
#endif
