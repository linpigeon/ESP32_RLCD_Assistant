/**
 * @file bsp_text.c
 * @brief 自绘文字渲染器 —— 完全绕开 LVGL 的 label / 字形蒙版混合。
 *
 * ============================================================================
 * 为什么要有这个文件
 * ============================================================================
 * 背景：早期排查"文字花屏"时，用 L8 绘制缓冲 + 自定映射的配置下，
 * LVGL 的 label 输出是坏的（自造位图字体花、内置 Montserrat 也花），
 * 而纯色矩形 / canvas 直写像素正常。当时把字形**解码**与**混合**分开，
 * 只用 LVGL 的解码、自己写混合，于是有了本文件。
 *
 * ★ 现状（显示层按官方 Demo 重构之后）：
 *   显示层已改成官方 09_LVGL_V9_Test 的配置 —— RGB565 + FULL 渲染 +
 *   官方位序/极性。那条路是同一块面板上"确认能正常显示文字"的实现，
 *   因此 LVGL 自己的 label 现在是可用的主路径，本文件属于**保留的
 *   备用渲染器**：它绕开 blend 路径，适合在怀疑混合层时做对照。
 *
 *   也就是说：现在 UI 走 lv_label（见 components/ui/），
 *   本文件只在需要"完全不经过 LVGL 绘制流水线"时使用。
 *   它仍然只依赖两件事，且这两件事与上述配置无关：
 *     lv_font_get_glyph_dsc()           —— 查字形度量（adv_w/box/ofs）
 *     font->dsc 里的点阵（自己解 PLAIN/1bpp）
 *   不使用任何 lv_draw_sw_blend*，也不依赖 lv_label。
 *
 * ============================================================================
 * 坐标系
 * ============================================================================
 * 全部使用 **LVGL 屏幕坐标**：x 向右 0..399，y 向下 0..299。
 * 最终经 bsp_display_put_pixel() 落到面板（该函数内部处理 2x4 单元与位序）。
 *
 * 字形摆放沿用 LVGL 的约定，保证和 label 布局一致：
 *     letter_coords.x1 = pos.x + ofs_x
 *     letter_coords.y1 = pos.y + (line_height - base_line) - box_h - ofs_y
 * 其中 (line_height - base_line) 就是 ascent。
 */

#include "bsp_text.h"

#include <string.h>

#include "bsp_display.h"
#include "esp_log.h"

#include "lvgl.h"

static const char *TAG = "btext";

/* 复用的字形蒙版缓冲。A8，每像素 1 字节。
 * 最大字号 56px -> 字形 box 不超过 64x64；留足余量。 */
#define TEXT_MASK_MAX_W   96
#define TEXT_MASK_MAX_H   96
static uint8_t s_mask[TEXT_MASK_MAX_W * TEXT_MASK_MAX_H];

/* ==========================================================================
 * 单字形：解码出 A8 蒙版
 * ========================================================================== */
typedef struct {
    int32_t w;          /* 蒙版宽（像素） */
    int32_t h;          /* 蒙版高 */
    int32_t ofs_x;      /* 相对绘制原点的 x 偏移 */
    int32_t ofs_y;      /* LVGL 语义的 y 偏移 */
    int32_t adv_w;      /* 前进宽度（像素） */
    const uint8_t *mask;
} glyph_t;

/**
 * @brief 自己把 1bpp / PLAIN 的字形点阵解成 A8 蒙版。
 *
 * ★ 为什么不用 lv_font_get_bitmap_fmt_txt()：
 *   实测它在本工程里返回的是**纯噪声**——'0'、'8'、'4'、':' 解出来的东西
 *   一模一样（串口 dump 可见），说明它读到的不是该字形的数据。
 *   而字体文件里的点阵已被离线逐字节核对正确（tools 下的脚本能把 '0'
 *   还原成标准字形），所以这里直接按格式自己解，不经过 LVGL 的解码器。
 *
 * 格式（LVGL lv_font_fmt_txt，bitmap_format = PLAIN、bpp = 1）：
 *   font->dsc 是 lv_font_fmt_txt_dsc_t，其中
 *     glyph_bitmap   : 点阵字节数组
 *     glyph_dsc[gid] : 每个字形的 bitmap_index / box_w / box_h ...
 *   每行 **紧凑排列**：ceil(box_w / 8) 字节，高位在左（MSB = 最左像素）。
 *   注意 fdsc->stride 必须为 0 才是这种紧凑布局（生成器已保证）。
 */
