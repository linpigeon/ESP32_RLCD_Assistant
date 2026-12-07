/**
 * @file lunar.h
 * @brief 公历 → 农历换算 + 中国节日（纯计算，不依赖 LVGL / NVS / 网络）。
 *
 * 为什么需要它：
 *   右栏「今日日程」的副标题要显示「周六 · 农历九月初八」，
 *   节日横幅要显示「重阳节 · 2天后」——和图里的手机日历一致。
 *   这是纯日历逻辑，放 app_core 而不是 ui：不碰 LVGL，可以在 host 上单测。
 *
 * 实现要点：
 *   查表法（1901..2099，199 个 uint32），每年一个表项，编码三件事：
 *     bit[19:7]  12/13 个月的月大小（1 = 30 天，0 = 29 天）
 *     bit[23:20] 闰月月份（0 = 无闰月）
 *     bit[6:0]   春节距离当年 1 月 1 日的天数（配合 bit[6:5] 的 +31 修正）
 *   与 LVGL 自带 lv_calendar_chinese.c 用的是同一套表与算法（那份代码要开
 *   LV_USE_CALENDAR 才能用，本工程没开，而且我们只需要换算不需要控件）。
 *
 * 精度边界：
 *   · 1901-01-01 .. 2099-12-31 有效，超出范围 valid=false；
 *   · 1901..2099 内用 "能被 4 整除即闰年" 的简化规则是安全的
 *     （2100 不是闰年，但已经在范围外）。
 *
 * 节日：
 *   · 农历：春节 / 元宵节 / 端午节 / 中秋节 / 重阳节 / 腊八节 / 除夕
 *   · 公历：元旦 / 劳动节 / 国庆节
 *   闰月不过节（闰五月初五不是端午），除夕按"当月最后一天"判定，
 *   所以腊月 29 天、30 天两种年份都能命中。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 换算结果。所有字符串都是静态常量，不需要释放。 */
typedef struct {
    bool        valid;       /**< false = 日期超范围/非法，其余字段无意义 */
    int16_t     year;        /**< 农历年（春节前仍是上一年） */
    uint8_t     month;       /**< 农历月 1..12 */
    uint8_t     day;         /**< 农历日 1..30 */
    bool        leap;        /**< true = 闰月 */
    const char *year_ganzhi; /**< 干支纪年（不含"年"），如 "丙午" */
    const char *zodiac;      /**< 生肖，如 "马" */
    const char *month_name;  /**< "正月".."腊月"；闰月为 "闰四月" 这种 */
    const char *day_name;    /**< "初一".."三十" */
    const char *festival;    /**< 当天节日名；不是节日为 NULL */
    const char *solar_term;  /**< 当天二十四节气名（如 "大雪"、"冬至"）；非节气为 NULL */
    const char *cell_text;   /**< 月历格 2 字短标：节日短名 > 节气 > 初一显示月名(十一月写作"冬月") > 日名 */
} lunar_date_t;

/**
 * @brief 公历 → 农历。
 *
 * @param year   公历年（1901..2099）
 * @param month  公历月 1..12
 * @param day    公历日 1..31
 * @param out    输出；函数总会把 valid 置位到正确状态
 * @return true = 换算成功
 */
bool lunar_from_solar(int year, int month, int day, lunar_date_t *out);

/**
 * @brief 从指定公历日起向后找最近的节日（含当天）。
 *
 * @param year     起始公历年
 * @param month    起始公历月
 * @param day      起始公历日
 * @param max_days 最多向后看多少天（0 = 只看当天）
 * @param name     输出节日名（可为 NULL）
 * @param name_len name 缓冲区长度
 * @return 距起始日的天数（0 = 就是今天），没找到返回 -1
 */
int lunar_find_festival(int year, int month, int day, int max_days,
                        char *name, size_t name_len);

/**
 * @brief 某个农历月的天数（29 / 30），节日判定与自检用。
 * @return 天数；参数超范围返回 0
 */
int lunar_month_days(int lunar_year, int month, bool leap);

#ifdef __cplusplus
}
#endif
