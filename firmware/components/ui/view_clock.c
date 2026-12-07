/**
 * @file view_clock.c
 * @brief 左上区实现（方案 A，232x92）：
 *        左半：40px 大时钟 + 12px 日期/星期副行（有气象预警时原位切为反色预警胶囊）
 *        右半：22x22 轮廓天气图标 + 18px 温度 + 城市 + 天气风力 + 温差 & [水滴]湿度%
 */

#include "view_clock.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "esp_timer.h"
#include "icons.h"
#include "icons_map.h"
#include "ui_theme.h"

typedef struct {
    lv_obj_t *lbl_time;
    lv_obj_t *lbl_date;
    lv_obj_t *alert_pill;
    lv_obj_t *lbl_alert;

    lv_obj_t *img_wx;
    lv_obj_t *lbl_now;
    lv_obj_t *lbl_city;
    lv_obj_t *lbl_now_txt;
    lv_obj_t *lbl_range;      /* "15~24°" */
    lv_obj_t *img_humid;      /* 16x16 水滴图标（替代“湿”字） */
    lv_obj_t *lbl_hum;        /* "70%" */
} clock_view_t;

static clock_view_t s_v;

static char s_cache_time[12] = {0};
static char s_cache_date[24] = {0};
static char s_cache_city[24] = {0};
static char s_cache_alert[96] = {0};
static const lv_font_t *s_cache_alert_font = NULL;
static int s_alert_layout_mode = -1; /* -1: unset, 0: normal(无预警), 1: coexist(时钟上移+日期+预警三行同屏) */
static char s_cache_now[24] = {0};
static char s_cache_now_txt[48] = {0};
static const lv_font_t *s_cache_wx_txt_font = NULL;
static char s_cache_range[20] = {0};
static char s_cache_hum[12] = {0};
static const lv_font_t *s_cache_sub_font = NULL;
static const lv_image_dsc_t *s_cache_icon = NULL;

static lv_timer_t *s_boot_timer;

static void set_label_cached(lv_obj_t *lbl, char *cache, size_t cache_len, const char *text)
{
    if (lbl == NULL || text == NULL || cache_len == 0) {
        return;
    }
    char trimmed[96];
    const size_t use_cap = (cache_len < sizeof(trimmed)) ? cache_len : sizeof(trimmed);
    ui_utf8_copy(trimmed, use_cap, text);
    if (strcmp(cache, trimmed) == 0) {
        return;
    }
    (void)strlcpy(cache, trimmed, cache_len);
    lv_label_set_text(lbl, cache);
}

static int text_width_px(const lv_font_t *font, const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return 0;
    }
    lv_point_t size = {0, 0};
    lv_text_get_size(&size, text, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return (int)size.x;
}

