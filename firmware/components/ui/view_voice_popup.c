/**
 * @file view_voice_popup.c
 * @brief 主界面居中紧凑语音交互浮窗（248x132，400x300 1bpp RLCD 高对比样式）：
 *        · 仅在 ai_state 为 listening / thinking / speaking / error 时弹出；
 *        · 对话结束回到 idle（或语音关闭）后立即隐藏并触发屏幕无残影重绘。
 */

#include "view_voice_popup.h"

#include <string.h>

#include "esp_timer.h"
#include "icons.h"
#include "ui_theme.h"

#define VOICE_POPUP_W   248
#define VOICE_POPUP_H   132
#define VOICE_POPUP_X   ((UI_W - VOICE_POPUP_W) / 2)   /* 76 */
#define VOICE_POPUP_Y   88                             /* 视觉居中，留出顶部状态栏与四周卡片 */

static lv_obj_t *s_shadow;
static lv_obj_t *s_card;
static lv_obj_t *s_pill_lbl;
static lv_obj_t *s_hint_lbl;
static lv_obj_t *s_body_lbl;

static int s_shown = -1;
static char s_cache_pill[20];
static char s_cache_hint[40];
static char s_cache_body[HOST_AI_MESSAGE_LEN];

static void set_cached(lv_obj_t *lbl, char *cache, size_t cap, const char *text)
{
    if (lbl == NULL || text == NULL || cap == 0) {
        return;
    }
    char trimmed[HOST_AI_MESSAGE_LEN];
    const size_t use_cap = (cap < sizeof(trimmed)) ? cap : sizeof(trimmed);
    ui_utf8_copy(trimmed, use_cap, text);
    if (strcmp(cache, trimmed) != 0) {
        (void)strlcpy(cache, trimmed, cap);
        lv_label_set_text(lbl, cache);
    }
}

static const char *localize_state(const char *state)
{
    if (state == NULL || state[0] == '\0' || strcmp(state, "idle") == 0) {
        return "待唤醒";
    }
    if (strcmp(state, "listening") == 0) {
        return "收音中";
    }
    if (strcmp(state, "thinking") == 0) {
        return "思考中";
    }
    if (strcmp(state, "speaking") == 0) {
        return "播报中";
    }
    if (strcmp(state, "error") == 0) {
        return "语音异常";
    }
    return state;
}

static const char *state_hint(const char *state)
{
    if (state == NULL) {
        return "";
    }
    if (strcmp(state, "speaking") == 0) {
        return "KEY 打断 · 说再见退出";
    }
    if (strcmp(state, "listening") == 0) {
        return "请说出指令 · 说再见退出";
    }
    if (strcmp(state, "thinking") == 0) {
        return "DeepSeek 处理中...";
    }
    if (strcmp(state, "error") == 0) {
        return "稍后自动返回";
    }
    return "";
}

