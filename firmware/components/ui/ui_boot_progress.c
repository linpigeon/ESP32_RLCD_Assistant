/**
 * @file ui_boot_progress.c
 * @brief 传统 BIOS POST 风格开机硬件自检界面（400x300 1bpp RLCD）：
 *        · 顶部反色 BIOS 标题栏 + CPU / 内存硬件摘要；
 *        · 12 行结构化硬件自检清单（模块名 | 实测详情 | 右对齐 [ OK ] / [WARN] / [FAIL]）；
 *        · 底部细进度条 + 自检结论（网络服务不阻塞开机，入主界面后后台静默检查）。
 */

#include "ui_boot_progress.h"

#include <stdio.h>
#include <string.h>

#include "boot_trace.h"
#include "bsp_lvgl.h"
#include "esp_attr.h"
#include "lvgl.h"
#include "ui_theme.h"

#define POST_MAX_ROWS 12

typedef struct {
    char module[24];
    char detail[72];
    ui_boot_status_t status;
    bool used;
} post_row_data_t;

static lv_obj_t *s_scr;
static lv_obj_t *s_hdr_cpu;
static lv_obj_t *s_hdr_mem;
static lv_obj_t *s_row_mod[POST_MAX_ROWS];
static lv_obj_t *s_row_det[POST_MAX_ROWS];
static lv_obj_t *s_row_st[POST_MAX_ROWS];
static lv_obj_t *s_prog_bar;
static lv_obj_t *s_footer;

static EXT_RAM_BSS_ATTR post_row_data_t s_rows[POST_MAX_ROWS];
static EXT_RAM_BSS_ATTR char s_cpu_buf[96];
static EXT_RAM_BSS_ATTR char s_mem_buf[96];
static EXT_RAM_BSS_ATTR char s_footer_buf[64];
static int s_pct;

static const char *status_badge(ui_boot_status_t st)
{
    switch (st) {
    case UI_BOOT_OK:   return "[ OK ]";
    case UI_BOOT_WARN: return "[WARN]";
    case UI_BOOT_FAIL: return "[FAIL]";
    default:           return "[ .. ]";
    }
}