static bool glyph_decode_plain1(const lv_font_t *font, uint32_t gid,
                                int32_t box_w, int32_t box_h,
                                uint8_t *out, int32_t out_stride)
{
    const lv_font_fmt_txt_dsc_t *fdsc = (const lv_font_fmt_txt_dsc_t *)font->dsc;
    if (fdsc == NULL || fdsc->bpp != 1 ||
        fdsc->bitmap_format != LV_FONT_FMT_TXT_PLAIN) {
        return false;
    }

    const lv_font_fmt_txt_glyph_dsc_t *gdsc = &fdsc->glyph_dsc[gid];
    const uint8_t *bits = &fdsc->glyph_bitmap[gdsc->bitmap_index];

    /* 按 LVGL lv_font_fmt_txt.c 的 1bpp PLAIN 位流规则解码：
     *   stride == 0 时按连续位流读取（对 box_w 为 8 的倍数与逐行对齐完全等价，
     *   对非 8 倍数宽度的通用 LVGL 1bpp 字体亦不会行偏或越界）。 */
    for (int32_t y = 0; y < box_h; y++) {
        uint8_t *dst = out + (size_t)y * (size_t)out_stride;
        for (int32_t x = 0; x < box_w; x++) {
            const size_t bit_idx = (fdsc->stride == 0)
                                       ? ((size_t)y * (size_t)box_w + (size_t)x)
                                       : ((size_t)y * (size_t)(((box_w + 7) / 8) * 8) + (size_t)x);
            const uint8_t byte = bits[bit_idx >> 3];
            const uint8_t bit = (uint8_t)(0x80u >> (bit_idx & 7u));
            dst[x] = (byte & bit) ? 0xFFu : 0x00u;
        }
    }
    return true;
}

/**
 * @brief 取一个字符的字形。
 *
 * @return true 表示取到（mask 有效）；false 表示字体里没有这个字。
 */
static bool glyph_load(const lv_font_t *font, uint32_t unicode, glyph_t *out)
{
    lv_font_glyph_dsc_t g;
    if (!lv_font_get_glyph_dsc(font, &g, unicode, 0)) {
        return false;
    }
    if (g.box_w == 0 || g.box_h == 0) {
        /* 空格一类：只占宽度，没有点阵 */
        out->w = 0;
        out->h = 0;
        out->ofs_x = g.ofs_x;
        out->ofs_y = g.ofs_y;
        out->adv_w = (int32_t)g.adv_w;
        out->mask = NULL;
        return true;
    }
    if (g.box_w > TEXT_MASK_MAX_W || g.box_h > TEXT_MASK_MAX_H) {
        ESP_LOGW(TAG, "字形 U+%04X 过大 %dx%d，跳过", (unsigned)unicode,
                 (int)g.box_w, (int)g.box_h);
        return false;
    }

    const lv_font_t *resolved = (g.resolved_font != NULL) ? g.resolved_font : font;
    if (!glyph_decode_plain1(resolved, g.gid.index, (int32_t)g.box_w, (int32_t)g.box_h,
                             s_mask, (int32_t)g.box_w)) {
        ESP_LOGW(TAG, "字形 U+%04X 解码失败（字体格式不支持）", (unsigned)unicode);
        return false;
    }

    out->w = g.box_w;
    out->h = g.box_h;
    out->ofs_x = g.ofs_x;
    out->ofs_y = g.ofs_y;
    out->adv_w = (int32_t)g.adv_w;
    out->mask = s_mask;
    return true;
}

