/**
 * @file view_voice_popup.c
 * @brief 主界面居中紧凑语音交互浮窗（268x138，400x300 1bpp RLCD 高对比样式）：
 *        · 语音模式：左栏为「大肥鱼」标题 + 操作提示 + 正文；
 *                   右栏上方为 64x64 单色抖动头像，下方依次为 DeepSeek 标识与收音/对话状态胶囊；
 *        · 云推送模式：自动收起右侧头像栏，整宽展示推送标题、正文与倒计时；
 *        · 对话结束回到 idle 后立即隐藏并触发屏幕无残影重绘。
 */

#include "view_voice_popup.h"

#include <stdio.h>
#include <string.h>

#include "avatar_voice.h"
#include "esp_timer.h"
#include "icons.h"
#include "ui_theme.h"
#include "utodo_client.h"

#define VOICE_POPUP_W   280
#define VOICE_POPUP_H   144
#define VOICE_POPUP_X   ((UI_W - VOICE_POPUP_W) / 2)   /* 60 */
#define VOICE_POPUP_Y   81                             /* 视觉居中，留出顶栏与四周卡片 */

#define VP_PAD          10
#define VP_INNER_W      (VOICE_POPUP_W - 4)            /* 276 */
#define VP_FULL_CW      (VP_INNER_W - VP_PAD * 2)      /* 256 */
#define VP_VDIV_X       182                            /* 左右分栏竖线 */
#define VP_LEFT_W       (VP_VDIV_X - VP_PAD - 6)       /* 166 */
#define VP_SIDE_X       (VP_VDIV_X + 4)                /* 186 */
#define VP_SIDE_W       (VP_INNER_W - VP_SIDE_X - 8)   /* 82 */
#define VP_AVATAR_BOX   80                             /* 1px 框 + 1px 内留白 + 76px 头像 */

static lv_obj_t *s_shadow;
static lv_obj_t *s_card;
static lv_obj_t *s_ic;
static lv_obj_t *s_title_lbl;
static lv_obj_t *s_hint_lbl;
static lv_obj_t *s_hline;
static lv_obj_t *s_body_lbl;

/* 右侧栏（仅语音模式显示）：右上角头像 + DeepSeek + 收音状态胶囊 */
static lv_obj_t *s_vdiv;
static lv_obj_t *s_avatar_box;
static lv_obj_t *s_avatar_img;
static lv_obj_t *s_ds_lbl;
static lv_obj_t *s_pill;
static lv_obj_t *s_pill_lbl;

static int s_shown = -1;
static int s_mode_kind = -1; /* 0=voice, 1=push */
static int s_body_compact = -1;
static char s_cache_pill[20];
static char s_cache_hint[40];
static char s_cache_body[UTODO_ALERT_BODY_LEN];

static void set_cached(lv_obj_t *lbl, char *cache, size_t cap, const char *text)
{
    if (lbl == NULL || text == NULL || cap == 0) {
        return;
    }
    char trimmed[UTODO_ALERT_BODY_LEN];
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
        return "KEY打断·说再见";
    }
    if (strcmp(state, "listening") == 0) {
        return "说再见退出";
    }
    if (strcmp(state, "thinking") == 0) {
        return "处理中...";
    }
    if (strcmp(state, "error") == 0) {
        return "稍后返回";
    }
    return "";
}

