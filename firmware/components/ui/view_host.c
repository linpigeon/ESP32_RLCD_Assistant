/**
 * @file view_host.c
 * @brief 左下双独立卡片（每张 114 x 162，内框 112 x 160，间距 4px）：
 *        · 左卡（AI 卡片，严格 50/50 上下对半，分隔线居中 y=80）：
 *            上半（y=0..79）：Gemini / Kimi 额度 + 标题带并行状态徽标（空闲/工作中/待审批/已完成）
 *            下半（y=81..159）：DeepSeek 余额 + 标题带并行状态徽标 + [Token] 官方定价估算可跑 Token
 *        · 右卡（PC 卡片）：
 *            PC 资源监控（卡片 1/2）与正在播放音乐（卡片 2/2），PC 离线时自动显示待机 + 本机状态
 */

#include "view_host.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "esp_timer.h"
#include "icons.h"
#include "ui_theme.h"

typedef enum {
    RIGHT_MODE_NONE = -1,
    RIGHT_MODE_PC = 0,
    RIGHT_MODE_MEDIA,
    RIGHT_MODE_OFFLINE,
} right_mode_t;

/* ---- 容器 -------------------------------------------------------------- */
static lv_obj_t *s_right_pc;
static lv_obj_t *s_right_media;
static lv_obj_t *s_right_offline;

/* ---- 左卡：主 AI 额度（Gemini/Kimi）+ DeepSeek，各自标题带内并行展示 Agent 状态 */
#define AI_SEG_COUNT 10

static lv_obj_t *s_top_title;
static lv_obj_t *s_top_agent_pill;
static lv_obj_t *s_top_agent_lbl;
static lv_obj_t *s_top_hero_pct;
static lv_obj_t *s_top_pool_lbl;
static lv_obj_t *s_top_main_reset;
static lv_obj_t *s_seg_box[AI_SEG_COUNT];
static lv_obj_t *s_seg_fill[AI_SEG_COUNT];

static lv_obj_t *s_sub_badge;
static lv_obj_t *s_sub_badge_lbl;
static lv_obj_t *s_top_bar_2;
static lv_obj_t *s_top_pct_2;
static lv_obj_t *s_top_sub;

static lv_obj_t *s_ds_agent_pill;
static lv_obj_t *s_ds_agent_lbl;
static lv_obj_t *s_ds_amt;
static lv_obj_t *s_ds_tokens;

/* ---- 右卡·卡片 1/2（电脑资源监控：CPU / MEM / 网络上行下行） --------- */
static lv_obj_t *s_pc_host;
static lv_obj_t *s_pc_val[2];
static lv_obj_t *s_pc_bar[2];
static lv_obj_t *s_pc_net_up;
static lv_obj_t *s_pc_net_down;

/* ---- 右卡·卡片 2/2（正在播放音乐） ------------------------------------- */
static lv_obj_t *s_media_state_lbl;
static lv_obj_t *s_media_title;
static lv_obj_t *s_media_artist;
static lv_obj_t *s_media_source;

/* ---- 右卡·电脑离线 + 本机状态 ------------------------------------------ */
static lv_obj_t *s_loc_wifi;
static lv_obj_t *s_loc_batt;
static lv_obj_t *s_loc_uptime;

/* ---- 变更检测缓存 ------------------------------------------------------ */
static char s_cache_top_title[12];
static char s_cache_top_pool[24];
static char s_cache_top_main_rst[24];
static char s_cache_top_p1[12];
static char s_cache_top_p2[12];
static char s_cache_top_sub[32];
static char s_cache_ds_amt[20];
static char s_cache_ds_tokens[24];
static char s_cache_top_agent[16];
static char s_cache_ds_agent[16];
static char s_cache_pc_host[HOST_NAME_LEN];
static char s_cache_pc_val[2][12];
static char s_cache_pc_net_up[16];
static char s_cache_pc_net_down[16];
static char s_cache_media_state[20];
static char s_cache_media_title[HOST_MEDIA_TITLE_LEN];
static char s_cache_media_artist[HOST_MEDIA_ARTIST_LEN];
static char s_cache_media_source[HOST_MEDIA_SOURCE_LEN];
static char s_cache_loc_wifi[20];
static char s_cache_loc_batt[24];
static char s_cache_loc_uptime[20];

static int s_bar_val[3]; /* 0..1: CPU/MEM, 2: 5h sub bar */
static int8_t s_seg_state[AI_SEG_COUNT]; /* -2: unset, -1: invalid, 0..6: fill px */
static right_mode_t s_right_mode = RIGHT_MODE_NONE;
static int s_top_row2_mode = -1; /* -1: unset, 0: 5h bar row, 1: single-pool AGY note */
static int s_top_agent_style = -1; /* -1: unset, 0: idle/offline plain, 1: active white pop pill, 2: completed white-bordered pill */
static int s_ds_agent_style = -1;
static int s_ds_font_mode = -1;  /* -1: unset, 0: large 18px, 1: med 16px */

static void set_cached(lv_obj_t *lbl, char *cache, size_t cap, const char *text)
{
    if (lbl == NULL || text == NULL || cap == 0) {
        return;
    }
    char trimmed[HOST_MEDIA_TITLE_LEN + 8];
    const size_t use_cap = (cap < sizeof(trimmed)) ? cap : sizeof(trimmed);
    ui_utf8_copy(trimmed, use_cap, text);
    if (strcmp(cache, trimmed) != 0) {
        (void)strlcpy(cache, trimmed, cap);
        lv_label_set_text(lbl, cache);
    }
}