void view_clock_create(lv_obj_t *parent)
{
    memset(&s_v, 0, sizeof(s_v));
    memset(s_cache_time, 0, sizeof(s_cache_time));
    memset(s_cache_date, 0, sizeof(s_cache_date));
    memset(s_cache_city, 0, sizeof(s_cache_city));
    memset(s_cache_alert, 0, sizeof(s_cache_alert));
    s_cache_alert_font = NULL;
    s_alert_layout_mode = -1;
    memset(s_cache_now, 0, sizeof(s_cache_now));
    memset(s_cache_now_txt, 0, sizeof(s_cache_now_txt));
    s_cache_wx_txt_font = NULL;
    memset(s_cache_range, 0, sizeof(s_cache_range));
    memset(s_cache_hum, 0, sizeof(s_cache_hum));
    s_cache_sub_font = NULL;
    s_cache_icon = NULL;

    /* ---- 左侧：46px 大时钟（-2px 字距紧凑饱满）+ 日期副行 / 预警胶囊 -- */
    s_v.lbl_time = ui_create_label(parent, "--:--", UI_FONT_CLOCK, UI_TEXT);
    lv_obj_set_pos(s_v.lbl_time, CLOCK_TIME_X, CLOCK_TIME_Y);
    lv_obj_set_style_text_letter_space(s_v.lbl_time, -2, LV_PART_MAIN);

    s_v.lbl_date = ui_create_label(parent, "--月--日", UI_FONT_SMALL, UI_TEXT);
    lv_obj_set_pos(s_v.lbl_date, CLOCK_DATE_X, CLOCK_DATE_Y - 1);
    lv_obj_set_width(s_v.lbl_date, CLOCK_DATE_W);
    lv_label_set_long_mode(s_v.lbl_date, LV_LABEL_LONG_DOT);

    s_v.alert_pill = ui_create_panel(parent);
    lv_obj_set_pos(s_v.alert_pill, CLOCK_ALERT_X, CLOCK_ALERT_Y);
    lv_obj_set_size(s_v.alert_pill, CLOCK_ALERT_W, CLOCK_ALERT_H);
    lv_obj_set_style_radius(s_v.alert_pill, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_v.alert_pill, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_v.alert_pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_v.alert_pill, 0, LV_PART_MAIN);
    lv_obj_add_flag(s_v.alert_pill, LV_OBJ_FLAG_HIDDEN);

    s_v.lbl_alert = ui_create_label(s_v.alert_pill, "", UI_FONT_SMALL, UI_INVERT_TEXT);
    lv_obj_set_width(s_v.lbl_alert, CLOCK_ALERT_W - 6);
    lv_obj_set_style_text_align(s_v.lbl_alert, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_label_set_long_mode(s_v.lbl_alert, LV_LABEL_LONG_DOT);
    lv_obj_align(s_v.lbl_alert, LV_ALIGN_CENTER, 0, 0);

    /* ---- 竖向分栏线 ---------------------------------------------------- */
    ui_create_vline(parent, CLOCK_SPLIT_X, 9, P_CLOCK_H - 20, UI_LINE_SOFT);

    /* ---- 右侧：图标 + 温度 + 城市 / 天气风力 / 温差 + [水滴]湿度% ------ */
    s_v.img_wx = ui_create_icon(parent, &w_cloudy, UI_TEXT);
    lv_obj_set_pos(s_v.img_wx, CLOCK_WX_ICON_X, CLOCK_WX_ICON_Y);
    lv_obj_set_size(s_v.img_wx, 22, 22);

    s_v.lbl_now = ui_create_label(parent, "--", UI_FONT_LARGE, UI_TEXT);
    lv_obj_set_pos(s_v.lbl_now, CLOCK_TEMP_X, CLOCK_TEMP_Y - 5);
    lv_obj_set_width(s_v.lbl_now, 46);

    s_v.lbl_city = ui_create_label(parent, "", UI_FONT_SMALL, UI_TEXT);
    lv_obj_set_pos(s_v.lbl_city, CLOCK_CITY_X, CLOCK_CITY_Y - 3);
    lv_obj_set_width(s_v.lbl_city, CLOCK_CITY_W);
    lv_obj_set_style_text_align(s_v.lbl_city, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_v.lbl_city, LV_LABEL_LONG_DOT);

    s_v.lbl_now_txt = ui_create_label(parent, "", UI_FONT_BODY, UI_TEXT);
    lv_obj_set_pos(s_v.lbl_now_txt, CLOCK_WX_X, CLOCK_WX_TXT_Y - 2);
    lv_obj_set_width(s_v.lbl_now_txt, CLOCK_WX_W);
    lv_obj_set_style_text_align(s_v.lbl_now_txt, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_v.lbl_now_txt, LV_LABEL_LONG_DOT);

    s_v.lbl_range = ui_create_label(parent, "", UI_FONT_BODY, UI_TEXT);
    lv_obj_set_pos(s_v.lbl_range, CLOCK_WX_X, CLOCK_WX_SUB_Y - 3);

    s_v.img_humid = ui_create_icon(parent, &icon_humid, UI_TEXT);
    lv_obj_set_size(s_v.img_humid, 16, 16);
    lv_obj_set_pos(s_v.img_humid, CLOCK_WX_X + CLOCK_WX_W - 36, CLOCK_WX_SUB_Y - 1);
    lv_obj_add_flag(s_v.img_humid, LV_OBJ_FLAG_HIDDEN);

    s_v.lbl_hum = ui_create_label(parent, "", UI_FONT_BODY, UI_TEXT);
    lv_obj_set_pos(s_v.lbl_hum, CLOCK_WX_X + CLOCK_WX_W - 22, CLOCK_WX_SUB_Y - 3);
}

void view_clock_set_seconds_enabled(bool enabled)
{
    (void)enabled;
}

void view_clock_apply_seconds_visibility(void)
{
}

bool view_clock_seconds_enabled(void)
{
    return false;
}

#define BOOT_ANIM_PERIOD_MS  45
#define BOOT_ANIM_SEGS_MS    260
#define BOOT_ANIM_LOCK_MS    520
#define BOOT_ANIM_LOCK_STEP  150
#define BOOT_ANIM_END_MS     1250

static uint32_t s_boot_frame = 0;
static char     s_real_time[8] = "--:--";

static char boot_digit(int slot, uint32_t ms)
{
    static const uint8_t pos[4] = { 0, 1, 3, 4 };
    const uint32_t lock_ms = BOOT_ANIM_LOCK_MS + (uint32_t)slot * BOOT_ANIM_LOCK_STEP;
    if (ms >= lock_ms) {
        const char c = s_real_time[pos[slot]];
        if (c >= '0' && c <= '9') {
            return c;
        }
    }
    return (char)('0' + (int)((s_boot_frame / 2 + (uint32_t)slot * 3) % 10));
}

static void boot_anim_show_extras(bool show)
{
    lv_obj_t *objs[] = { s_v.img_wx, s_v.lbl_now, s_v.lbl_city, s_v.lbl_now_txt,
                         s_v.lbl_range, s_v.img_humid, s_v.lbl_hum };
    for (size_t i = 0; i < sizeof(objs) / sizeof(objs[0]); i++) {
        if (objs[i] == NULL) {
            continue;
        }
        if (show) {
            if (objs[i] == s_v.img_humid && s_cache_hum[0] == '\0') {
                continue;
            }
            lv_obj_remove_flag(objs[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(objs[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void boot_anim_cb(lv_timer_t *timer)
{
    const uint32_t ms = ++s_boot_frame * BOOT_ANIM_PERIOD_MS;
    if (ms >= BOOT_ANIM_END_MS) {
        lv_timer_delete(timer);
        s_boot_timer = NULL;
        memset(s_cache_time, 0, sizeof(s_cache_time));
        lv_label_set_text(s_v.lbl_time, s_real_time);
        boot_anim_show_extras(true);
        return;
    }

    char buf[8];
    if (ms < BOOT_ANIM_SEGS_MS) {
        (void)strlcpy(buf, "88:88", sizeof(buf));
    } else {
        buf[0] = boot_digit(0, ms);
        buf[1] = boot_digit(1, ms);
        buf[2] = ':';
        buf[3] = boot_digit(2, ms);
        buf[4] = boot_digit(3, ms);
        buf[5] = '\0';
    }
    lv_label_set_text(s_v.lbl_time, buf);
}

void view_clock_start_boot_anim(void)
{
    if (s_v.lbl_time == NULL || s_boot_timer != NULL) {
        return;
    }
    s_boot_frame = 0;
    s_boot_timer = lv_timer_create(boot_anim_cb, BOOT_ANIM_PERIOD_MS, NULL);
    if (s_boot_timer == NULL) {
        return;
    }
    memset(s_cache_time, 0, sizeof(s_cache_time));
    boot_anim_show_extras(false);
    lv_label_set_text(s_v.lbl_time, "88:88");
}

static void extract_compact_alert_title(const char *raw, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (raw == NULL || raw[0] == '\0') {
        return;
    }
    /* 去掉“XX市气象台发布/更新”前缀，直达核心预警内容 */
    const char *p = raw;
    static const char *const kMarkers[] = { "继续发布", "发布", "更新" };
    for (size_t i = 0; i < sizeof(kMarkers) / sizeof(kMarkers[0]); i++) {
        const char *hit = strstr(p, kMarkers[i]);
        if (hit != NULL) {
            p = hit + strlen(kMarkers[i]);
        }
    }
    ui_utf8_copy(out, cap, p);
    /* 去掉尾部冗余“信号”二字（如“大风蓝色预警信号”→“大风蓝色预警”） */
    const size_t len = strlen(out);
    const char *tail = "信号";
    const size_t tlen = strlen(tail);
    if (len > tlen && memcmp(out + len - tlen, tail, tlen) == 0) {
        out[len - tlen] = '\0';
    }
}

static void update_alert_or_date(const app_snapshot_t *snap)
{
    static const struct {
        const char *code;
        const char *cn_full;
        const char *cn_short;
    } k_colors[] = {
        { "blue",   "蓝色", "蓝" }, { "yellow", "黄色", "黄" },
        { "orange", "橙色", "橙" }, { "red",    "红色", "红" },
        { "white",  "白色", "白" }, { "black",  "黑色", "黑" },
        { "gray",   "灰色", "灰" }, { "grey",   "灰色", "灰" },
    };
    static const char *const k_wday[7] = {
        "周日", "周一", "周二", "周三", "周四", "周五", "周六"
    };

    const weather_alert_t *active_list[WEATHER_ALERT_MAX];
    int active_count = 0;
    const int lim = (snap->weather.alert_count < WEATHER_ALERT_MAX)
                        ? snap->weather.alert_count
                        : WEATHER_ALERT_MAX;
    for (int i = 0; i < lim; i++) {
        if (snap->weather.alerts[i].active) {
            active_list[active_count++] = &snap->weather.alerts[i];
        }
    }

    /* 日期/星期始终更新并常驻显示；有预警时将 46px 时钟上移 9px 腾出空间三行同屏 */
    const struct tm *t = &snap->local;
    const int wd = (t->tm_wday >= 0 && t->tm_wday < 7) ? t->tm_wday : 0;
    char date_buf[24];
    snprintf(date_buf, sizeof(date_buf), "%u月%u日 %s",
             (unsigned)(t->tm_mon + 1) % 100u,
             (unsigned)t->tm_mday % 100u,
             k_wday[wd]);
    set_label_cached(s_v.lbl_date, s_cache_date, sizeof(s_cache_date), date_buf);
    lv_obj_remove_flag(s_v.lbl_date, LV_OBJ_FLAG_HIDDEN);

    const int want_mode = (active_count > 0) ? 1 : 0;
    if (s_alert_layout_mode != want_mode) {
        s_alert_layout_mode = want_mode;
        if (want_mode == 1) {
            /* 46px 字模顶部自带 13px 空白上留白，上移至 y=-6 时实际墨迹落在 y=7..43 */
            lv_obj_set_y(s_v.lbl_time, CLOCK_TIME_Y - 9);
            lv_obj_set_y(s_v.lbl_date, 47);
            lv_obj_set_y(s_v.alert_pill, 67);
            lv_obj_remove_flag(s_v.alert_pill, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_set_y(s_v.lbl_time, CLOCK_TIME_Y);
            lv_obj_set_y(s_v.lbl_date, CLOCK_DATE_Y - 1);
            lv_obj_add_flag(s_v.alert_pill, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (active_count > 0) {
        /* 多条预警并存时每 8 秒轮播一条，并附带 1/2 序号 */
        const int idx = (active_count > 1)
                            ? (int)((esp_timer_get_time() / 8000000LL) % active_count)
                            : 0;
        const weather_alert_t *a = active_list[idx];
        char suf_sp[12] = "";
        char suf_tight[12] = "";
        if (active_count > 1) {
            const unsigned cur_no = (unsigned)(idx + 1) % 10u;
            const unsigned tot_no = (unsigned)active_count % 10u;
            snprintf(suf_sp, sizeof(suf_sp), " %u/%u", cur_no, tot_no);
            snprintf(suf_tight, sizeof(suf_tight), "%u/%u", cur_no, tot_no);
        }

        const int max_w = CLOCK_ALERT_W - 6;
        const lv_font_t *font_std = UI_FONT_SMALL;
        const lv_font_t *font_cmp = UI_FONT_TINY ? UI_FONT_TINY : UI_FONT_SMALL;
        const lv_font_t *chosen_font = font_std;
        char text[96];

        if (a->type[0] != '\0') {
            const char *c_full = "";
            const char *c_short = "";
            for (size_t i = 0; i < sizeof(k_colors) / sizeof(k_colors[0]); i++) {
                if (strcasecmp(a->color, k_colors[i].code) == 0) {
                    c_full = k_colors[i].cn_full;
                    c_short = k_colors[i].cn_short;
                    break;
                }
            }
            /* 四档自适应：优先 12px 完整文案 → 11px 完整文案 → 11px 紧凑等级(“黄警”) → 11px 去“! ” */
            char cand[96];
            snprintf(text, sizeof(text), "! %s%s预警%s", a->type, c_full, suf_sp);
            if (text_width_px(font_std, text) <= max_w) {
                chosen_font = font_std;
            } else if (text_width_px(font_cmp, text) <= max_w) {
                chosen_font = font_cmp;
            } else {
                snprintf(cand, sizeof(cand), "! %s%s警%s", a->type, c_short, suf_sp);
                if (text_width_px(font_cmp, cand) <= max_w) {
                    (void)strlcpy(text, cand, sizeof(text));
                    chosen_font = font_cmp;
                } else {
                    snprintf(text, sizeof(text), "%s%s警%s", a->type, c_short, suf_tight);
                    chosen_font = font_cmp;
                }
            }
        } else if (a->title[0] != '\0') {
            char clean[WEATHER_ALERT_TITLE_LEN];
            extract_compact_alert_title(a->title, clean, sizeof(clean));
            snprintf(text, sizeof(text), "! %s%s", clean[0] ? clean : a->title, suf_sp);
            if (text_width_px(font_std, text) <= max_w) {
                chosen_font = font_std;
            } else if (text_width_px(font_cmp, text) <= max_w) {
                chosen_font = font_cmp;
            } else {
                snprintf(text, sizeof(text), "%s%s", clean[0] ? clean : a->title, suf_tight);
                chosen_font = font_cmp;
            }
        } else {
            snprintf(text, sizeof(text), "! 气象预警%s", suf_sp);
            chosen_font = font_std;
        }

        if (s_cache_alert_font != chosen_font) {
            s_cache_alert_font = chosen_font;
            lv_obj_set_style_text_font(s_v.lbl_alert, chosen_font, LV_PART_MAIN);
            lv_obj_align(s_v.lbl_alert, LV_ALIGN_CENTER, 0, 0);
        }
        set_label_cached(s_v.lbl_alert, s_cache_alert, sizeof(s_cache_alert), text);
    }
}

void view_clock_update(const app_snapshot_t *snap, bool force)
{
    if (snap == NULL) {
        return;
    }

    if (force) {
        memset(s_cache_time, 0, sizeof(s_cache_time));
        memset(s_cache_date, 0, sizeof(s_cache_date));
        memset(s_cache_city, 0, sizeof(s_cache_city));
        memset(s_cache_alert, 0, sizeof(s_cache_alert));
        s_cache_alert_font = NULL;
        s_alert_layout_mode = -1;
        memset(s_cache_now, 0, sizeof(s_cache_now));
        memset(s_cache_now_txt, 0, sizeof(s_cache_now_txt));
        s_cache_wx_txt_font = NULL;
        memset(s_cache_range, 0, sizeof(s_cache_range));
        memset(s_cache_hum, 0, sizeof(s_cache_hum));
        s_cache_sub_font = NULL;
        s_cache_icon = NULL;
    }

    char buf[32];
    const struct tm *t = &snap->local;
    if (snap->prefs.time_24h) {
        snprintf(buf, sizeof(buf), "%02d:%02d", t->tm_hour, t->tm_min);
    } else {
        int h12 = t->tm_hour % 12;
        if (h12 == 0) {
            h12 = 12;
        }
        snprintf(buf, sizeof(buf), "%d:%02d", h12, t->tm_min);
    }
    (void)strlcpy(s_real_time, buf, sizeof(s_real_time));
    if (s_boot_timer == NULL) {
        set_label_cached(s_v.lbl_time, s_cache_time, sizeof(s_cache_time), buf);
    }

    update_alert_or_date(snap);
    set_label_cached(s_v.lbl_city, s_cache_city, sizeof(s_cache_city), snap->weather.city);

    const bool is_night = (t->tm_hour < 6 || t->tm_hour >= 18);
    const lv_image_dsc_t *ic = snap->weather.now.valid
                                   ? icon_map_weather(snap->weather.now.icon, is_night)
                                   : &w_star;
    if (ic != s_cache_icon) {
        s_cache_icon = ic;
        lv_image_set_src(s_v.img_wx, ic);
    }

    char now[24];
    if (snap->weather.now.valid) {
        const int temp = snap->prefs.celsius ? snap->weather.now.temp
                                             : (int)(snap->weather.now.temp * 9 / 5 + 32);
        snprintf(now, sizeof(now), "%d°", temp);
    } else if (snap->weather.fetching) {
        (void)strlcpy(now, "--", sizeof(now));
    } else {
        (void)strlcpy(now, snap->net.wifi_state == NET_STATE_CONNECTED ? "--" : "无网", sizeof(now));
    }
    set_label_cached(s_v.lbl_now, s_cache_now, sizeof(s_cache_now), now);
    const lv_font_t *want = (text_width_px(UI_FONT_LARGE, now) > 40) ? UI_FONT_BODY : UI_FONT_LARGE;
    if (lv_obj_get_style_text_font(s_v.lbl_now, LV_PART_MAIN) != want) {
        lv_obj_set_style_text_font(s_v.lbl_now, want, LV_PART_MAIN);
    }

    /* ---- 天气风力行 ---------------------------------------------------- */
    char wx_txt[48] = "";
    const int humidity = snap->weather.now.valid
                             ? (snap->weather.now.humidity < 0
                                    ? 0
                                    : (snap->weather.now.humidity > 100 ? 100 : snap->weather.now.humidity))
                             : -1;
    if (snap->weather.now.valid) {
        const int ws = (snap->weather.day_count > 0 && snap->weather.days[0].wind_scale > 0)
                           ? snap->weather.days[0].wind_scale
                           : snap->weather.now.wind_scale;
        if (ws > 0) {
            snprintf(wx_txt, sizeof(wx_txt), "%s %d级", snap->weather.now.text, ws);
        } else {
            (void)strlcpy(wx_txt, snap->weather.now.text, sizeof(wx_txt));
        }
    } else if (snap->weather.fetching) {
        (void)strlcpy(wx_txt, "获取中", sizeof(wx_txt));
    } else if (snap->net.wifi_state != NET_STATE_CONNECTED) {
        (void)strlcpy(wx_txt, "等待网络", sizeof(wx_txt));
    }
    const lv_font_t *wx_font = (text_width_px(UI_FONT_BODY, wx_txt) <= CLOCK_WX_W)
                                   ? UI_FONT_BODY
                                   : UI_FONT_SMALL;
    if (s_cache_wx_txt_font != wx_font) {
        s_cache_wx_txt_font = wx_font;
        lv_obj_set_style_text_font(s_v.lbl_now_txt, wx_font, LV_PART_MAIN);
        lv_obj_set_y(s_v.lbl_now_txt, (wx_font == UI_FONT_BODY) ? (CLOCK_WX_TXT_Y - 2) : (CLOCK_WX_TXT_Y - 1));
    }
    set_label_cached(s_v.lbl_now_txt, s_cache_now_txt, sizeof(s_cache_now_txt), wx_txt);

    /* ---- 温差 + [水滴图标]湿度%（优先 14px，超宽整体降 12px 保证基线对齐） */
    char range[20] = "";
    char hum[12] = "";
    if (snap->weather.day_count > 0) {
        const weather_day_t *d = &snap->weather.days[0];
        const int tmax = snap->prefs.celsius ? d->temp_max : (int)(d->temp_max * 9 / 5 + 32);
        const int tmin = snap->prefs.celsius ? d->temp_min : (int)(d->temp_min * 9 / 5 + 32);
        snprintf(range, sizeof(range), "%d~%d°", tmin, tmax);
    }
    if (humidity >= 0) {
        snprintf(hum, sizeof(hum), "%d%%", humidity);
    }
    set_label_cached(s_v.lbl_range, s_cache_range, sizeof(s_cache_range), range);
    set_label_cached(s_v.lbl_hum, s_cache_hum, sizeof(s_cache_hum), hum);

    const lv_coord_t r14 = (lv_coord_t)text_width_px(UI_FONT_BODY, s_cache_range);
    const lv_coord_t h14 = (lv_coord_t)text_width_px(UI_FONT_BODY, s_cache_hum);
    const lv_coord_t need14 = r14 + (h14 > 0 ? (11 + h14) : 0);
    const lv_font_t *sub_font = (need14 <= CLOCK_WX_W) ? UI_FONT_BODY : UI_FONT_SMALL;
    if (s_cache_sub_font != sub_font) {
        s_cache_sub_font = sub_font;
        lv_obj_set_style_text_font(s_v.lbl_range, sub_font, LV_PART_MAIN);
        lv_obj_set_style_text_font(s_v.lbl_hum, sub_font, LV_PART_MAIN);
    }

    const lv_coord_t right_edge = CLOCK_WX_X + CLOCK_WX_W;
    const lv_coord_t range_w = (sub_font == UI_FONT_BODY) ? r14 : (lv_coord_t)text_width_px(UI_FONT_SMALL, s_cache_range);
    const lv_coord_t hum_w = (sub_font == UI_FONT_BODY) ? h14 : (lv_coord_t)text_width_px(UI_FONT_SMALL, s_cache_hum);
    const lv_coord_t sub_y = (sub_font == UI_FONT_BODY) ? (CLOCK_WX_SUB_Y - 3) : (CLOCK_WX_SUB_Y - 2);

    if (hum_w > 0) {
        const lv_coord_t hum_x = right_edge - hum_w;
        /* icon_humid 墨迹在列 3..12，右缘落于 hum_x - 1 */
        const lv_coord_t drop_x = hum_x - 13;
        lv_obj_set_pos(s_v.lbl_hum, hum_x, sub_y);
        lv_obj_set_width(s_v.lbl_hum, hum_w + 2);
        lv_obj_set_pos(s_v.img_humid, drop_x, CLOCK_WX_SUB_Y - 1);
        if (s_boot_timer == NULL) {
            lv_obj_remove_flag(s_v.img_humid, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_v.lbl_hum, LV_OBJ_FLAG_HIDDEN);
        }
        if (range_w > 0) {
            lv_coord_t rx = (drop_x + 3) - 2 - range_w;
            if (rx < CLOCK_WX_X) {
                rx = CLOCK_WX_X;
            }
            lv_obj_set_pos(s_v.lbl_range, rx, sub_y);
            lv_obj_set_width(s_v.lbl_range, range_w + 2);
        }
    } else {
        lv_obj_add_flag(s_v.img_humid, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_v.lbl_hum, LV_OBJ_FLAG_HIDDEN);
        if (range_w > 0) {
            lv_obj_set_pos(s_v.lbl_range, right_edge - range_w, sub_y);
            lv_obj_set_width(s_v.lbl_range, range_w + 2);
        }
    }
}
