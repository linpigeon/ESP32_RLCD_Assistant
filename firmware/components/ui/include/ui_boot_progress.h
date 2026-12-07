#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UI_BOOT_RUN = 0,
    UI_BOOT_OK,
    UI_BOOT_WARN,
    UI_BOOT_FAIL,
} ui_boot_status_t;

void ui_boot_progress_init(void);
void ui_boot_progress_show(void);
void ui_boot_progress_set_header(const char *cpu_line, const char *mem_line);
void ui_boot_progress_post(int row, const char *module, const char *detail, ui_boot_status_t status);
void ui_boot_progress_set_footer(int pct, const char *footer_text);
void ui_boot_progress_refresh(void);
void ui_boot_progress_destroy(void);

#ifdef __cplusplus
}
#endif
