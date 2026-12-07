#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const lv_font_t *ui_font_cn_11;
extern const lv_font_t *ui_font_cn_14;
extern const lv_font_t *ui_font_cn_16;
extern const lv_font_t *ui_font_cn_18b;

void ui_fonts_init(void);
int ui_fonts_loaded_count(void);

#ifdef __cplusplus
}
#endif