void view_voice_popup_create(lv_obj_t *screen)
{
    memset(s_cache_pill, 0, sizeof(s_cache_pill));
    memset(s_cache_hint, 0, sizeof(s_cache_hint));
    memset(s_cache_body, 0, sizeof(s_cache_body));
    s_shown = -1;

    /* 硬边缘纯黑阴影（3px 偏移） */
    s_shadow = ui_create_panel(screen);
    lv_obj_set_pos(s_shadow, VOICE_POPUP_X + 3, VOICE_POPUP_Y + 3);
    lv_obj_set_size(s_shadow, VOICE_POPUP_W, VOICE_POPUP_H);
    lv_obj_set_style_radius(s_shadow, UI_RADIUS, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_shadow, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_shadow, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_shadow, 0, LV_PART_MAIN);
    lv_obj_add_flag(s_shadow, LV_OBJ_FLAG_HIDDEN);

    /* 弹窗主体：纯白底 + 2px 纯黑边框 */
    s_card = ui_create_panel(screen);
    lv_obj_set_pos(s_card, VOICE_POPUP_X, VOICE_POPUP_Y);
    lv_obj_set_size(s_card, VOICE_POPUP_W, VOICE_POPUP_H);
    lv_obj_set_style_radius(s_card, UI_RADIUS, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_card, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_card, UI_LINE, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_card, 2, LV_PART_MAIN);
    lv_obj_add_flag(s_card, LV_OBJ_FLAG_HIDDEN);

    const lv_coord_t inner_w = VOICE_POPUP_W - 4; /* 244 */
    const lv_coord_t pad = 10;
    const lv_coord_t cw = inner_w - pad * 2;      /* 224 */

    /* ---- 顶栏：麦克风图标 + 反色状态胶囊 + 右侧操作提示 ---------------- */
    lv_obj_t *ic = ui_create_icon(s_card, &icon_mic, UI_TEXT);
    lv_obj_set_pos(ic, pad - 1, 7);
    lv_obj_set_size(ic, 16, 16);

    lv_obj_t *pill = ui_create_panel(s_card);
    lv_obj_set_pos(pill, pad + 18, 7);
    lv_obj_set_size(pill, 52, 16);
    lv_obj_set_style_radius(pill, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(pill, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(pill, 0, LV_PART_MAIN);

    s_pill_lbl = ui_create_label(pill, "收音中", UI_FONT_TINY, UI_INVERT_TEXT);
    lv_obj_align(s_pill_lbl, LV_ALIGN_CENTER, 0, 0);

    s_hint_lbl = ui_create_label(s_card, "", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(s_hint_lbl, pad + 74, 9);
    lv_obj_set_width(s_hint_lbl, cw - 74);
    lv_obj_set_style_text_align(s_hint_lbl, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_hint_lbl, LV_LABEL_LONG_DOT);

    ui_create_hline(s_card, pad, 28, cw, UI_LINE_SOFT);

    /* ---- 正文区：14px 清晰 5 行正文（约 75~80 字） --------------------- */
    s_body_lbl = ui_create_label(s_card, "", UI_FONT_BODY, UI_TEXT);
    lv_obj_set_pos(s_body_lbl, pad + 1, 34);
    lv_obj_set_size(s_body_lbl, cw - 2, 84);
    lv_obj_set_style_text_line_space(s_body_lbl, 2, LV_PART_MAIN);
    lv_label_set_long_mode(s_body_lbl, LV_LABEL_LONG_DOT);
}

void view_voice_popup_update(const app_host_t *host, bool force)
{
    if (host == NULL || s_card == NULL || s_shadow == NULL) {
        return;
    }
    if (force) {
        memset(s_cache_pill, 0, sizeof(s_cache_pill));
        memset(s_cache_hint, 0, sizeof(s_cache_hint));
        memset(s_cache_body, 0, sizeof(s_cache_body));
    }

    const int64_t age_ms = esp_timer_get_time() / 1000 - host->received_ms;
    const bool fresh = host->valid && age_ms >= 0 && age_ms <= HOST_STALE_MS;
    const bool ai_fresh = fresh || host->ai_local;
    const bool active = ai_fresh && host->ai_state[0] != '\0' && strcmp(host->ai_state, "idle") != 0;

    if ((int)active != s_shown) {
        s_shown = (int)active;
        if (active) {
            lv_obj_remove_flag(s_shadow, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_card, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_card, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_shadow, LV_OBJ_FLAG_HIDDEN);
        }
        /* 弹窗显隐时触发全屏重绘，保证 1bpp Bayer 抖动无接缝残影 */
        lv_obj_t *scr = lv_obj_get_parent(s_card);
        if (scr != NULL) {
            lv_obj_invalidate(scr);
        }
    }

    if (!active) {
        return;
    }

    set_cached(s_pill_lbl, s_cache_pill, sizeof(s_cache_pill), localize_state(host->ai_state));
    set_cached(s_hint_lbl, s_cache_hint, sizeof(s_cache_hint), state_hint(host->ai_state));
    const char *msg = (host->ai_message[0] != '\0') ? host->ai_message : "请说出指令...";
    set_cached(s_body_lbl, s_cache_body, sizeof(s_cache_body), msg);
}
