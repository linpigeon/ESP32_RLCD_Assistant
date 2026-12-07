/**
 * @file bsp_text.h
 * @brief 自绘文字渲染器 —— 绕开 LVGL 的 label / 字形蒙版混合。
 *
 * 背景：本工程实测 LVGL 9.3 的文字渲染（含其内置 Montserrat 字体）输出是坏的，
 * 而字形**解码**是正确的、纯图形绘制也是正确的。因此这里只复用 LVGL 的
 * 字形解码，混合部分自己实现，把 A8 蒙版按阈值贴到 1bpp 帧缓冲上。
 *
 * 使用方式：
 *   1. UI 侧只需要记录"要在哪里画什么字"（bsp_text_* 直接写帧缓冲）；
 *   2. 在 LVGL 刷新回调里，先把缓冲区清成白底、再调用这些函数写字，
 *      最后才真正送面板。这样文字不会经过 LVGL 的绘制流水线。
 *
 * 坐标系与 UI 其余部分一致：x 向右 0..399，y 向下 0..299。
 */

#pragma once

#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 计算一行文字的像素宽度（按字体的 adv_w 累加，不做字距调整）。
 *
 * @param font 字体（如 &lv_font_cn_16）
 * @param text UTF-8 字符串
 * @return 宽度（像素）
 */
int32_t bsp_text_width(const lv_font_t *font, const char *text);

/**
 * @brief 在 (x, y) 处绘制一行文字，直接写入 1bpp 帧缓冲。
 *
 * 字形摆放沿用 LVGL 的约定，保证与原 label 布局一致：
 *     top = y + (line_height - base_line) - box_h - ofs_y
 *     left = pen + ofs_x
 *
 * @param font 字体
 * @param x    行首 x
 * @param y    行顶 y（即 LVGL 里 label 的 y）
 * @param text UTF-8 字符串
 */
void bsp_text_draw(const lv_font_t *font, int32_t x, int32_t y, const char *text);

/**
 * @brief 以 cx 为中心绘制一行文字。
 * @param cx 中心 x
 */
void bsp_text_draw_centered(const lv_font_t *font, int32_t cx, int32_t y, const char *text);

/**
 * @brief 以 rx 为右边界绘制一行文字。
 * @param rx 右边界 x
 */
void bsp_text_draw_right(const lv_font_t *font, int32_t rx, int32_t y, const char *text);

#ifdef __cplusplus
}
#endif