static void set_shown(lv_obj_t *obj, bool shown)
{
    if (obj == NULL) {
        return;
    }
    if (shown) {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *make_group(lv_obj_t *parent, lv_coord_t x, lv_coord_t y,
                            lv_coord_t w, lv_coord_t h)
{
    lv_obj_t *g = ui_create_panel(parent);
    lv_obj_set_pos(g, x, y);
    lv_obj_set_size(g, w, h);
    lv_obj_set_style_bg_opa(g, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(g, 0, LV_PART_MAIN);
    return g;
}

static lv_obj_t *make_bar(lv_obj_t *parent, lv_coord_t x, lv_coord_t y,
                          lv_coord_t w, lv_coord_t h)
{
    lv_obj_t *bar = lv_bar_create(parent);
    lv_obj_set_pos(bar, x, y);
    lv_obj_set_size(bar, w, h);
    lv_bar_set_range(bar, 0, 1000);
    lv_obj_set_style_radius(bar, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 1, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bar, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(bar, UI_LINE, LV_PART_MAIN);
    lv_obj_set_style_border_width(bar, 1, LV_PART_MAIN);
    lv_obj_set_style_pad_all(bar, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, UI_TEXT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
    return bar;
}

static void make_page_dots(lv_obj_t *parent, lv_coord_t x, lv_coord_t y, int active_idx)
{
    for (int i = 0; i < 2; i++) {
        lv_obj_t *d = ui_create_panel(parent);
        lv_obj_set_pos(d, x + i * 8, y);
        lv_obj_set_size(d, 5, 5);
        lv_obj_set_style_radius(d, 2, LV_PART_MAIN);
        if (i == active_idx) {
            lv_obj_set_style_bg_color(d, UI_INVERT_BG, LV_PART_MAIN);
            lv_obj_set_style_bg_opa(d, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_width(d, 0, LV_PART_MAIN);
        } else {
            lv_obj_set_style_bg_color(d, UI_BG, LV_PART_MAIN);
            lv_obj_set_style_bg_opa(d, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_color(d, UI_LINE, LV_PART_MAIN);
            lv_obj_set_style_border_width(d, 1, LV_PART_MAIN);
        }
    }
}

static void make_pc_pill(lv_obj_t *parent, lv_coord_t x, lv_coord_t y)
{
    lv_obj_t *pill = ui_create_panel(parent);
    lv_obj_set_pos(pill, x, y);
    lv_obj_set_size(pill, 24, 14);
    lv_obj_set_style_radius(pill, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(pill, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(pill, 0, LV_PART_MAIN);
    lv_obj_t *lbl = ui_create_label(pill, "PC", UI_FONT_TINY, UI_INVERT_TEXT);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
}

static void set_bar(lv_obj_t *bar, int idx, bool valid, float percent)
{
    int value = 0;
    if (valid) {
        if (percent < 0.0f) {
            percent = 0.0f;
        } else if (percent > 100.0f) {
            percent = 100.0f;
        }
        value = (int)(percent * 10.0f + 0.5f);
    }
    if (s_bar_val[idx] != value) {
        s_bar_val[idx] = value;
        lv_bar_set_value(bar, value, LV_ANIM_OFF);
    }
}

static const char *localize_media_state(const char *state)
{
    if (state == NULL || state[0] == '\0' || strcmp(state, "stopped") == 0) {
        return "未播放";
    }
    if (strcmp(state, "playing") == 0) {
        return "播放中";
    }
    if (strcmp(state, "paused") == 0) {
        return "已暂停";
    }
    return state;
}

static void format_reset_token(char *out, size_t cap, int64_t reset_at)
{
    if (reset_at <= 0) {
        out[0] = '\0';
        return;
    }
    const int64_t remain = reset_at - (int64_t)time(NULL);
    if (remain <= 0) {
        (void)strlcpy(out, "00:00", cap);
    } else if (remain >= 86400) {
        const int64_t d_raw = remain / 86400;
        const unsigned days = (d_raw > 999) ? 999u : (unsigned)d_raw;
        const unsigned hrs = (unsigned)((remain % 86400) / 3600) % 24u;
        snprintf(out, cap, "%ud%02uh", days, hrs);
    } else {
        const unsigned hrs = (unsigned)(remain / 3600) % 24u;
        const unsigned mins = (unsigned)((remain % 3600) / 60) % 60u;
        snprintf(out, cap, "%02u:%02u", hrs, mins);
    }
}

static void set_segmented_meter(bool valid, float percent)
{
    if (valid) {
        if (percent < 0.0f) {
            percent = 0.0f;
        } else if (percent > 100.0f) {
            percent = 100.0f;
        }
    }
    for (int i = 0; i < AI_SEG_COUNT; i++) {
        int8_t st = -1;
        if (valid) {
            const float lo = (float)i * 10.0f;
            const float hi = (float)(i + 1) * 10.0f;
            if (percent >= hi - 0.5f) {
                st = 6;
            } else if (percent > lo + 0.5f) {
                const float frac = (percent - lo) / 10.0f;
                int fw = (int)(frac * 6.0f + 0.5f);
                if (fw < 1) fw = 1;
                if (fw > 5) fw = 5;
                st = (int8_t)fw;
            } else {
                st = 0;
            }
        }
        if (s_seg_state[i] == st || s_seg_box[i] == NULL || s_seg_fill[i] == NULL) {
            continue;
        }
        s_seg_state[i] = st;
        if (st < 0) {
            lv_obj_set_style_bg_color(s_seg_box[i], UI_BG, LV_PART_MAIN);
            lv_obj_set_style_border_color(s_seg_box[i], UI_GRAY_60, LV_PART_MAIN);
            set_shown(s_seg_fill[i], false);
        } else if (st == 6) {
            lv_obj_set_style_bg_color(s_seg_box[i], UI_INVERT_BG, LV_PART_MAIN);
            lv_obj_set_style_border_color(s_seg_box[i], UI_LINE, LV_PART_MAIN);
            set_shown(s_seg_fill[i], false);
        } else if (st == 0) {
            lv_obj_set_style_bg_color(s_seg_box[i], UI_BG, LV_PART_MAIN);
            lv_obj_set_style_border_color(s_seg_box[i], UI_LINE, LV_PART_MAIN);
            set_shown(s_seg_fill[i], false);
        } else {
            lv_obj_set_style_bg_color(s_seg_box[i], UI_BG, LV_PART_MAIN);
            lv_obj_set_style_border_color(s_seg_box[i], UI_LINE, LV_PART_MAIN);
            lv_obj_set_width(s_seg_fill[i], st);
            set_shown(s_seg_fill[i], true);
        }
    }
}

static void format_prefixed_reset(char *out, size_t cap, const char *prefix,
                                  const char *fallback, int64_t reset_at)
{
    char tok[16] = "";
    format_reset_token(tok, sizeof(tok), reset_at);
    if (tok[0] == '\0') {
        (void)strlcpy(out, fallback ? fallback : "", cap);
        return;
    }
    /* 两位数天数（如 12d04h）省略中间空格，避免紧贴左侧 18px 粗体 "100%" */
    const char *sep = (strlen(tok) >= 6) ? "" : " ";
    snprintf(out, cap, "%s%s%s", prefix, sep, tok);
}

static void update_header_agent_badge(lv_obj_t *pill, lv_obj_t *lbl, int *style_cache,
                                      char *txt_cache, size_t txt_cap,
                                      bool fresh, const char *prov_state,
                                      const app_host_t *host, const char *prov_key)
{
    const char *text = "离线";
    int style = 0; /* 0: 黑底白字透明, 1: 白底黑字实心强高亮(工作中/待审批), 2: 黑底白框(已完成) */
    if (fresh) {
        const char *st = "idle";
        if (prov_state != NULL && prov_state[0] != '\0') {
            st = prov_state;
        } else if (host->agent_valid && host->agent_name[0] != '\0' &&
                   strcasecmp(host->agent_name, prov_key) == 0) {
            st = host->agent_state;
        }
        if (strcmp(st, "working") == 0) {
            text = "工作中";
            style = 1;
        } else if (strcmp(st, "waiting_approval") == 0) {
            text = "待审批";
            style = 1;
        } else if (strcmp(st, "completed") == 0) {
            text = "已完成";
            style = 2;
        } else {
            text = "空闲";
            style = 0;
        }
    }

    if (*style_cache != style) {
        *style_cache = style;
        if (style == 1) {
            lv_obj_set_style_bg_color(pill, UI_BG, LV_PART_MAIN);
            lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_width(pill, 0, LV_PART_MAIN);
            lv_obj_set_style_text_color(lbl, UI_TEXT, LV_PART_MAIN);
            lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
        } else if (style == 2) {
            lv_obj_set_style_bg_color(pill, UI_INVERT_BG, LV_PART_MAIN);
            lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_color(pill, UI_INVERT_TEXT, LV_PART_MAIN);
            lv_obj_set_style_border_width(pill, 1, LV_PART_MAIN);
            lv_obj_set_style_text_color(lbl, UI_INVERT_TEXT, LV_PART_MAIN);
            lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
        } else {
            lv_obj_set_style_bg_opa(pill, LV_OPA_TRANSP, LV_PART_MAIN);
            lv_obj_set_style_border_width(pill, 0, LV_PART_MAIN);
            lv_obj_set_style_text_color(lbl, UI_INVERT_TEXT, LV_PART_MAIN);
            lv_obj_align(lbl, LV_ALIGN_RIGHT_MID, -1, 0);
        }
    }
    set_cached(lbl, txt_cache, txt_cap, text);
}

/**
 * 按 DeepSeek 官方文档定价（api-docs.deepseek.com/zh-cn/quick_start/pricing，deepseek-flash）
 * 在高缓存命中 Agent 场景（输入占 98% 且缓存命中 96%，输出占 2%）估算余额可支撑总 Token：
 *   · 空闲时段（周末及工作日非 9-12/14-18）：
 *       输入命中 0.02 元/M、未命中 1.00 元/M、输出 4.00 元/M
 *       综合单价 = 0.98 * (0.96 * 0.02 + 0.04 * 1.00) + 0.02 * 4.00 = 0.138016 元/1M
 *   · 高峰时段（北京时间周一至周五 9:00-12:00、14:00-18:00，为空闲时段 2 倍）：
 *       综合单价 = 0.276032 元/1M
 */
static void format_deepseek_est_tokens(char *out, size_t cap, double remaining, const char *unit)
{
    if (remaining <= 0.0) {
        (void)strlcpy(out, "~0", cap);
        return;
    }
    const bool is_usd = (unit != NULL && strcasecmp(unit, "USD") == 0);
    const double cny = is_usd ? (remaining * 7.2) : remaining;

    bool is_peak = false;
    const time_t now = time(NULL);
    if (now > 1700000000) {
        struct tm lt;
        if (localtime_r(&now, &lt) != NULL) {
            const bool weekday = (lt.tm_wday >= 1 && lt.tm_wday <= 5);
            const bool peak_hr = (lt.tm_hour >= 9 && lt.tm_hour < 12) ||
                                 (lt.tm_hour >= 14 && lt.tm_hour < 18);
            is_peak = weekday && peak_hr;
        }
    }
    const double cny_per_1m = is_peak ? 0.276032 : 0.138016;
    const double est_m = cny / cny_per_1m;

    if (est_m >= 1000.0) {
        const double b = est_m / 1000.0;
        if (b >= 100.0) {
            snprintf(out, cap, "~%.0fB", b);
        } else if (b >= 10.0) {
            snprintf(out, cap, "~%.1fB", b);
        } else {
            snprintf(out, cap, "~%.2fB", b);
        }
    } else if (est_m >= 100.0) {
        snprintf(out, cap, "~%.0fM", est_m);
    } else if (est_m >= 10.0) {
        snprintf(out, cap, "~%.1fM", est_m);
    } else if (est_m >= 1.0) {
        snprintf(out, cap, "~%.2fM", est_m);
    } else {
        const double k = est_m * 1000.0;
        if (k >= 10.0) {
            snprintf(out, cap, "~%.0fK", k);
        } else {
            snprintf(out, cap, "~%.1fK", k);
        }
    }
}

static void format_net_speed(char *out, size_t cap, float kbps)
{
    if (kbps < 0.0f) {
        kbps = 0.0f;
    }
    if (kbps >= 1048576.0f) {
        const float gb = kbps / 1048576.0f;
        if (gb >= 100.0f) {
            snprintf(out, cap, "%.0fG/s", gb);
        } else {
            snprintf(out, cap, "%.1fG/s", gb);
        }
    } else if (kbps >= 1024.0f) {
        const float mb = kbps / 1024.0f;
        if (mb >= 100.0f) {
            snprintf(out, cap, "%.0fM/s", mb);
        } else if (mb >= 10.0f) {
            snprintf(out, cap, "%.1fM/s", mb);
        } else {
            snprintf(out, cap, "%.2fM/s", mb);
        }
    } else if (kbps >= 100.0f) {
        snprintf(out, cap, "%.0fK/s", kbps);
    } else {
        snprintf(out, cap, "%.1fK/s", kbps);
    }
}

static void clear_caches(void)
{
    memset(s_cache_top_title, 0, sizeof(s_cache_top_title));
    memset(s_cache_top_pool, 0, sizeof(s_cache_top_pool));
    memset(s_cache_top_main_rst, 0, sizeof(s_cache_top_main_rst));
    memset(s_cache_top_p1, 0, sizeof(s_cache_top_p1));
    memset(s_cache_top_p2, 0, sizeof(s_cache_top_p2));
    memset(s_cache_top_sub, 0, sizeof(s_cache_top_sub));
    memset(s_cache_ds_amt, 0, sizeof(s_cache_ds_amt));
    memset(s_cache_ds_tokens, 0, sizeof(s_cache_ds_tokens));
    memset(s_cache_top_agent, 0, sizeof(s_cache_top_agent));
    memset(s_cache_ds_agent, 0, sizeof(s_cache_ds_agent));
    memset(s_cache_pc_host, 0, sizeof(s_cache_pc_host));
    memset(s_cache_pc_val, 0, sizeof(s_cache_pc_val));
    memset(s_cache_pc_net_up, 0, sizeof(s_cache_pc_net_up));
    memset(s_cache_pc_net_down, 0, sizeof(s_cache_pc_net_down));
    memset(s_cache_media_state, 0, sizeof(s_cache_media_state));
    memset(s_cache_media_title, 0, sizeof(s_cache_media_title));
    memset(s_cache_media_artist, 0, sizeof(s_cache_media_artist));
    memset(s_cache_media_source, 0, sizeof(s_cache_media_source));
    memset(s_cache_loc_wifi, 0, sizeof(s_cache_loc_wifi));
    memset(s_cache_loc_batt, 0, sizeof(s_cache_loc_batt));
    memset(s_cache_loc_uptime, 0, sizeof(s_cache_loc_uptime));
    for (size_t i = 0; i < sizeof(s_bar_val) / sizeof(s_bar_val[0]); i++) {
        s_bar_val[i] = -1;
    }
    for (int i = 0; i < AI_SEG_COUNT; i++) {
        s_seg_state[i] = -2;
    }
    s_top_row2_mode = -1;
    s_top_agent_style = -1;
    s_ds_agent_style = -1;
    s_ds_font_mode = -1;
}

static void show_right_mode(right_mode_t rm)
{
    if (s_right_mode != rm) {
        s_right_mode = rm;
        set_shown(s_right_pc, rm == RIGHT_MODE_PC);
        set_shown(s_right_media, rm == RIGHT_MODE_MEDIA);
        set_shown(s_right_offline, rm == RIGHT_MODE_OFFLINE);
    }
}

void view_host_create(lv_obj_t *ai_parent, lv_obj_t *pc_parent)
{
    clear_caches();
    const lv_coord_t aw = P_AI_W - 2;    /* 112 */
    const lv_coord_t ah = P_AI_H - 2;    /* 160 */
    const lv_coord_t pw = P_PC_W - 2;    /* 112 */
    const lv_coord_t ph = P_PC_H - 2;    /* 160 */
    const lv_coord_t pad = 6;
    const lv_coord_t acw = aw - pad * 2; /* 100 */
    const lv_coord_t pcw = pw - pad * 2; /* 100 */
    (void)ah;

    /* ====================================================================
     * 左独立卡片：严格 50/50 上下对半（上半 y=0..79，中线 y=80，下半 y=81..159）
     * ==================================================================== */
    lv_obj_t *ai_hdr = ui_create_panel(ai_parent);
    lv_obj_set_pos(ai_hdr, 4, 4);
    lv_obj_set_size(ai_hdr, aw - 8, 18); /* 104 x 18 */
    lv_obj_set_style_radius(ai_hdr, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ai_hdr, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ai_hdr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(ai_hdr, 0, LV_PART_MAIN);

    lv_obj_t *ic_ai = ui_create_icon(ai_hdr, &icon_ai, UI_INVERT_TEXT);
    lv_obj_set_pos(ic_ai, 2, 1);
    lv_obj_set_size(ic_ai, 16, 16);

    s_top_title = ui_create_label(ai_hdr, "Gemini", UI_FONT_SMALL, UI_INVERT_TEXT);
    lv_obj_set_pos(s_top_title, 18, 2);

    s_top_agent_pill = ui_create_panel(ai_hdr);
    lv_obj_set_pos(s_top_agent_pill, 65, 2);
    lv_obj_set_size(s_top_agent_pill, 37, 14);
    lv_obj_set_style_radius(s_top_agent_pill, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_top_agent_pill, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_top_agent_pill, 0, LV_PART_MAIN);
    s_top_agent_lbl = ui_create_label(s_top_agent_pill, "离线", UI_FONT_TINY, UI_INVERT_TEXT);
    lv_obj_align(s_top_agent_lbl, LV_ALIGN_RIGHT_MID, -1, 0);

    /* 主池英雄百分比（18px Bold） + 右侧两行同时显示主池(周/月)与 5h 重置时间 */
    s_top_hero_pct = ui_create_label(ai_parent, "--%", UI_FONT_LARGE, UI_TEXT);
    lv_obj_set_pos(s_top_hero_pct, pad, 25);

    s_top_pool_lbl = ui_create_label(ai_parent, "周额度", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(s_top_pool_lbl, 50, 25);
    lv_obj_set_width(s_top_pool_lbl, 56);
    lv_obj_set_style_text_align(s_top_pool_lbl, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_top_pool_lbl, LV_LABEL_LONG_CLIP);

    s_top_main_reset = ui_create_label(ai_parent, "", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(s_top_main_reset, 50, 37);
    lv_obj_set_width(s_top_main_reset, 56);
    lv_obj_set_style_text_align(s_top_main_reset, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_top_main_reset, LV_LABEL_LONG_CLIP);

    /* 10 格精密刻度条（10 x 8x8px，间隔 2px，总宽 98px 居中于 112px） */
    for (int i = 0; i < AI_SEG_COUNT; i++) {
        lv_obj_t *seg = ui_create_panel(ai_parent);
        lv_obj_set_pos(seg, 7 + i * 10, 50);
        lv_obj_set_size(seg, 8, 8);
        lv_obj_set_style_radius(seg, 1, LV_PART_MAIN);
        lv_obj_set_style_bg_color(seg, UI_BG, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_color(seg, UI_GRAY_60, LV_PART_MAIN);
        lv_obj_set_style_border_width(seg, 1, LV_PART_MAIN);

        lv_obj_t *fill = ui_create_panel(seg);
        lv_obj_set_pos(fill, 0, 0);
        lv_obj_set_size(fill, 3, 6);
        lv_obj_set_style_radius(fill, 0, LV_PART_MAIN);
        lv_obj_set_style_bg_color(fill, UI_INVERT_BG, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(fill, 0, LV_PART_MAIN);
        lv_obj_add_flag(fill, LV_OBJ_FLAG_HIDDEN);

        s_seg_box[i] = seg;
        s_seg_fill[i] = fill;
    }

    /* 副窗行：5h 微标签 + 进度条 + 百分比（y=62..76，距中线留 4px） */
    s_sub_badge = ui_create_panel(ai_parent);
    lv_obj_set_pos(s_sub_badge, pad, 63);
    lv_obj_set_size(s_sub_badge, 20, 13);
    lv_obj_set_style_radius(s_sub_badge, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_sub_badge, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_sub_badge, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_sub_badge, UI_LINE, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_sub_badge, 1, LV_PART_MAIN);
    s_sub_badge_lbl = ui_create_label(s_sub_badge, "5h", UI_FONT_TINY, UI_TEXT);
    lv_obj_align(s_sub_badge_lbl, LV_ALIGN_CENTER, 0, 0);

    s_top_bar_2 = make_bar(ai_parent, 29, 65, 46, 8);
    s_top_pct_2 = ui_create_label(ai_parent, "--", UI_FONT_SMALL, UI_TEXT);
    lv_obj_set_pos(s_top_pct_2, 76, 62);
    lv_obj_set_width(s_top_pct_2, 30);
    lv_obj_set_style_text_align(s_top_pct_2, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    s_top_sub = ui_create_label(ai_parent, "单池同步", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(s_top_sub, 36, 63);
    lv_obj_set_width(s_top_sub, 70);
    lv_obj_set_style_text_align(s_top_sub, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_top_sub, LV_LABEL_LONG_DOT);
    lv_obj_add_flag(s_top_sub, LV_OBJ_FLAG_HIDDEN);

    /* ---- 正中分隔线：y=80（严格 80px / 80px 对半开） ------------------- */
    ui_create_hline(ai_parent, pad, 80, acw, UI_LINE_SOFT);

    /* ---- 下半（y=85..156）：DeepSeek（完全对称标题带 + 大字余额 + [dsh] 实时动态） */
    lv_obj_t *ds_hdr = ui_create_panel(ai_parent);
    lv_obj_set_pos(ds_hdr, 4, 85);
    lv_obj_set_size(ds_hdr, aw - 8, 18); /* 104 x 18 */
    lv_obj_set_style_radius(ds_hdr, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ds_hdr, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ds_hdr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(ds_hdr, 0, LV_PART_MAIN);

    lv_obj_t *ds_hdr_l = ui_create_label(ds_hdr, "DeepSeek", UI_FONT_SMALL, UI_INVERT_TEXT);
    lv_obj_set_pos(ds_hdr_l, 3, 2);

    s_ds_agent_pill = ui_create_panel(ds_hdr);
    lv_obj_set_pos(s_ds_agent_pill, 65, 2);
    lv_obj_set_size(s_ds_agent_pill, 37, 14);
    lv_obj_set_style_radius(s_ds_agent_pill, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_ds_agent_pill, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_ds_agent_pill, 0, LV_PART_MAIN);
    s_ds_agent_lbl = ui_create_label(s_ds_agent_pill, "离线", UI_FONT_TINY, UI_INVERT_TEXT);
    lv_obj_align(s_ds_agent_lbl, LV_ALIGN_RIGHT_MID, -1, 0);

    s_ds_amt = ui_create_label(ai_parent, "--", UI_FONT_LARGE, UI_TEXT);
    lv_obj_set_pos(s_ds_amt, pad, 108);
    lv_obj_set_width(s_ds_amt, 72);
    lv_label_set_long_mode(s_ds_amt, LV_LABEL_LONG_DOT);

    lv_obj_t *ds_api_lbl = ui_create_label(ai_parent, "API", UI_FONT_SMALL, UI_TEXT);
    lv_obj_set_pos(ds_api_lbl, 74, 107);
    lv_obj_set_width(ds_api_lbl, 32);
    lv_obj_set_style_text_align(ds_api_lbl, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    lv_obj_t *lbl_ds = ui_create_label(ai_parent, "余额", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(lbl_ds, 74, 120);
    lv_obj_set_width(lbl_ds, 32);
    lv_obj_set_style_text_align(lbl_ds, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    ui_create_hline(ai_parent, pad, 134, acw, UI_GRAY_80);

    lv_obj_t *tok_badge = ui_create_panel(ai_parent);
    lv_obj_set_pos(tok_badge, pad, 140);
    lv_obj_set_size(tok_badge, 36, 13);
    lv_obj_set_style_radius(tok_badge, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(tok_badge, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(tok_badge, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(tok_badge, UI_LINE, LV_PART_MAIN);
    lv_obj_set_style_border_width(tok_badge, 1, LV_PART_MAIN);
    lv_obj_t *tok_badge_lbl = ui_create_label(tok_badge, "Token", UI_FONT_TINY, UI_TEXT);
    lv_obj_align(tok_badge_lbl, LV_ALIGN_CENTER, 0, 0);

    s_ds_tokens = ui_create_label(ai_parent, "--", UI_FONT_SMALL, UI_TEXT);
    lv_obj_set_pos(s_ds_tokens, 44, 139);
    lv_obj_set_width(s_ds_tokens, 62);
    lv_obj_set_style_text_align(s_ds_tokens, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_ds_tokens, LV_LABEL_LONG_CLIP);

    /* ====================================================================
     * 右独立卡片·视图 1/2：电脑资源监控（CPU / MEM + 网络上行/下行）
     * ==================================================================== */
    s_right_pc = make_group(pc_parent, 0, 0, pw, ph);

    s_pc_host = ui_create_label(s_right_pc, "PC", UI_FONT_SMALL, UI_TEXT);
    lv_obj_set_pos(s_pc_host, pad, 4);
    lv_obj_set_width(s_pc_host, pcw - 18);
    lv_label_set_long_mode(s_pc_host, LV_LABEL_LONG_DOT);

    make_page_dots(s_right_pc, pw - pad - 13, 9, 0);
    ui_create_hline(s_right_pc, pad, 23, pcw, UI_GRAY_80);

    static const char *const k_res[2] = { "CPU", "MEM" };
    for (int i = 0; i < 2; i++) {
        const lv_coord_t by = 28 + i * 31;
        lv_obj_t *nm = ui_create_label(s_right_pc, k_res[i], UI_FONT_SMALL, UI_TEXT);
        lv_obj_set_pos(nm, pad, by);

        s_pc_val[i] = ui_create_label(s_right_pc, "--", UI_FONT_BODY, UI_TEXT);
        lv_obj_set_pos(s_pc_val[i], pad, by - 2);
        lv_obj_set_width(s_pc_val[i], pcw);
        lv_obj_set_style_text_align(s_pc_val[i], LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

        s_pc_bar[i] = make_bar(s_right_pc, pad, by + 16, pcw, 9);
    }

    ui_create_hline(s_right_pc, pad, 90, pcw, UI_LINE_SOFT);

    /* 网络上行（实心 ↑ 徽标 + 上行 + 速率） */
    lv_obj_t *up_pill = ui_create_panel(s_right_pc);
    lv_obj_set_pos(up_pill, pad, 95);
    lv_obj_set_size(up_pill, 16, 15);
    lv_obj_set_style_radius(up_pill, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(up_pill, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(up_pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(up_pill, 0, LV_PART_MAIN);
    lv_obj_t *up_arrow = ui_create_label(up_pill, "↑", UI_FONT_TINY, UI_INVERT_TEXT);
    lv_obj_align(up_arrow, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *up_lbl = ui_create_label(s_right_pc, "上行", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(up_lbl, 24, 96);

    s_pc_net_up = ui_create_label(s_right_pc, "--", UI_FONT_BODY, UI_TEXT);
    lv_obj_set_pos(s_pc_net_up, 46, 94);
    lv_obj_set_width(s_pc_net_up, 60);
    lv_obj_set_style_text_align(s_pc_net_up, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_pc_net_up, LV_LABEL_LONG_CLIP);

    /* 网络下行（空心 ↓ 徽标 + 下行 + 速率） */
    lv_obj_t *dn_pill = ui_create_panel(s_right_pc);
    lv_obj_set_pos(dn_pill, pad, 114);
    lv_obj_set_size(dn_pill, 16, 15);
    lv_obj_set_style_radius(dn_pill, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(dn_pill, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(dn_pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(dn_pill, UI_LINE, LV_PART_MAIN);
    lv_obj_set_style_border_width(dn_pill, 1, LV_PART_MAIN);
    lv_obj_t *dn_arrow = ui_create_label(dn_pill, "↓", UI_FONT_TINY, UI_TEXT);
    lv_obj_align(dn_arrow, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *dn_lbl = ui_create_label(s_right_pc, "下行", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(dn_lbl, 24, 115);

    s_pc_net_down = ui_create_label(s_right_pc, "--", UI_FONT_BODY, UI_TEXT);
    lv_obj_set_pos(s_pc_net_down, 46, 113);
    lv_obj_set_width(s_pc_net_down, 60);
    lv_obj_set_style_text_align(s_pc_net_down, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_pc_net_down, LV_LABEL_LONG_CLIP);

    ui_create_hline(s_right_pc, pad, 135, pcw, UI_LINE_SOFT);
    make_pc_pill(s_right_pc, pad, 140);
    lv_obj_t *pc_foot = ui_create_label(s_right_pc, "资源监控 1/2", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(pc_foot, pad + 26, 141);
    lv_obj_set_width(pc_foot, pcw - 26);
    lv_obj_set_style_text_align(pc_foot, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    /* ====================================================================
     * 右独立卡片·视图 2/2：正在播放音乐
     * ==================================================================== */
    s_right_media = make_group(pc_parent, 0, 0, pw, ph);

    lv_obj_t *ic_mus = ui_create_icon(s_right_media, &icon_music, UI_TEXT);
    lv_obj_set_pos(ic_mus, pad - 1, 4);
    lv_obj_set_size(ic_mus, 16, 16);

    lv_obj_t *m_pill = ui_create_panel(s_right_media);
    lv_obj_set_pos(m_pill, pad + 18, 4);
    lv_obj_set_size(m_pill, 46, 16);
    lv_obj_set_style_radius(m_pill, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(m_pill, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(m_pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(m_pill, 0, LV_PART_MAIN);
    s_media_state_lbl = ui_create_label(m_pill, "未播放", UI_FONT_SMALL, UI_INVERT_TEXT);
    lv_obj_align(s_media_state_lbl, LV_ALIGN_CENTER, 0, 0);

    make_page_dots(s_right_media, pw - pad - 13, 10, 1);
    ui_create_hline(s_right_media, pad, 25, pcw, UI_GRAY_80);

    s_media_title = ui_create_label(s_right_media, "未在播放", UI_FONT_MED, UI_TEXT);
    lv_obj_set_pos(s_media_title, pad, 34);
    lv_obj_set_size(s_media_title, pcw, 44);
    lv_label_set_long_mode(s_media_title, LV_LABEL_LONG_DOT);

    s_media_artist = ui_create_label(s_right_media, "--", UI_FONT_BODY, UI_TEXT);
    lv_obj_set_pos(s_media_artist, pad, 86);
    lv_obj_set_width(s_media_artist, pcw);
    lv_label_set_long_mode(s_media_artist, LV_LABEL_LONG_DOT);

    s_media_source = ui_create_label(s_right_media, "--", UI_FONT_SMALL, UI_TEXT);
    lv_obj_set_pos(s_media_source, pad, 111);
    lv_obj_set_width(s_media_source, pcw);
    lv_label_set_long_mode(s_media_source, LV_LABEL_LONG_DOT);

    ui_create_hline(s_right_media, pad, 135, pcw, UI_LINE_SOFT);
    make_pc_pill(s_right_media, pad, 140);
    lv_obj_t *m_foot = ui_create_label(s_right_media, "媒体播放 2/2", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(m_foot, pad + 26, 141);
    lv_obj_set_width(m_foot, pcw - 26);
    lv_obj_set_style_text_align(m_foot, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    /* ====================================================================
     * 右独立卡片·电脑离线态 + 本机状态摘要
     * ==================================================================== */
    s_right_offline = make_group(pc_parent, 0, 0, pw, ph);

    lv_obj_t *off_pill = ui_create_panel(s_right_offline);
    lv_obj_set_pos(off_pill, pad, 6);
    lv_obj_set_size(off_pill, 48, 16);
    lv_obj_set_style_radius(off_pill, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(off_pill, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(off_pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(off_pill, UI_LINE, LV_PART_MAIN);
    lv_obj_set_style_border_width(off_pill, 1, LV_PART_MAIN);
    lv_obj_t *off_lbl = ui_create_label(off_pill, "PC 离线", UI_FONT_TINY, UI_TEXT);
    lv_obj_align(off_lbl, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *off_st = ui_create_label(s_right_offline, "待机", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(off_st, pad + 50, 8);
    lv_obj_set_width(off_st, pcw - 50);
    lv_obj_set_style_text_align(off_st, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    lv_obj_t *off_hint1 = ui_create_label(s_right_offline, "等待上位机连接", UI_FONT_SMALL, UI_TEXT);
    lv_obj_set_pos(off_hint1, pad, 34);
    lv_obj_set_width(off_hint1, pcw);

    lv_obj_t *off_hint2 = ui_create_label(s_right_offline, "UDP 5005 / BLE", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(off_hint2, pad, 52);
    lv_obj_set_width(off_hint2, pcw);

    ui_create_hline(s_right_offline, pad, 79, pcw, UI_GRAY_80);

    lv_obj_t *loc_hdr = ui_create_label(s_right_offline, "本机状态", UI_FONT_SMALL, UI_TEXT);
    lv_obj_set_pos(loc_hdr, pad, 86);

    lv_obj_t *k_wifi = ui_create_label(s_right_offline, "Wi-Fi", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(k_wifi, pad, 106);
    s_loc_wifi = ui_create_label(s_right_offline, "--", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(s_loc_wifi, pad, 106);
    lv_obj_set_width(s_loc_wifi, pcw);
    lv_obj_set_style_text_align(s_loc_wifi, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    lv_obj_t *k_batt = ui_create_label(s_right_offline, "电池", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(k_batt, pad, 123);
    s_loc_batt = ui_create_label(s_right_offline, "--", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(s_loc_batt, pad, 123);
    lv_obj_set_width(s_loc_batt, pcw);
    lv_obj_set_style_text_align(s_loc_batt, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    lv_obj_t *k_up = ui_create_label(s_right_offline, "运行", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(k_up, pad, 140);
    s_loc_uptime = ui_create_label(s_right_offline, "--", UI_FONT_TINY, UI_TEXT);
    lv_obj_set_pos(s_loc_uptime, pad, 140);
    lv_obj_set_width(s_loc_uptime, pcw);
    lv_obj_set_style_text_align(s_loc_uptime, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    s_right_mode = RIGHT_MODE_NONE;
    show_right_mode(RIGHT_MODE_OFFLINE);
}

void view_host_update_local(const app_snapshot_t *snap, bool force)
{
    if (snap == NULL) {
        return;
    }
    if (force) {
        memset(s_cache_loc_wifi, 0, sizeof(s_cache_loc_wifi));
        memset(s_cache_loc_batt, 0, sizeof(s_cache_loc_batt));
        memset(s_cache_loc_uptime, 0, sizeof(s_cache_loc_uptime));
    }

    char buf[24];
    if (snap->net.wifi_state == NET_STATE_CONNECTED && snap->net.rssi != 0) {
        snprintf(buf, sizeof(buf), "%d dBm", (int)snap->net.rssi);
    } else if (snap->net.wifi_state == NET_STATE_CONNECTED) {
        (void)strlcpy(buf, "已连接", sizeof(buf));
    } else {
        (void)strlcpy(buf, "未连接", sizeof(buf));
    }
    set_cached(s_loc_wifi, s_cache_loc_wifi, sizeof(s_cache_loc_wifi), buf);

    if (snap->power.valid) {
        const int mv10 = (int)(snap->power.voltage * 100.0f + 0.5f);
        const char *src = (snap->power.source == APP_SRC_USB) ? "USB"
                                                              : (snap->power.charging ? "充电" : "电池");
        snprintf(buf, sizeof(buf), "%d.%02dV %s", mv10 / 100, mv10 % 100, src);
    } else {
        (void)strlcpy(buf, "--", sizeof(buf));
    }
    set_cached(s_loc_batt, s_cache_loc_batt, sizeof(s_cache_loc_batt), buf);

    const uint32_t up = (uint32_t)(esp_timer_get_time() / 1000000LL);
    if (up >= 86400u) {
        snprintf(buf, sizeof(buf), "%ud %uh", (unsigned)(up / 86400u), (unsigned)((up % 86400u) / 3600u));
    } else if (up >= 3600u) {
        snprintf(buf, sizeof(buf), "%uh %um", (unsigned)(up / 3600u), (unsigned)((up % 3600u) / 60u));
    } else {
        snprintf(buf, sizeof(buf), "%um %us", (unsigned)(up / 60u), (unsigned)(up % 60u));
    }
    set_cached(s_loc_uptime, s_cache_loc_uptime, sizeof(s_cache_loc_uptime), buf);
}

void view_host_update(const app_host_t *host, bool force)
{
    if (host == NULL) {
        return;
    }
    if (force) {
        clear_caches();
        s_right_mode = RIGHT_MODE_NONE;
    }

    const int64_t age_ms = esp_timer_get_time() / 1000 - host->received_ms;
    const bool fresh = host->valid && age_ms >= 0 && age_ms <= HOST_STALE_MS;
    const bool provider_fresh = fresh || host->quota_local;
    const bool has_media = fresh && host->media.valid && host->media.title[0] != '\0' &&
                           strcmp(host->media.state, "stopped") != 0;

    right_mode_t rm = RIGHT_MODE_OFFLINE;
    if (fresh) {
        if (host->view == HOST_VIEW_RESOURCES) {
            rm = RIGHT_MODE_PC;
        } else if (host->view == HOST_VIEW_MEDIA) {
            rm = RIGHT_MODE_MEDIA;
        } else {
            rm = has_media ? RIGHT_MODE_MEDIA : RIGHT_MODE_PC;
        }
    }
    show_right_mode(rm);

    /* ---- 手动选择主额度：优先遵循 preferred_quota ("gemini" / "kimi") -- */
    const bool has_gemini = provider_fresh && (host->gemini.percent_valid || host->gemini_5h.percent_valid);
    bool show_gemini = false;
    if (strcmp(host->preferred_quota, "gemini") == 0) {
        show_gemini = true;
    } else if (strcmp(host->preferred_quota, "kimi") == 0) {
        show_gemini = false;
    } else {
        show_gemini = has_gemini;
    }

    char pool_line[24] = "";
    char sub_rst_line[24] = "";
    char buf[40];

    if (show_gemini) {
        set_cached(s_top_title, s_cache_top_title, sizeof(s_cache_top_title), "Gemini");
        const bool g1_ok = provider_fresh && host->gemini.percent_valid;
        const bool g2_ok = provider_fresh && host->gemini_5h.percent_valid;
        const bool g_dual = g1_ok && g2_ok;
        const bool g_any = g1_ok || g2_ok;

        const app_host_provider_t *gp1 = g1_ok ? &host->gemini : &host->gemini_5h;
        if (g_dual) {
            format_prefixed_reset(pool_line, sizeof(pool_line), "周", "周额度", host->gemini.reset_at);
            format_prefixed_reset(sub_rst_line, sizeof(sub_rst_line), "5h", "", host->gemini_5h.reset_at);
        } else if (g_any) {
            const char *pfx = g1_ok ? "周" : "5h";
            const char *fb  = g1_ok ? "周额度" : "5h额度";
            format_prefixed_reset(pool_line, sizeof(pool_line), pfx, fb, gp1->reset_at);
            sub_rst_line[0] = '\0';
        } else {
            (void)strlcpy(pool_line, "周额度", sizeof(pool_line));
            sub_rst_line[0] = '\0';
        }
        set_cached(s_top_pool_lbl, s_cache_top_pool, sizeof(s_cache_top_pool), pool_line);
        set_cached(s_top_main_reset, s_cache_top_main_rst, sizeof(s_cache_top_main_rst), sub_rst_line);
        update_header_agent_badge(s_top_agent_pill, s_top_agent_lbl, &s_top_agent_style,
                                  s_cache_top_agent, sizeof(s_cache_top_agent),
                                  fresh, host->gemini.agent_state, host, "gemini");

        set_segmented_meter(g_any && gp1->percent_valid, gp1->percent);
        if (g_any && gp1->percent_valid) {
            snprintf(buf, sizeof(buf), "%d%%", (int)(gp1->percent + 0.5f));
        } else {
            (void)strlcpy(buf, "--%", sizeof(buf));
        }
        set_cached(s_top_hero_pct, s_cache_top_p1, sizeof(s_cache_top_p1), buf);

        const int row2_mode = (g_dual || !g_any) ? 0 : 1;
        if (s_top_row2_mode != row2_mode) {
            s_top_row2_mode = row2_mode;
            lv_obj_set_width(s_sub_badge, row2_mode == 0 ? 20 : 28);
            lv_label_set_text(s_sub_badge_lbl, row2_mode == 0 ? "5h" : "AGY");
            set_shown(s_top_bar_2, row2_mode == 0);
            set_shown(s_top_pct_2, row2_mode == 0);
            set_shown(s_top_sub, row2_mode == 1);
        }
        if (row2_mode == 0) {
            set_bar(s_top_bar_2, 2, g2_ok, host->gemini_5h.percent);
            if (g2_ok) {
                snprintf(buf, sizeof(buf), "%d%%", (int)(host->gemini_5h.percent + 0.5f));
            } else {
                (void)strlcpy(buf, "--", sizeof(buf));
            }
            set_cached(s_top_pct_2, s_cache_top_p2, sizeof(s_cache_top_p2), buf);
        } else {
            set_cached(s_top_sub, s_cache_top_sub, sizeof(s_cache_top_sub), "单池同步");
        }
    } else {
        set_cached(s_top_title, s_cache_top_title, sizeof(s_cache_top_title), "Kimi");
        const bool km_ok = provider_fresh && host->kimi.percent_valid;
        const bool k5_ok = provider_fresh && host->kimi_5h.percent_valid;
        if (provider_fresh) {
            format_prefixed_reset(pool_line, sizeof(pool_line), "月", "月额度", host->kimi.reset_at);
            format_prefixed_reset(sub_rst_line, sizeof(sub_rst_line), "5h", "", host->kimi_5h.reset_at);
        } else {
            (void)strlcpy(pool_line, "月额度", sizeof(pool_line));
            sub_rst_line[0] = '\0';
        }
        set_cached(s_top_pool_lbl, s_cache_top_pool, sizeof(s_cache_top_pool), pool_line);
        set_cached(s_top_main_reset, s_cache_top_main_rst, sizeof(s_cache_top_main_rst), sub_rst_line);
        update_header_agent_badge(s_top_agent_pill, s_top_agent_lbl, &s_top_agent_style,
                                  s_cache_top_agent, sizeof(s_cache_top_agent),
                                  fresh, host->kimi.agent_state, host, "kimi");

        if (s_top_row2_mode != 0) {
            s_top_row2_mode = 0;
            lv_obj_set_width(s_sub_badge, 20);
            lv_label_set_text(s_sub_badge_lbl, "5h");
            set_shown(s_top_bar_2, true);
            set_shown(s_top_pct_2, true);
            set_shown(s_top_sub, false);
        }
        set_segmented_meter(km_ok, host->kimi.percent);
        if (km_ok) {
            snprintf(buf, sizeof(buf), "%d%%", (int)(host->kimi.percent + 0.5f));
        } else {
            (void)strlcpy(buf, "--%", sizeof(buf));
        }
        set_cached(s_top_hero_pct, s_cache_top_p1, sizeof(s_cache_top_p1), buf);

        set_bar(s_top_bar_2, 2, k5_ok, host->kimi_5h.percent);
        if (k5_ok) {
            snprintf(buf, sizeof(buf), "%d%%", (int)(host->kimi_5h.percent + 0.5f));
        } else {
            (void)strlcpy(buf, "--", sizeof(buf));
        }
        set_cached(s_top_pct_2, s_cache_top_p2, sizeof(s_cache_top_p2), buf);
    }

    /* ---- DeepSeek 余额更新（与上段一致：18px 粗体左对齐，>=100 降 16px） */
    char ds_short[32] = "--";
    int ds_font_mode = 0; /* 0 = 18px bold, 1 = 16px */
    if (provider_fresh && host->deepseek.known) {
        const double rem = (double)host->deepseek.remaining;
        const bool is_cny = (host->deepseek.unit[0] == '\0' || strcmp(host->deepseek.unit, "CNY") == 0);
        const char *unit = is_cny ? "元" : host->deepseek.unit;
        if (rem >= 1000.0 || rem <= -1000.0) {
            snprintf(ds_short, sizeof(ds_short), "%.0f%s", rem, unit);
            ds_font_mode = 1;
        } else if (rem >= 100.0 || rem <= -100.0) {
            const int tenths = (int)(rem * 10.0 + (rem >= 0.0 ? 0.5 : -0.5));
            const unsigned abs_t = (tenths < 0) ? (unsigned)(-tenths) : (unsigned)tenths;
            snprintf(ds_short, sizeof(ds_short), "%s%u.%u%s",
                     (tenths < 0) ? "-" : "", (abs_t / 10u) % 1000u, abs_t % 10u, unit);
            ds_font_mode = 1;
        } else {
            const int cents = (int)(rem * 100.0 + (rem >= 0.0 ? 0.5 : -0.5));
            const unsigned abs_c = (cents < 0) ? (unsigned)(-cents) : (unsigned)cents;
            snprintf(ds_short, sizeof(ds_short), "%s%u.%02u%s",
                     (cents < 0) ? "-" : "", (abs_c / 100u) % 100u, abs_c % 100u, unit);
            ds_font_mode = is_cny ? 0 : 1;
        }
    }
    if (s_ds_font_mode != ds_font_mode) {
        s_ds_font_mode = ds_font_mode;
        lv_obj_set_style_text_font(s_ds_amt, ds_font_mode == 0 ? UI_FONT_LARGE : UI_FONT_MED, LV_PART_MAIN);
        lv_obj_set_y(s_ds_amt, ds_font_mode == 0 ? 108 : 110);
    }
    set_cached(s_ds_amt, s_cache_ds_amt, sizeof(s_cache_ds_amt), ds_short);
    update_header_agent_badge(s_ds_agent_pill, s_ds_agent_lbl, &s_ds_agent_style,
                              s_cache_ds_agent, sizeof(s_cache_ds_agent),
                              fresh, host->deepseek.agent_state, host, "deepseek");

    char ds_tok_buf[24] = "--";
    if (provider_fresh && host->deepseek.known) {
        format_deepseek_est_tokens(ds_tok_buf, sizeof(ds_tok_buf),
                                   (double)host->deepseek.remaining, host->deepseek.unit);
    }
    set_cached(s_ds_tokens, s_cache_ds_tokens, sizeof(s_cache_ds_tokens), ds_tok_buf);

    /* ---- 右卡·视图 1/2（电脑资源：CPU / MEM + 网络上行/下行） ---------- */
    const char *host_name = (fresh && host->hostname[0] != '\0') ? host->hostname : "PC";
    set_cached(s_pc_host, s_cache_pc_host, sizeof(s_cache_pc_host), host_name);

    const bool res_valid[2] = {
        fresh && host->cpu_valid,
        fresh && host->memory_valid,
    };
    const float res_val[2] = {
        host->cpu_percent,
        host->memory_percent,
    };
    for (int i = 0; i < 2; i++) {
        char pbuf[12];
        if (res_valid[i]) {
            int rounded = (int)(res_val[i] + 0.5f);
            if (rounded < 0) rounded = 0;
            if (rounded > 100) rounded = 100;
            snprintf(pbuf, sizeof(pbuf), "%d%%", rounded);
        } else {
            (void)strlcpy(pbuf, "--", sizeof(pbuf));
        }
        set_cached(s_pc_val[i], s_cache_pc_val[i], sizeof(s_cache_pc_val[i]), pbuf);
        set_bar(s_pc_bar[i], i, res_valid[i], res_val[i]);
    }

    char up_buf[16] = "--";
    char dn_buf[16] = "--";
    if (fresh && host->net_up_valid) {
        format_net_speed(up_buf, sizeof(up_buf), host->net_up_kbps);
    }
    if (fresh && host->net_down_valid) {
        format_net_speed(dn_buf, sizeof(dn_buf), host->net_down_kbps);
    }
    set_cached(s_pc_net_up, s_cache_pc_net_up, sizeof(s_cache_pc_net_up), up_buf);
    set_cached(s_pc_net_down, s_cache_pc_net_down, sizeof(s_cache_pc_net_down), dn_buf);

    /* ---- 右卡·视图 2/2（音乐播放） ------------------------------------- */
    set_cached(s_media_state_lbl, s_cache_media_state, sizeof(s_cache_media_state),
               localize_media_state(has_media ? host->media.state : "stopped"));
    set_cached(s_media_title, s_cache_media_title, sizeof(s_cache_media_title),
               has_media ? host->media.title : "未在播放");
    set_cached(s_media_artist, s_cache_media_artist, sizeof(s_cache_media_artist),
               has_media && host->media.artist[0] ? host->media.artist : "--");
    set_cached(s_media_source, s_cache_media_source, sizeof(s_cache_media_source),
               has_media && host->media.source[0] ? host->media.source : "--");
}
