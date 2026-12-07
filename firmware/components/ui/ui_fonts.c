#include "ui_fonts.h"

#include <stdio.h>

#include "boot_trace.h"
#include "bsp_lvgl.h"
#include "bsp_sdcard.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "ui_boot_progress.h"

static const char *TAG = "ui_fonts";
#define UI_FONT_MAX_BYTES  (4 * 1024 * 1024)

const lv_font_t *ui_font_cn_11 = &lv_font_cn_12;
const lv_font_t *ui_font_cn_14 = &lv_font_cn_12;
const lv_font_t *ui_font_cn_16 = &lv_font_cn_12;
const lv_font_t *ui_font_cn_18b = &lv_font_cn_12;
static int s_fonts_loaded = 0;

int ui_fonts_loaded_count(void)
{
    return s_fonts_loaded;
}

static void trace_font(const char *name, const char *result, uint32_t started_ms)
{
    char stage[40];
    char detail[48];
    (void)snprintf(stage, sizeof(stage), "字体 %s", name);
    (void)snprintf(detail, sizeof(detail), "%s  +%ums", result,
                   (unsigned)(boot_trace_elapsed_ms() - started_ms));
    boot_trace_log(stage, detail);
}

static void load_font(const lv_font_t **target, const char *name)
{
    const uint32_t started_ms = boot_trace_elapsed_ms();
    trace_font(name, "读取中", started_ms);

    char path[96];
    (void)snprintf(path, sizeof(path), "/sdcard/data/%s.bin", name);
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGW(TAG, "%s 不存在，%s 使用内置 cn_12", path, name);
        trace_font(name, "回退 cn_12", started_ms);
        return;
    }

    void *data = NULL;
    long size = -1;
    if (fseek(f, 0, SEEK_END) == 0) {
        size = ftell(f);
    }
    if (size <= 0 || size > UI_FONT_MAX_BYTES || fseek(f, 0, SEEK_SET) != 0) {
        ESP_LOGW(TAG, "%s 大小无效，%s 使用内置 cn_12", path, name);
        fclose(f);
        trace_font(name, "回退 cn_12", started_ms);
        return;
    }

    data = heap_caps_malloc((size_t)size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (data == NULL) {
        ESP_LOGW(TAG, "%s 临时缓冲分配失败，%s 使用内置 cn_12", path, name);
        fclose(f);
        trace_font(name, "回退 cn_12", started_ms);
        return;
    }
    const size_t got = fread(data, 1, (size_t)size, f);
    bool read_ok = got == (size_t)size && !ferror(f);
    if (fclose(f) != 0) {
        read_ok = false;
    }
    if (!read_ok) {
        ESP_LOGW(TAG, "%s 读取失败，%s 使用内置 cn_12", path, name);
        heap_caps_free(data);
        trace_font(name, "回退 cn_12", started_ms);
        return;
    }

    /* LVGL 渲染任务（核 1）已在运行且 LV_OS_NONE 为单线程；凡涉及 LVGL 堆/字体的
     * API 必须在 bsp_lvgl_lock() 内执行，SD 文件读取保持在锁外以免阻塞渲染。 */
    if (!bsp_lvgl_lock(-1)) {
        ESP_LOGW(TAG, "%s 获取 LVGL 锁失败，%s 使用内置 cn_12", path, name);
        heap_caps_free(data);
        trace_font(name, "回退 cn_12", started_ms);
        return;
    }
    lv_font_t *font = lv_binfont_create_from_buffer(data, (uint32_t)size);
    heap_caps_free(data);
    if (font == NULL) {
        bsp_lvgl_unlock();
        ESP_LOGW(TAG, "%s 格式无效，%s 使用内置 cn_12", path, name);
        trace_font(name, "回退 cn_12", started_ms);
        return;
    }
    lv_font_glyph_dsc_t dsc;
    const bool dsc_ok = lv_font_get_glyph_dsc(font, &dsc, 0x4E2D, 0) &&
                        dsc.box_w > 0 && dsc.box_h > 0;
    dsc.req_raw_bitmap = 1;
    const bool glyph_ok = dsc_ok && (font->get_glyph_bitmap(&dsc, NULL) != NULL);
    if (!glyph_ok) {
        lv_binfont_destroy(font);
        bsp_lvgl_unlock();
        ESP_LOGW(TAG, "%s 中文字形校验失败，%s 使用内置 cn_12", path, name);
        trace_font(name, "回退 cn_12", started_ms);
        return;
    }
    *target = font;
    s_fonts_loaded++;
    const int line_h = font->line_height;
    bsp_lvgl_unlock();
    ESP_LOGI(TAG, "%s 已从 SD 加载到 PSRAM（行高 %d）", name, line_h);
    trace_font(name, "OK", started_ms);
}

void ui_fonts_init(void)
{
    s_fonts_loaded = 0;
    if (!bsp_sdcard_is_mounted()) {
        ESP_LOGW(TAG, "SD 卡不可用，cn_11/14/16/18b 全部使用内置 cn_12");
        boot_trace_log("SD 字体", "全部回退 cn_12");
        return;
    }
    load_font(&ui_font_cn_11, "cn_11");
    load_font(&ui_font_cn_14, "cn_14");
    load_font(&ui_font_cn_16, "cn_16");
    load_font(&ui_font_cn_18b, "cn_18b");
}