void ui_boot_progress_init(void)
{
    memset(s_rows, 0, sizeof(s_rows));
    s_cpu_buf[0] = '\0';
    s_mem_buf[0] = '\0';
    s_footer_buf[0] = '\0';
    s_pct = 0;

    s_scr = lv_obj_create(NULL);
    lv_obj_t *scr = s_scr;
    lv_obj_set_style_bg_color(scr, UI_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* ---- 顶部反色 BIOS 标题条 ------------------------------------------ */
    lv_obj_t *hdr = ui_create_panel(scr);
    lv_obj_set_pos(hdr, 8, 6);
    lv_obj_set_size(hdr, 384, 20);
    lv_obj_set_style_radius(hdr, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(hdr, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(hdr, 0, LV_PART_MAIN);

    lv_obj_t *title = ui_create_label(hdr, "ESP32-S3 RLCD BIOS POST", &lv_font_cn_12, UI_INVERT_TEXT);
    lv_obj_set_pos(title, 6, 3);

    lv_obj_t *stamp = ui_create_label(hdr, __DATE__, &lv_font_cn_12, UI_INVERT_TEXT);
    lv_obj_set_pos(stamp, 260, 3);
    lv_obj_set_width(stamp, 118);
    lv_obj_set_style_text_align(stamp, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    /* ---- 硬件摘要两行（CPU / 内存） ------------------------------------ */
    s_hdr_cpu = ui_create_label(scr, "CPU: 正在探测...", &lv_font_cn_12, UI_TEXT);
    lv_obj_set_pos(s_hdr_cpu, 10, 30);
    lv_obj_set_width(s_hdr_cpu, 380);
    lv_label_set_long_mode(s_hdr_cpu, LV_LABEL_LONG_CLIP);

    s_hdr_mem = ui_create_label(scr, "MEM: 正在校验...", &lv_font_cn_12, UI_TEXT);
    lv_obj_set_pos(s_hdr_mem, 10, 45);
    lv_obj_set_width(s_hdr_mem, 380);
    lv_label_set_long_mode(s_hdr_mem, LV_LABEL_LONG_CLIP);

    ui_create_hline(scr, 8, 61, 384, UI_LINE);

    /* ---- 12 行结构化 POST 自检表 --------------------------------------- */
    for (int i = 0; i < POST_MAX_ROWS; i++) {
        const lv_coord_t y = 65 + i * 16;
        s_row_mod[i] = ui_create_label(scr, "", &lv_font_cn_12, UI_TEXT);
        lv_obj_set_pos(s_row_mod[i], 10, y);
        lv_obj_set_width(s_row_mod[i], 78);
        lv_label_set_long_mode(s_row_mod[i], LV_LABEL_LONG_CLIP);

        s_row_det[i] = ui_create_label(scr, "", &lv_font_cn_12, UI_TEXT);
        lv_obj_set_pos(s_row_det[i], 90, y);
        lv_obj_set_width(s_row_det[i], 254);
        lv_label_set_long_mode(s_row_det[i], LV_LABEL_LONG_CLIP);

        s_row_st[i] = ui_create_label(scr, "", &lv_font_cn_12, UI_TEXT);
        lv_obj_set_pos(s_row_st[i], 346, y);
        lv_obj_set_width(s_row_st[i], 44);
        lv_obj_set_style_text_align(s_row_st[i], LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    }

    /* ---- 底部进度条与状态提示 ------------------------------------------ */
    ui_create_hline(scr, 8, 264, 384, UI_LINE);

    s_prog_bar = lv_bar_create(scr);
    lv_obj_set_pos(s_prog_bar, 10, 272);
    lv_obj_set_size(s_prog_bar, 148, 10);
    lv_bar_set_range(s_prog_bar, 0, 100);
    lv_bar_set_value(s_prog_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_radius(s_prog_bar, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(s_prog_bar, 1, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_prog_bar, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_prog_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_prog_bar, UI_LINE, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_prog_bar, 1, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_prog_bar, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_prog_bar, UI_TEXT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_prog_bar, LV_OPA_COVER, LV_PART_INDICATOR);

    s_footer = ui_create_label(scr, "正在执行硬件自检...", &lv_font_cn_12, UI_TEXT);
    lv_obj_set_pos(s_footer, 166, 270);
    lv_obj_set_width(s_footer, 224);
    lv_obj_set_style_text_align(s_footer, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_footer, LV_LABEL_LONG_CLIP);

    lv_screen_load(scr);
    lv_refr_now(lv_display_get_default());
}

void ui_boot_progress_show(void)
{
    if (s_scr != NULL) {
        lv_screen_load(s_scr);
        lv_refr_now(lv_display_get_default());
    }
}

void ui_boot_progress_set_header(const char *cpu_line, const char *mem_line)
{
    if (cpu_line != NULL) {
        (void)snprintf(s_cpu_buf, sizeof(s_cpu_buf), "%s", cpu_line);
    }
    if (mem_line != NULL) {
        (void)snprintf(s_mem_buf, sizeof(s_mem_buf), "%s", mem_line);
    }
    if (!bsp_lvgl_lock(100)) {
        return;
    }
    if (s_scr != NULL) {
        if (cpu_line != NULL && s_hdr_cpu != NULL) {
            lv_label_set_text(s_hdr_cpu, s_cpu_buf);
        }
        if (mem_line != NULL && s_hdr_mem != NULL) {
            lv_label_set_text(s_hdr_mem, s_mem_buf);
        }
    }
    bsp_lvgl_unlock();
}

void ui_boot_progress_post(int row, const char *module, const char *detail, ui_boot_status_t status)
{
    if (row < 0 || row >= POST_MAX_ROWS) {
        return;
    }
    (void)snprintf(s_rows[row].module, sizeof(s_rows[row].module), "%s", module ? module : "");
    (void)snprintf(s_rows[row].detail, sizeof(s_rows[row].detail), "%s", detail ? detail : "");
    s_rows[row].status = status;
    s_rows[row].used = true;

    if (status != UI_BOOT_RUN) {
        char log_detail[96];
        (void)snprintf(log_detail, sizeof(log_detail), "%s %s", status_badge(status), s_rows[row].detail);
        boot_trace_log(s_rows[row].module, log_detail);
    }

    if (!bsp_lvgl_lock(100)) {
        return;
    }
    if (s_scr != NULL && s_row_mod[row] != NULL) {
        lv_label_set_text(s_row_mod[row], s_rows[row].module);
        lv_label_set_text(s_row_det[row], s_rows[row].detail);
        lv_label_set_text(s_row_st[row], status_badge(status));
        lv_refr_now(lv_display_get_default());
    }
    bsp_lvgl_unlock();
}

void ui_boot_progress_set_footer(int pct, const char *footer_text)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s_pct = pct;
    if (footer_text != NULL) {
        (void)snprintf(s_footer_buf, sizeof(s_footer_buf), "%s", footer_text);
    }
    if (!bsp_lvgl_lock(100)) {
        return;
    }
    if (s_scr != NULL) {
        if (s_prog_bar != NULL) {
            lv_bar_set_value(s_prog_bar, s_pct, LV_ANIM_OFF);
        }
        if (footer_text != NULL && s_footer != NULL) {
            lv_label_set_text(s_footer, s_footer_buf);
        }
        lv_refr_now(lv_display_get_default());
    }
    bsp_lvgl_unlock();
}

void ui_boot_progress_refresh(void)
{
    if (!bsp_lvgl_lock(100)) {
        return;
    }
    if (s_scr != NULL) {
        lv_refr_now(lv_display_get_default());
    }
    bsp_lvgl_unlock();
}

void ui_boot_progress_destroy(void)
{
    if (s_scr != NULL) {
        lv_obj_delete(s_scr);
        s_scr = NULL;
        s_hdr_cpu = NULL;
        s_hdr_mem = NULL;
        s_prog_bar = NULL;
        s_footer = NULL;
        for (int i = 0; i < POST_MAX_ROWS; i++) {
            s_row_mod[i] = NULL;
            s_row_det[i] = NULL;
            s_row_st[i] = NULL;
        }
    }
}
