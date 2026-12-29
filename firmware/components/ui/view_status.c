/**
 * @file view_status.c
 * @brief 顶部状态栏（方案 A 纯图标三段均衡布局）：
 *        左：Wi-Fi / 蓝牙(ᛒ) / 省电叶 / 服务灯（就绪实心点 ●，未就绪空心点 ○ + 服务名）
 *        中：[温度计] 30.8℃ 43% | [⚡] 257.8度（预警时直接黑色反色胶囊，不加多余文字）
 *        右：电池电量右对齐（PC 在线实心标已移至预留区右栏）
 */

#include "view_status.h"

#include <stdio.h>
#include <string.h>

#include "esp_timer.h"
#include "icons.h"
#include "ui_theme.h"
#include "utodo_client.h"
#include "voice_engine.h"

static lv_obj_t *s_batt_box;
static lv_obj_t *s_batt_cap;
static lv_obj_t *s_lbl_pct;
static lv_obj_t *s_voice_badge;
static lv_obj_t *s_icon_mic;
static lv_obj_t *s_icon_cloud;
static lv_obj_t *s_icon_wifi;
static lv_obj_t *s_icon_bt;
static lv_obj_t *s_icon_leaf;
static lv_obj_t *s_dot;
static lv_obj_t *s_lbl_svc;
static lv_obj_t *s_div1;
static lv_obj_t *s_icon_temp;
static lv_obj_t *s_lbl_indoor;
static lv_obj_t *s_div2;
static lv_obj_t *s_elec_badge;
static lv_obj_t *s_icon_bolt;
static lv_obj_t *s_lbl_elec;

static char s_cache_pct[8];
static char s_cache_indoor[32];
static char s_cache_elec[32];
static char s_cache_svc[24];
static lv_coord_t s_elec_badge_w;
static int s_elec_low = -1;
static int s_wifi_shown = -1;
static int s_bt_shown = -1;
static int s_dot_ok = -1;
static int s_leaf_shown = -1;
static int s_voice_mode = -1; /* -1: unset, 0: off, 1: idle ready, 2: active, 3: muted */
static int s_cloud_mode = -1; /* -1: unset, 0: hidden, 1: SSE live, 2: poll ok, 3: offline/err */

static lv_coord_t text_width_px(const lv_font_t *font, const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return 0;
    }
    lv_point_t size = { 0, 0 };
    lv_text_get_size(&size, text, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return (lv_coord_t)size.x;
}

static void set_cached(lv_obj_t *lbl, char *cache, size_t cache_len, const char *text)
{
    if (lbl == NULL || text == NULL) {
        return;
    }
    if (strncmp(cache, text, cache_len - 1) == 0) {
        return;
    }
    (void)strlcpy(cache, text, cache_len);
    lv_label_set_text(lbl, cache);
}