/* ==========================================================================
 * 把一块 A8 蒙版贴到帧缓冲
 * ========================================================================== */
static void blit_mask(const uint8_t *mask, int32_t mw, int32_t mh,
                      int32_t dx, int32_t dy, int32_t stride)
{
    for (int32_t y = 0; y < mh; y++) {
        const int32_t py = dy + y;
        if (py < 0 || py >= RLCD_H) {
            continue;
        }
        const uint8_t *row = mask + (size_t)y * (size_t)stride;
        for (int32_t x = 0; x < mw; x++) {
            const int32_t px = dx + x;
            if (px < 0 || px >= RLCD_W) {
                continue;
            }
            /* 蒙版是 8bpp 覆盖率：>=128 认为出墨（纯黑白字体取值只有 0 / 255） */
            if (row[x] >= 128) {
                bsp_display_put_pixel(px, py, 1);
            }
        }
    }
}

/* ==========================================================================
 * 对外接口
 * ========================================================================== */
int32_t bsp_text_width(const lv_font_t *font, const char *text)
{
    if (font == NULL || text == NULL) {
        return 0;
    }
    int32_t w = 0;
    const uint8_t *p = (const uint8_t *)text;
    while (*p) {
        uint32_t cp = 0;
        uint8_t c = *p;
        if (c < 0x80) {
            cp = c;
            p += 1;
        } else if ((c & 0xE0) == 0xC0 && p[1]) {
            cp = ((uint32_t)(c & 0x1F) << 6) | (p[1] & 0x3F);
            p += 2;
        } else if ((c & 0xF0) == 0xE0 && p[1] && p[2]) {
            cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            p += 3;
        } else {
            p += 1;
            continue;
        }
        lv_font_glyph_dsc_t g;
        if (lv_font_get_glyph_dsc(font, &g, cp, 0)) {
            w += (int32_t)g.adv_w;
        }
    }
    return w;
}

void bsp_text_draw(const lv_font_t *font, int32_t x, int32_t y, const char *text)
{
    if (font == NULL || text == NULL) {
        return;
    }
    /* ascent = line_height - base_line */
    const int32_t ascent = (int32_t)font->line_height - (int32_t)font->base_line;
    int32_t pen = x;

    const uint8_t *p = (const uint8_t *)text;
    while (*p) {
        uint32_t cp = 0;
        uint8_t c = *p;
        if (c < 0x80) {
            cp = c;
            p += 1;
        } else if ((c & 0xE0) == 0xC0 && p[1]) {
            cp = ((uint32_t)(c & 0x1F) << 6) | (p[1] & 0x3F);
            p += 2;
        } else if ((c & 0xF0) == 0xE0 && p[1] && p[2]) {
            cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            p += 3;
        } else {
            p += 1;
            continue;
        }

        glyph_t gl;
        if (!glyph_load(font, cp, &gl)) {
            continue;
        }
        if (gl.mask != NULL) {
            /* LVGL 的字形摆放公式：
                 top = pos.y + ascent - box_h - ofs_y
               x 方向就是 ofs_x。 */
            const int32_t gx = pen + gl.ofs_x;
            const int32_t gy = y + ascent - gl.h - gl.ofs_y;
            blit_mask(gl.mask, gl.w, gl.h, gx, gy, gl.w);
        }
        pen += gl.adv_w;
    }
}

void bsp_text_draw_centered(const lv_font_t *font, int32_t cx, int32_t y, const char *text)
{
    const int32_t w = bsp_text_width(font, text);
    bsp_text_draw(font, cx - w / 2, y, text);
}

void bsp_text_draw_right(const lv_font_t *font, int32_t rx, int32_t y, const char *text)
{
    const int32_t w = bsp_text_width(font, text);
    bsp_text_draw(font, rx - w, y, text);
}
