/**
 * @file ui_theme.c
 * @brief 公共样式与控件工厂。
 *
 * 所有控件都手工设置样式（没有启用 LVGL 默认主题），
 * 这样在 1bit 反射屏上能完全掌控边框宽度、圆角与留白。
 */

#include "ui_theme.h"

#include "esp_log.h"
#include "lvgl.h"

/* ==========================================================================
 * 面板
 * ========================================================================== */
lv_obj_t *ui_create_panel(lv_obj_t *parent)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(obj, 0, LV_PART_MAIN);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLL_CHAIN);
    /* LVGL v9 默认就会把子对象裁剪到父对象范围内（默认不设
       LV_OBJ_FLAG_OVERFLOW_VISIBLE 即为裁剪）。这里显式确认一下：
       日程条目数多于可见行数时，多余的行会被切掉而不会画到面板外面。 */
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    return obj;
}

void ui_apply_card_style(lv_obj_t *obj)
{
    lv_obj_set_style_bg_color(obj, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(obj, UI_LINE, LV_PART_MAIN);
    lv_obj_set_style_border_width(obj, UI_BORDER_W, LV_PART_MAIN);
    lv_obj_set_style_border_opa(obj, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(obj, UI_RADIUS, LV_PART_MAIN);
    lv_obj_set_style_pad_all(obj, 0, LV_PART_MAIN);
}

/* ==========================================================================
 * 分隔线
 * ========================================================================== */
lv_obj_t *ui_create_hline(lv_obj_t *parent, lv_coord_t x, lv_coord_t y, lv_coord_t w,
                          lv_color_t color)
{
    lv_obj_t *line = ui_create_panel(parent);
    lv_obj_set_pos(line, x, y);
    lv_obj_set_size(line, w, UI_LINE_W);
    lv_obj_set_style_bg_color(line, color, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, LV_PART_MAIN);
    return line;
}

lv_obj_t *ui_create_vline(lv_obj_t *parent, lv_coord_t x, lv_coord_t y, lv_coord_t h,
                          lv_color_t color)
{
    lv_obj_t *line = ui_create_panel(parent);
    lv_obj_set_pos(line, x, y);
    lv_obj_set_size(line, UI_LINE_W, h);
    lv_obj_set_style_bg_color(line, color, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, LV_PART_MAIN);
    return line;
}

/* ==========================================================================
 * 文本
 * ========================================================================== */
lv_obj_t *ui_create_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                          lv_color_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_obj_remove_style_all(lbl);
    lv_label_set_text(lbl, text ? text : "");
    lv_obj_set_style_text_font(lbl, font ? font : UI_FONT_BODY, LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, color, LV_PART_MAIN);
    lv_obj_set_style_text_letter_space(lbl, 0, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(lbl, 0, LV_PART_MAIN);

    /* ★ 高度固定成"一行"（而不是 LV_SIZE_CONTENT）。
     *
     * LVGL 的 LV_LABEL_LONG_DOTS 触发条件是「文本高度 > 控件高度」——
     * 见 lv_label.c 的 lv_label_refr_text()：
     *     if(size.y > lv_area_get_height(&txt_coords) && ...) { 打省略号 }
     *
     * 高度若跟着文本自动长，控件高度会等于折行后的高度，条件永远不成立：
     *   1) 超宽标题不显示省略号，而是**折成两行**；
     *   2) 标签自己长到两行高，第二行正好画到下面那行（地点）上，
     *      真机上"日程标题和地点糊在一起"就是这么来的。
     *
     * 把高度钉死成 line_height 后：文本仍然按宽度折成两行（size.y = 2 行），
     * 两行 > 一行 → 走省略号分支，标签保持一行高，不会再压住下一行。
     *
     * 本工程所有 label 都是单行的（没有任何地方需要多行文本），所以这条
     * 规则放在这个公共工厂函数里最合适。 */
    lv_obj_set_height(lbl, lv_font_get_line_height(font ? font : UI_FONT_BODY));
    return lbl;
}

/* ==========================================================================
 * 图标
 *
 * 位图是 A8（255=前景，0=透明），配合 image_recolor 就能用任意颜色绘制。
 * 注意：recolor 颜色是"每个对象"的属性，换底色时必须逐个重设。
 * ========================================================================== */
lv_obj_t *ui_create_icon(lv_obj_t *parent, const void *src, lv_color_t color)
{
    lv_obj_t *img = lv_image_create(parent);
    lv_obj_remove_style_all(img);
    if (src) {
        lv_image_set_src(img, src);
    }
    lv_obj_set_style_image_recolor(img, color, LV_PART_MAIN);
    lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, LV_PART_MAIN);
    return img;
}

void ui_set_icon_color(lv_obj_t *icon, lv_color_t color)
{
    if (icon == NULL) {
        return;
    }
    lv_obj_set_style_image_recolor(icon, color, LV_PART_MAIN);
    lv_obj_set_style_image_recolor_opa(icon, LV_OPA_COVER, LV_PART_MAIN);
}

/* ==========================================================================
 * 全局样式：屏幕底色
 * ========================================================================== */
void ui_theme_apply_screen(lv_obj_t *scr)
{
    lv_obj_remove_style_all(scr);
    lv_obj_set_style_bg_color(scr, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_all(scr, 0, LV_PART_MAIN);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
}
