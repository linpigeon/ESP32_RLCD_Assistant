/**
 * @file icons_map.h
 * @brief 和风天气图标代码 → 本地单色点阵图标的映射。
 *
 * 和风图标代码（3 位）编码规则：百位表示类别，个位表示昼夜/强度变体。
 *   100-1xx  晴 / 多云 / 阴
 *   2xx      夜间变体（例如 150 = 晴(夜)）
 *   3xx      雨
 *   4xx      雪
 *   5xx      雾霾沙尘
 *   9xx      未知
 *
 * 本工程只准备了 11 个通用图标，把几十个细分代码归并到视觉上可区分的类别，
 * 因为 22x22 的 1bit 点阵画不出"小雨/中雨/大雨"的区别。
 */

#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 把和风图标代码映射到本地图标描述符。
 *
 * @param code      和风图标代码字符串，如 "101"、"150"
 * @param is_night  夜间上下文（用于 100→150 这类只有昼夜差异的编码）
 * @return lv_image_dsc_t 指针，永不为 NULL（未知代码返回 w_star）
 */
const lv_image_dsc_t *icon_map_weather(const char *code, bool is_night);

/** @brief 是否属于"有降水"的天气（用于决定是否加粗强调）。 */
bool icon_map_is_precip(const char *code);

#ifdef __cplusplus
}
#endif