void view_voice_popup_create(lv_obj_t *screen)
{
    memset(s_cache_pill, 0, sizeof(s_cache_pill));
    memset(s_cache_hint, 0, sizeof(s_cache_hint));
    memset(s_cache_body, 0, sizeof(s_cache_body));
    s_shown = -1;
    s_mode_kind = -1;
    s_body_compact = -1;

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

    /* ---- 左侧顶栏：麦克风图标 + 唤醒名“大肥鱼” + 右对齐提示 ----------- */
    s_ic = ui_create_icon(s_card, &icon_mic, UI_TEXT);
    lv_obj_set_pos(s_ic, VP_PAD - 1, 8);
    lv_obj_set_size(s_ic, 16, 16);

    s_title_lbl = ui_create_label(s_card, "大肥鱼", UI_FONT_BODY, UI_TEXT);
    lv_obj_set_pos(s_title_lbl, VP_PAD + 18, 6);
    lv_obj_set_width(s_title_lbl, 52);

    s_hint_lbl = ui_create_label(s_card, "", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(s_hint_lbl, VP_PAD + 70, 9);
    lv_obj_set_width(s_hint_lbl, VP_LEFT_W - 70);
    lv_obj_set_style_text_align(s_hint_lbl, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_hint_lbl, LV_LABEL_LONG_DOT);

    s_hline = ui_create_hline(s_card, VP_PAD, 29, VP_LEFT_W, UI_LINE_SOFT);

    /* ---- 左侧正文区：自动 14px / 12px 适配 4~6 行文本 ------------------- */
    s_body_lbl = ui_create_label(s_card, "", UI_FONT_BODY, UI_TEXT);
    lv_obj_set_pos(s_body_lbl, VP_PAD, 35);
    lv_obj_set_size(s_body_lbl, VP_LEFT_W, 96);
    lv_obj_set_style_text_line_space(s_body_lbl, 2, LV_PART_MAIN);
    lv_label_set_long_mode(s_body_lbl, LV_LABEL_LONG_DOT);

    /* ---- 右侧栏：竖分隔线 + 右上角 76x76 头像 + DeepSeek + 收音状态 ---- */
    s_vdiv = ui_create_vline(s_card, VP_VDIV_X, 7, 126, UI_LINE_SOFT);

    s_avatar_box = ui_create_panel(s_card);
    lv_obj_set_pos(s_avatar_box, VP_SIDE_X + (VP_SIDE_W - VP_AVATAR_BOX) / 2, 7);
    lv_obj_set_size(s_avatar_box, VP_AVATAR_BOX, VP_AVATAR_BOX);
    lv_obj_set_style_radius(s_avatar_box, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_avatar_box, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_avatar_box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_avatar_box, UI_LINE, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_avatar_box, 1, LV_PART_MAIN);

    s_avatar_img = ui_create_icon(s_avatar_box, &avatar_voice_76, UI_TEXT);
    lv_obj_set_size(s_avatar_img, 76, 76);
    lv_obj_set_pos(s_avatar_img, 1, 1);

    s_ds_lbl = ui_create_label(s_card, "DeepSeek", UI_FONT_SMALL, UI_TEXT);
    lv_obj_set_pos(s_ds_lbl, VP_SIDE_X, 91);
    lv_obj_set_width(s_ds_lbl, VP_SIDE_W);
    lv_obj_set_style_text_align(s_ds_lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

    s_pill = ui_create_panel(s_card);
    lv_obj_set_pos(s_pill, VP_SIDE_X + 4, 111);
    lv_obj_set_size(s_pill, VP_SIDE_W - 8, 18);
    lv_obj_set_style_radius(s_pill, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_pill, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_pill, 0, LV_PART_MAIN);

    s_pill_lbl = ui_create_label(s_pill, "收音中", UI_FONT_TINY, UI_INVERT_TEXT);
    lv_obj_align(s_pill_lbl, LV_ALIGN_CENTER, 0, 0);
}

static void apply_layout_mode(int kind)
{
    if (kind == 0) {
        /* 语音模式：左栏正文 + 右上角头像 / DeepSeek / 收音状态 */
        lv_obj_remove_flag(s_ic, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_title_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_vdiv, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_avatar_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_ds_lbl, LV_OBJ_FLAG_HIDDEN);

        lv_obj_set_pos(s_pill, VP_SIDE_X + 4, 111);
        lv_obj_set_size(s_pill, VP_SIDE_W - 8, 18);
        lv_obj_set_pos(s_hint_lbl, VP_PAD + 70, 9);
        lv_obj_set_width(s_hint_lbl, VP_LEFT_W - 70);
        lv_obj_set_width(s_hline, VP_LEFT_W);
        lv_obj_set_width(s_body_lbl, VP_LEFT_W);
    } else {
        /* 云推送模式：隐藏右侧头像栏，整宽展示推送通知 */
        lv_obj_add_flag(s_ic, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_title_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_vdiv, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_avatar_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_ds_lbl, LV_OBJ_FLAG_HIDDEN);

        lv_obj_set_pos(s_pill, VP_PAD, 7);
        lv_obj_set_size(s_pill, 56, 16);
        lv_obj_set_pos(s_hint_lbl, VP_PAD + 64, 9);
        lv_obj_set_width(s_hint_lbl, VP_FULL_CW - 64);
        lv_obj_set_width(s_hline, VP_FULL_CW);
        lv_obj_set_width(s_body_lbl, VP_FULL_CW);
    }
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
        s_body_compact = -1;
    }

    const int64_t age_ms = esp_timer_get_time() / 1000 - host->received_ms;
    const bool fresh = host->valid && age_ms >= 0 && age_ms <= HOST_STALE_MS;
    const bool ai_fresh = fresh || host->ai_local;
    const bool voice_active = ai_fresh && host->ai_state[0] != '\0' && strcmp(host->ai_state, "idle") != 0;

    char alert_title[UTODO_ALERT_TITLE_LEN] = { 0 };
    char alert_body[UTODO_ALERT_BODY_LEN] = { 0 };
    int alert_rem = 0;
    const bool push_active = !voice_active &&
                             utodo_client_get_alert(alert_title, sizeof(alert_title),
                                                    alert_body, sizeof(alert_body),
                                                    &alert_rem);
    const bool active = voice_active || push_active;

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

    const bool is_brief_alert = push_active &&
                                (strcmp(alert_title, "早安简报") == 0 ||
                                 strcmp(alert_title, "晚间简报") == 0);
    const bool is_anom_alert = push_active && (strcmp(alert_title, "异常告警") == 0);
    const int want_kind = (voice_active || is_brief_alert) ? 0 : 1;
    if (s_mode_kind != want_kind) {
        s_mode_kind = want_kind;
        apply_layout_mode(want_kind);
    }

    if (voice_active) {
        set_cached(s_pill_lbl, s_cache_pill, sizeof(s_cache_pill), localize_state(host->ai_state));
        set_cached(s_hint_lbl, s_cache_hint, sizeof(s_cache_hint), state_hint(host->ai_state));
        const char *msg = (host->ai_message[0] != '\0') ? host->ai_message : "我在 · 请说出指令...";
        const int compact = (strlen(msg) > 96) ? 1 : 0;
        if (compact != s_body_compact) {
            s_body_compact = compact;
            lv_obj_set_style_text_font(s_body_lbl, compact ? UI_FONT_SMALL : UI_FONT_BODY, LV_PART_MAIN);
            lv_obj_set_style_text_line_space(s_body_lbl, compact ? 1 : 2, LV_PART_MAIN);
        }
        set_cached(s_body_lbl, s_cache_body, sizeof(s_cache_body), msg);
    } else if (is_brief_alert) {
        set_cached(s_pill_lbl, s_cache_pill, sizeof(s_cache_pill), alert_title);
        char hint[32];
        snprintf(hint, sizeof(hint), "KEY关闭·%us", (unsigned)alert_rem % 100u);
        set_cached(s_hint_lbl, s_cache_hint, sizeof(s_cache_hint), hint);
        const int compact = (strlen(alert_body) > 90) ? 1 : 0;
        if (compact != s_body_compact) {
            s_body_compact = compact;
            lv_obj_set_style_text_font(s_body_lbl, compact ? UI_FONT_SMALL : UI_FONT_BODY, LV_PART_MAIN);
            lv_obj_set_style_text_line_space(s_body_lbl, compact ? 1 : 2, LV_PART_MAIN);
        }
        set_cached(s_body_lbl, s_cache_body, sizeof(s_cache_body), alert_body);
    } else if (is_anom_alert) {
        set_cached(s_pill_lbl, s_cache_pill, sizeof(s_cache_pill), "异常告警");
        char hint[32];
        snprintf(hint, sizeof(hint), "KEY 关闭 · %us", (unsigned)alert_rem % 100u);
        set_cached(s_hint_lbl, s_cache_hint, sizeof(s_cache_hint), hint);
        const int compact = (strlen(alert_body) > 130) ? 1 : 0;
        if (compact != s_body_compact) {
            s_body_compact = compact;
            lv_obj_set_style_text_font(s_body_lbl, compact ? UI_FONT_SMALL : UI_FONT_BODY, LV_PART_MAIN);
            lv_obj_set_style_text_line_space(s_body_lbl, compact ? 1 : 2, LV_PART_MAIN);
        }
        set_cached(s_body_lbl, s_cache_body, sizeof(s_cache_body), alert_body);
    } else {
        set_cached(s_pill_lbl, s_cache_pill, sizeof(s_cache_pill), "云推送");
        char hint[32];
        snprintf(hint, sizeof(hint), "KEY 关闭 · %us", (unsigned)alert_rem % 100u);
        set_cached(s_hint_lbl, s_cache_hint, sizeof(s_cache_hint), hint);
        if (s_body_compact != 0) {
            s_body_compact = 0;
            lv_obj_set_style_text_font(s_body_lbl, UI_FONT_BODY, LV_PART_MAIN);
            lv_obj_set_style_text_line_space(s_body_lbl, 2, LV_PART_MAIN);
        }
        char combined[UTODO_ALERT_TITLE_LEN + UTODO_ALERT_BODY_LEN + 4];
        if (alert_body[0] != '\0') {
            snprintf(combined, sizeof(combined), "%s\n%s", alert_title, alert_body);
        } else {
            (void)strlcpy(combined, alert_title, sizeof(combined));
        }
        set_cached(s_body_lbl, s_cache_body, sizeof(s_cache_body), combined);
    }
}