static void set_obj_shown(lv_obj_t *obj, int *state, bool show)
{
    if (obj == NULL || (int)show == *state) {
        return;
    }
    *state = (int)show;
    if (show) {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

/** 收集当前全部未就绪的网络服务；多个失效时每 2 秒自动轮替显示。 */
static const char *svc_not_ready(const app_snapshot_t *snap)
{
    const char *bad_list[4];
    int count = 0;
    if (snap->net.wifi_state != NET_STATE_CONNECTED) {
        bad_list[count++] = "Wi-Fi";
    } else {
        if (!snap->svc[APP_SVC_WEATHER].ok) {
            bad_list[count++] = "天气";
        }
        if (!snap->svc[APP_SVC_MQTT].ok) {
            bad_list[count++] = "MQTT";
        }
        if (!snap->svc[APP_SVC_NTP].ok) {
            bad_list[count++] = "NTP";
        }
    }
    if (count == 0) {
        return NULL;
    }
    if (count == 1) {
        return bad_list[0];
    }
    const uint32_t sec = (uint32_t)(esp_timer_get_time() / 1000000LL);
    return bad_list[(sec / 2u) % (uint32_t)count];
}

void view_status_create(lv_obj_t *parent)
{
    memset(s_cache_pct, 0, sizeof(s_cache_pct));
    memset(s_cache_indoor, 0, sizeof(s_cache_indoor));
    memset(s_cache_elec, 0, sizeof(s_cache_elec));
    memset(s_cache_svc, 0, sizeof(s_cache_svc));
    s_wifi_shown = -1;
    s_bt_shown = -1;
    s_dot_ok = -1;
    s_leaf_shown = -1;
    s_elec_low = -1;
    s_voice_mode = -1;
    s_cloud_mode = -1;

    const lv_coord_t inner_w = P_STATUS_W - 2;

    /* ---- 左侧：连接图标 + 状态灯 -------------------------------------- */
    s_icon_wifi = ui_create_icon(parent, &icon_wifi, UI_TEXT);
    lv_obj_set_size(s_icon_wifi, 16, 16);
    lv_obj_add_flag(s_icon_wifi, LV_OBJ_FLAG_HIDDEN);

    s_icon_bt = ui_create_icon(parent, &icon_ble, UI_TEXT);
    lv_obj_set_size(s_icon_bt, 16, 16);
    lv_obj_add_flag(s_icon_bt, LV_OBJ_FLAG_HIDDEN);

    s_icon_leaf = ui_create_icon(parent, &icon_leaf, UI_TEXT);
    lv_obj_set_size(s_icon_leaf, 16, 16);
    lv_obj_add_flag(s_icon_leaf, LV_OBJ_FLAG_HIDDEN);

    s_dot = ui_create_panel(parent);
    lv_obj_set_size(s_dot, STAT_DOT_SIZE, STAT_DOT_SIZE);
    lv_obj_set_style_radius(s_dot, STAT_DOT_SIZE / 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_dot, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_dot, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_dot, 0, LV_PART_MAIN);

    s_lbl_svc = ui_create_label(parent, "", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_width(s_lbl_svc, 1);
    lv_label_set_long_mode(s_lbl_svc, LV_LABEL_LONG_DOT);

    s_div1 = ui_create_vline(parent, 64, 4, 14, UI_LINE_SOFT);

    /* ---- 中段：[温度计] 30.8℃ 43% | [⚡] 257.8度 ----------------------- */
    s_icon_temp = ui_create_icon(parent, &icon_temp, UI_TEXT);
    lv_obj_set_size(s_icon_temp, 16, 16);

    s_lbl_indoor = ui_create_label(parent, "--.-℃ --%", UI_FONT_SMALL, UI_TEXT);
    lv_label_set_long_mode(s_lbl_indoor, LV_LABEL_LONG_DOT);

    s_div2 = ui_create_vline(parent, 174, 4, 14, UI_LINE_SOFT);

    s_elec_badge = ui_create_panel(parent);
    lv_obj_set_size(s_elec_badge, 64, 16);
    lv_obj_set_style_radius(s_elec_badge, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_elec_badge, LV_OPA_TRANSP, LV_PART_MAIN);

    s_icon_bolt = ui_create_icon(s_elec_badge, &icon_bolt, UI_TEXT);
    lv_obj_set_size(s_icon_bolt, 16, 16);
    lv_obj_set_pos(s_icon_bolt, 1, 0);

    s_lbl_elec = ui_create_label(s_elec_badge, "--度", UI_FONT_SMALL, UI_TEXT);
    lv_obj_set_pos(s_lbl_elec, 17, 0);

    /* ---- 右侧：云同步图标 + 语音麦克风图标 + 电池右对齐 ----------------- */
    const lv_coord_t batt_x = inner_w - STAT_BATT_W - 9;
    const lv_coord_t mic_x = batt_x - 24;
    const lv_coord_t cloud_x = mic_x - 20;

    s_icon_cloud = ui_create_icon(parent, &icon_cloud, UI_TEXT);
    lv_obj_set_size(s_icon_cloud, 16, 16);
    lv_obj_set_pos(s_icon_cloud, cloud_x, STAT_ICON_Y);
    lv_obj_add_flag(s_icon_cloud, LV_OBJ_FLAG_HIDDEN);

    s_voice_badge = ui_create_panel(parent);
    lv_obj_set_pos(s_voice_badge, mic_x, 3);
    lv_obj_set_size(s_voice_badge, 20, 16);
    lv_obj_set_style_radius(s_voice_badge, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_voice_badge, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_voice_badge, 0, LV_PART_MAIN);
    lv_obj_add_flag(s_voice_badge, LV_OBJ_FLAG_HIDDEN);

    s_icon_mic = ui_create_icon(s_voice_badge, &icon_mic, UI_TEXT);
    lv_obj_set_size(s_icon_mic, 16, 16);
    lv_obj_set_pos(s_icon_mic, 2, 0);

    s_batt_box = ui_create_panel(parent);
    lv_obj_set_pos(s_batt_box, batt_x, STAT_BATT_Y);
    lv_obj_set_size(s_batt_box, STAT_BATT_W, STAT_BATT_H);
    lv_obj_set_style_radius(s_batt_box, 2, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_batt_box, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_batt_box, UI_LINE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_batt_box, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_batt_box, LV_OPA_COVER, LV_PART_MAIN);

    s_batt_cap = ui_create_panel(parent);
    lv_obj_set_pos(s_batt_cap, batt_x + STAT_BATT_W, STAT_BATT_Y + 4);
    lv_obj_set_size(s_batt_cap, 2, 6);
    lv_obj_set_style_bg_color(s_batt_cap, UI_TEXT, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_batt_cap, LV_OPA_COVER, LV_PART_MAIN);

    s_lbl_pct = ui_create_label(s_batt_box, "--%", UI_FONT_TINY, UI_TEXT);
    lv_obj_align(s_lbl_pct, LV_ALIGN_CENTER, 0, 0);
}

static void layout_bar(const app_snapshot_t *snap)
{
    const lv_coord_t inner_w = P_STATUS_W - 2;
    const lv_coord_t batt_x = inner_w - STAT_BATT_W - 9;
    const lv_coord_t mic_x = batt_x - 24;
    const lv_coord_t cloud_x = (s_voice_mode > 0) ? (mic_x - 20) : (batt_x - 20);
    if (s_icon_cloud != NULL) {
        lv_obj_set_pos(s_icon_cloud, cloud_x, STAT_ICON_Y);
    }
    const lv_coord_t right_limit = (s_cloud_mode > 0)
        ? (cloud_x - 6)
        : ((s_voice_mode > 0) ? (mic_x - 6) : (batt_x - 8));

    lv_coord_t x = 7;
    if (snap->net.wifi_state == NET_STATE_CONNECTED) {
        lv_obj_set_pos(s_icon_wifi, x, STAT_ICON_Y);
        x += STAT_ICON_GAP;
    }
    if (snap->net.ble_advertising || snap->net.ble_clients > 0) {
        lv_obj_set_pos(s_icon_bt, x, STAT_ICON_Y);
        x += STAT_ICON_GAP;
    }
    if (snap->power.save_mode) {
        lv_obj_set_pos(s_icon_leaf, x, STAT_ICON_Y);
        x += STAT_ICON_GAP;
    }

    /* 服务自检点始终位于连接图标之后，绝不重叠 */
    lv_obj_set_pos(s_dot, x + 2, STAT_DOT_Y);
    x += STAT_DOT_SIZE + 5;

    if (s_cache_svc[0] != '\0') {
        const lv_coord_t sw = text_width_px(UI_FONT_TINY, s_cache_svc);
        lv_obj_set_pos(s_lbl_svc, x, STAT_TEXT_Y);
        lv_obj_set_width(s_lbl_svc, sw + 2);
        lv_obj_remove_flag(s_lbl_svc, LV_OBJ_FLAG_HIDDEN);
        x += sw + 6;
    } else {
        lv_obj_add_flag(s_lbl_svc, LV_OBJ_FLAG_HIDDEN);
    }

    const lv_coord_t div1_x = (x < 64) ? 64 : (x + 2);
    lv_obj_set_pos(s_div1, div1_x, 4);

    lv_coord_t cx = div1_x + 7;
    lv_obj_set_pos(s_icon_temp, cx, STAT_ICON_Y);
    cx += 17;
    const lv_coord_t in_w = text_width_px(UI_FONT_SMALL, s_cache_indoor);
    lv_obj_set_pos(s_lbl_indoor, cx, STAT_TEXT_Y - 2);
    lv_obj_set_width(s_lbl_indoor, in_w + 2);
    cx += in_w + 10;

    lv_obj_set_pos(s_div2, cx, 4);
    cx += 7;

    lv_coord_t max_elec_w = right_limit - cx;
    if (max_elec_w < 24) {
        max_elec_w = 24;
    }
    const lv_coord_t badge_w = (s_elec_badge_w < max_elec_w) ? s_elec_badge_w : max_elec_w;
    lv_obj_set_pos(s_elec_badge, cx, 3);
    lv_obj_set_size(s_elec_badge, badge_w, 16);
    lv_obj_set_pos(s_icon_bolt, 1, 0);
    lv_obj_set_pos(s_lbl_elec, 17, 0);
    lv_obj_set_width(s_lbl_elec, badge_w > 19 ? (badge_w - 19) : 1);
}

void view_status_update(const app_snapshot_t *snap, bool force)
{
    if (snap == NULL) {
        return;
    }
    if (force) {
        memset(s_cache_pct, 0, sizeof(s_cache_pct));
        memset(s_cache_indoor, 0, sizeof(s_cache_indoor));
        memset(s_cache_elec, 0, sizeof(s_cache_elec));
        memset(s_cache_svc, 0, sizeof(s_cache_svc));
        s_wifi_shown = -1;
        s_bt_shown = -1;
        s_dot_ok = -1;
        s_leaf_shown = -1;
        s_elec_low = -1;
        s_voice_mode = -1;
        s_cloud_mode = -1;
    }

    char buf[32];
    if (snap->power.valid) {
        snprintf(buf, sizeof(buf), "%u%%", (unsigned)snap->power.percent);
    } else {
        snprintf(buf, sizeof(buf), "--%%");
    }
    set_cached(s_lbl_pct, s_cache_pct, sizeof(s_cache_pct), buf);

    if (snap->indoor.valid) {
        const int t10 = (int)(snap->indoor.temp_c * 10.0f +
                              (snap->indoor.temp_c >= 0 ? 0.5f : -0.5f));
        const int abs_t10 = (t10 < 0) ? -t10 : t10;
        snprintf(buf, sizeof(buf), "%s%d.%d℃ %d%%",
                 (t10 < 0) ? "-" : "", abs_t10 / 10, abs_t10 % 10,
                 (int)(snap->indoor.humidity + 0.5f));
    } else {
        (void)strlcpy(buf, "--.-℃ --%", sizeof(buf));
    }
    set_cached(s_lbl_indoor, s_cache_indoor, sizeof(s_cache_indoor), buf);

    /* 电费直接显示度数；低电量/欠费预警直接黑色反色胶囊，不加“不足/欠费”前缀 */
    bool low = false;
    if (!snap->elec.valid) {
        (void)strlcpy(buf, "--度", sizeof(buf));
    } else {
        const float b = snap->elec.balance;
        const int tenths = (int)(b * 10.0f + (b >= 0 ? 0.5f : -0.5f));
        const int abs_t = (tenths < 0) ? -tenths : tenths;
        char num[16];
        if (b > -1000.0f && b < 1000.0f) {
            snprintf(num, sizeof(num), "%s%d.%d",
                     (tenths < 0) ? "-" : "", abs_t / 10, abs_t % 10);
        } else {
            snprintf(num, sizeof(num), "%d", (int)(b + (b >= 0 ? 0.5f : -0.5f)));
        }
        low = snap->elec.low;
        snprintf(buf, sizeof(buf), "%s度", num);
    }
    set_cached(s_lbl_elec, s_cache_elec, sizeof(s_cache_elec), buf);
    s_elec_badge_w = 17 + text_width_px(UI_FONT_SMALL, buf) + (low ? 6 : 3);
    if ((int)low != s_elec_low) {
        s_elec_low = (int)low;
        if (low) {
            lv_obj_set_style_bg_color(s_elec_badge, UI_INVERT_BG, LV_PART_MAIN);
            lv_obj_set_style_bg_opa(s_elec_badge, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_text_color(s_lbl_elec, UI_INVERT_TEXT, LV_PART_MAIN);
            ui_set_icon_color(s_icon_bolt, UI_INVERT_TEXT);
        } else {
            lv_obj_set_style_bg_opa(s_elec_badge, LV_OPA_TRANSP, LV_PART_MAIN);
            lv_obj_set_style_text_color(s_lbl_elec, UI_TEXT, LV_PART_MAIN);
            ui_set_icon_color(s_icon_bolt, UI_TEXT);
        }
    }

    set_obj_shown(s_icon_wifi, &s_wifi_shown, snap->net.wifi_state == NET_STATE_CONNECTED);
    set_obj_shown(s_icon_bt, &s_bt_shown, snap->net.ble_advertising || snap->net.ble_clients > 0);
    set_obj_shown(s_icon_leaf, &s_leaf_shown, snap->power.save_mode);

    const char *bad = svc_not_ready(snap);
    const bool all_ok = (bad == NULL);
    if ((int)all_ok != s_dot_ok) {
        s_dot_ok = (int)all_ok;
        if (all_ok) {
            lv_obj_set_style_bg_opa(s_dot, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_width(s_dot, 0, LV_PART_MAIN);
        } else {
            lv_obj_set_style_bg_opa(s_dot, LV_OPA_TRANSP, LV_PART_MAIN);
            lv_obj_set_style_border_width(s_dot, 1, LV_PART_MAIN);
            lv_obj_set_style_border_color(s_dot, UI_LINE, LV_PART_MAIN);
        }
    }
    if (all_ok) {
        buf[0] = '\0';
    } else {
        (void)strlcpy(buf, bad, sizeof(buf));
    }
    set_cached(s_lbl_svc, s_cache_svc, sizeof(s_cache_svc), buf);

    /* 云同步状态栏标识：未配置隐藏 / SSE 实时在线 / 轮询正常 / 离线异常 */
    if (s_icon_cloud != NULL) {
        utodo_status_brief_t ub;
        utodo_client_get_brief(&ub);
        int cmode = 0;
        if (ub.configured) {
            if (ub.sse_online) {
                cmode = 1;
            } else if (ub.valid && !ub.has_error) {
                cmode = 2;
            } else {
                cmode = 3;
            }
        }
        if (cmode != s_cloud_mode) {
            s_cloud_mode = cmode;
            if (cmode == 0) {
                lv_obj_add_flag(s_icon_cloud, LV_OBJ_FLAG_HIDDEN);
            } else {
                const lv_image_dsc_t *src = (cmode == 1) ? &icon_cloud_live
                                          : (cmode == 2) ? &icon_cloud
                                                         : &icon_cloud_off;
                lv_image_set_src(s_icon_cloud, src);
                ui_set_icon_color(s_icon_cloud, UI_TEXT);
                lv_obj_remove_flag(s_icon_cloud, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    view_status_update_voice(&snap->host);
    layout_bar(snap);
}

void view_status_update_voice(const app_host_t *host)
{
    if (host == NULL || s_voice_badge == NULL || s_icon_mic == NULL) {
        return;
    }
    voice_runtime_status_t vst;
    voice_engine_get_status(&vst);

    const int64_t age_ms = esp_timer_get_time() / 1000 - host->received_ms;
    const bool fresh = host->valid && age_ms >= 0 && age_ms <= HOST_STALE_MS;
    const bool ai_fresh = fresh || host->ai_local;
    const bool state_muted = (strcmp(host->ai_state, "muted") == 0 || strcmp(host->ai_state, "off") == 0);
    const bool active = ai_fresh && host->ai_state[0] != '\0' &&
                        strcmp(host->ai_state, "idle") != 0 && !state_muted;

    int mode = 0;
    if (active) {
        mode = 2;
    } else if (!vst.enabled || (ai_fresh && state_muted)) {
        mode = 3;
    } else {
        mode = 1;
    }

    if (mode == s_voice_mode) {
        return;
    }
    s_voice_mode = mode;
    if (mode == 0) {
        lv_obj_add_flag(s_voice_badge, LV_OBJ_FLAG_HIDDEN);
    } else if (mode == 1) {
        /* 语音就绪待唤醒：透明底 + 纯黑开麦图标 */
        lv_image_set_src(s_icon_mic, &icon_mic);
        lv_obj_set_style_bg_opa(s_voice_badge, LV_OPA_TRANSP, LV_PART_MAIN);
        ui_set_icon_color(s_icon_mic, UI_TEXT);
        lv_obj_remove_flag(s_voice_badge, LV_OBJ_FLAG_HIDDEN);
    } else if (mode == 3) {
        /* 闭麦 / 语音已关闭：透明底 + 纯黑斜杠闭麦图标 */
        lv_image_set_src(s_icon_mic, &icon_mic_off);
        lv_obj_set_style_bg_opa(s_voice_badge, LV_OPA_TRANSP, LV_PART_MAIN);
        ui_set_icon_color(s_icon_mic, UI_TEXT);
        lv_obj_remove_flag(s_voice_badge, LV_OBJ_FLAG_HIDDEN);
    } else {
        /* 已唤醒 / 对话中：纯黑反色胶囊 + 纯白麦克风图标 */
        lv_image_set_src(s_icon_mic, &icon_mic);
        lv_obj_set_style_bg_color(s_voice_badge, UI_INVERT_BG, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(s_voice_badge, LV_OPA_COVER, LV_PART_MAIN);
        ui_set_icon_color(s_icon_mic, UI_INVERT_TEXT);
        lv_obj_remove_flag(s_voice_badge, LV_OBJ_FLAG_HIDDEN);
    }
}
