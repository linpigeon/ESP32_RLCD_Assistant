/**
 * @file view_schedule.c
 * @brief 右栏「今日日程」（方案 A，146 x 259，内框 144 x 257）：
 *        标题 + 农历/节气倒计时副行 + 19px 舒展周条 + 134x46 宽日程卡 + 上下文底栏。
 */

#include "view_schedule.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "icons.h"
#include "lunar.h"
#include "scheduler.h"
#include "ui_theme.h"

#define WEEK_DAYS   7
#define CARD_MAX    SCHED_CARD_MAX

#define INK_TINY    2
#define INK_SMALL   3
#define INK_BODY    3

typedef struct {
    lv_obj_t *lbl_head;
    lv_obj_t *date_pill;                      /* 右上角年月圆角徽章（常态描边 / 月历反色） */
    lv_obj_t *lbl_date;
    lv_obj_t *lbl_sub;
    lv_obj_t *lbl_fest;                       /* 右对齐节气/节日倒计时 */

    lv_obj_t *wk_letter[WEEK_DAYS];
    lv_obj_t *wk_box[WEEK_DAYS];
    lv_obj_t *wk_num[WEEK_DAYS];
    lv_obj_t *wk_dot[WEEK_DAYS];
    lv_obj_t *strip_line;                     /* 周条下分隔线（月历展开时隐藏） */

    lv_obj_t *ban;                            /* 仅全天日程时显示 */
    lv_obj_t *ban_title;
    lv_obj_t *ban_right;

    lv_obj_t *card[CARD_MAX];
    lv_obj_t *card_accent[CARD_MAX];          /* 左侧 3px 黑强调条（当前/下一项） */
    lv_obj_t *card_dash[CARD_MAX];            /* 起止时间中间细横线 */
    lv_obj_t *card_split[CARD_MAX];           /* 时间列与内容区竖分隔线 */
    lv_obj_t *card_t0[CARD_MAX];
    lv_obj_t *card_t1[CARD_MAX];
    lv_obj_t *card_title[CARD_MAX];
    lv_obj_t *card_loc[CARD_MAX];

    lv_obj_t *lbl_empty;
    lv_obj_t *lbl_hint;
} sched_ui_t;

static sched_ui_t s_v;

static char s_cache_head[24];
static char s_cache_date[24];
static char s_cache_sub[48];
static char s_cache_fest[24];
static char s_cache_wk[WEEK_DAYS][8];
static char s_cache_ban_t[24];
static char s_cache_ban_r[12];
static char s_cache_t0[CARD_MAX][10];
static char s_cache_t1[CARD_MAX][10];
static char s_cache_title[CARD_MAX][SCHED_TITLE_LEN + 4];
static char s_cache_loc[CARD_MAX][SCHED_LOCATION_LEN + 4];
static char s_cache_hint[40];

static char  s_target[12];
static bool  s_loaded;
static bool  s_week_has[WEEK_DAYS];
static int   s_sig = -1;
static volatile bool s_dirty = false;

static char    s_strip_key[40];
static uint8_t s_week_dots_mask;

#define MON_COLS        7
#define MON_ROWS        6
#define MON_CELL_W      20
#define MON_CELL_H      29
#define MON_X0          2
#define MON_WD_Y        41
#define MON_LINE_Y      56
#define MON_Y0          59
#define MON_DOT_SIZE    2
#define MON_DOT_DY      25

static int  s_scroll = 0;
static bool s_expanded = false;
static int  s_last_expanded = -1;

static lv_obj_t *s_mon;
static lv_obj_t *s_mon_wd[MON_COLS];
static lv_obj_t *s_mon_today_box;
static lv_obj_t *s_mon_box;
static lv_obj_t *s_mon_num[MON_COLS * MON_ROWS];
static lv_obj_t *s_mon_lunar[MON_COLS * MON_ROWS];
static lv_obj_t *s_mon_dot[MON_COLS * MON_ROWS];
static char      s_cache_mon[MON_COLS * MON_ROWS][4];
static char      s_cache_mon_lunar[MON_COLS * MON_ROWS][16];
static char      s_mon_key[12];
static char      s_mon_render_key[28];

static const lv_font_t *s_sub_font = NULL;

static lv_coord_t measure_text_w(const lv_font_t *font, const char *text)
{
    if (font == NULL || text == NULL || text[0] == '\0') {
        return 0;
    }
    lv_point_t sz;
    lv_text_get_size(&sz, text, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return sz.x;
}

static void create_month_grid(lv_obj_t *parent);

static sched_day_t s_day;

static void date_shift(const char *src, int delta, char *out, size_t out_len)
{
    int y = 1970, m = 1, d = 1;
    if (src == NULL || sscanf(src, "%d-%d-%d", &y, &m, &d) != 3) {
        (void)strlcpy(out, src ? src : "", out_len);
        return;
    }
    struct tm t = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_hour = 12 };
    t.tm_mday += delta;
    mktime(&t);
    snprintf(out, out_len, "%04u-%02u-%02u",
             (unsigned)(t.tm_year + 1900) % 10000u,
             (unsigned)(t.tm_mon + 1) % 100u,
             (unsigned)t.tm_mday % 100u);
}

static int date_day_of(const char *iso)
{
    int y = 0, m = 0, d = 0;
    if (iso && sscanf(iso, "%d-%d-%d", &y, &m, &d) == 3) {
        return d;
    }
    return 0;
}

static int date_month_of(const char *iso)
{
    int y = 0, m = 0, d = 0;
    if (iso && sscanf(iso, "%d-%d-%d", &y, &m, &d) == 3) {
        return m;
    }
    return 0;
}

static int date_wday(const char *iso)
{
    int y = 0, m = 0, d = 0;
    if (iso == NULL || sscanf(iso, "%d-%d-%d", &y, &m, &d) != 3) {
        return 0;
    }
    struct tm t = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_hour = 12 };
    if (mktime(&t) == (time_t)-1) {
        return 0;
    }
    return (t.tm_wday + 6) % 7;
}

static void today_iso(const app_snapshot_t *snap, char *out, size_t out_len)
{
    snprintf(out, out_len, "%04u-%02u-%02u",
             (unsigned)(snap->local.tm_year + 1900) % 10000u,
             (unsigned)(snap->local.tm_mon + 1) % 100u,
             (unsigned)snap->local.tm_mday % 100u);
}

static int parse_hhmm_min(const char *s)
{
    int h = 0, m = 0;
    if (s == NULL || sscanf(s, "%d:%d", &h, &m) != 2) {
        return -1;
    }
    return h * 60 + m;
}

static lv_obj_t *make_box(lv_obj_t *parent, lv_coord_t x, lv_coord_t y,
                          lv_coord_t w, lv_coord_t h, lv_coord_t radius)
{
    lv_obj_t *o = ui_create_panel(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, radius, LV_PART_MAIN);
    return o;
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font,
                            lv_coord_t x, lv_coord_t y, lv_coord_t w, const char *text)
{
    lv_obj_t *lbl = ui_create_label(parent, text, font, UI_TEXT);
    lv_obj_set_pos(lbl, x, y);
    if (w > 0) {
        lv_obj_set_width(lbl, w);
    }
    return lbl;
}

static void create_week_strip(lv_obj_t *parent)
{
    static const char *const letters[WEEK_DAYS] = {
        "一", "二", "三", "四", "五", "六", "日",
    };

    for (int i = 0; i < WEEK_DAYS; i++) {
        const lv_coord_t x = SCHED_STRIP_X + i * SCHED_STRIP_CELL_W;

        s_v.wk_letter[i] = make_label(parent, UI_FONT_TINY, x,
                                      SCHED_STRIP_LETTER_Y - INK_TINY,
                                      SCHED_STRIP_CELL_W, letters[i]);
        lv_obj_set_style_text_align(s_v.wk_letter[i], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

        s_v.wk_box[i] = make_box(parent, x + 1, SCHED_STRIP_BOX_Y,
                                 SCHED_STRIP_BOX_W, SCHED_STRIP_BOX_H, 3);

        s_v.wk_num[i] = ui_create_label(s_v.wk_box[i], "", UI_FONT_SMALL, UI_TEXT);
        lv_obj_align(s_v.wk_num[i], LV_ALIGN_CENTER, 0, 0);

        s_v.wk_dot[i] = make_box(parent, x + SCHED_STRIP_CELL_W / 2 - 1,
                                 SCHED_STRIP_DOT_Y,
                                 SCHED_STRIP_DOT_SZ, SCHED_STRIP_DOT_SZ, 0);
        lv_obj_set_style_bg_color(s_v.wk_dot[i], UI_INVERT_BG, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(s_v.wk_dot[i], LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_add_flag(s_v.wk_dot[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void create_banner(lv_obj_t *parent)
{
    s_v.ban = make_box(parent, SCHED_CARD_X, SCHED_LIST_Y, SCHED_CARD_W, SCHED_BAN_H,
                       SCHED_CARD_RADIUS);
    lv_obj_set_style_border_width(s_v.ban, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_v.ban, UI_LINE, LV_PART_MAIN);

    s_v.ban_title = make_label(s_v.ban, UI_FONT_SMALL, 6, SCHED_BAN_TITLE_Y - INK_SMALL, 90, "");
    lv_obj_set_style_text_align(s_v.ban_title, LV_TEXT_ALIGN_LEFT, LV_PART_MAIN);
    lv_label_set_long_mode(s_v.ban_title, LV_LABEL_LONG_DOT);

    s_v.ban_right = make_label(s_v.ban, UI_FONT_TINY, 0, SCHED_BAN_RIGHT_Y - INK_TINY,
                               SCHED_CARD_W - 8, "");
    lv_obj_set_style_text_align(s_v.ban_right, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    lv_obj_add_flag(s_v.ban, LV_OBJ_FLAG_HIDDEN);
}

static void create_card(lv_obj_t *parent, int idx)
{
    lv_obj_t *card = make_box(parent, SCHED_CARD_X, 0, SCHED_CARD_W, SCHED_CARD_H,
                              SCHED_CARD_RADIUS);
    lv_obj_set_style_bg_color(card, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(card, UI_LINE, LV_PART_MAIN);
    s_v.card[idx] = card;

    /* 左侧 3px 实心强调条（当前或即将开始的日程显示） */
    s_v.card_accent[idx] = make_box(card, 0, 3, 3, SCHED_CARD_H - 8, 1);
    lv_obj_set_style_bg_color(s_v.card_accent[idx], UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_v.card_accent[idx], LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(s_v.card_accent[idx], LV_OBJ_FLAG_HIDDEN);

    s_v.card_t0[idx] = make_label(card, UI_FONT_TINY, SCHED_CARD_TIME_X,
                                  SCHED_CARD_T0_Y - INK_TINY, SCHED_CARD_TIME_W, "--:--");
    lv_obj_set_style_text_align(s_v.card_t0[idx], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

    s_v.card_dash[idx] = ui_create_hline(card, SCHED_CARD_TIME_X + 9, 21, 10, UI_LINE_SOFT);

    s_v.card_t1[idx] = make_label(card, UI_FONT_TINY, SCHED_CARD_TIME_X,
                                  SCHED_CARD_T1_Y - INK_TINY, SCHED_CARD_TIME_W, "--:--");
    lv_obj_set_style_text_align(s_v.card_t1[idx], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

    s_v.card_split[idx] = ui_create_vline(card, SCHED_CARD_SPLIT_X, 6,
                                          SCHED_CARD_H - 14, UI_GRAY_80);

    s_v.card_title[idx] = make_label(card, UI_FONT_BODY, SCHED_CARD_TITLE_X,
                                     SCHED_CARD_TITLE_Y - INK_BODY,
                                     SCHED_CARD_TITLE_W, "");
    lv_label_set_long_mode(s_v.card_title[idx], LV_LABEL_LONG_DOT);

    s_v.card_loc[idx] = make_label(card, UI_FONT_SMALL, SCHED_CARD_TITLE_X,
                                   SCHED_CARD_LOC_Y - INK_SMALL,
                                   SCHED_CARD_LOC_W, "");
    if (SCHED_CARD_LOC_SPACE > 0) {
        lv_obj_set_style_text_letter_space(s_v.card_loc[idx], SCHED_CARD_LOC_SPACE, LV_PART_MAIN);
    }
    lv_label_set_long_mode(s_v.card_loc[idx], LV_LABEL_LONG_DOT);

    lv_obj_add_flag(card, LV_OBJ_FLAG_HIDDEN);
}

void view_schedule_create(lv_obj_t *parent)
{
    memset(&s_v, 0, sizeof(s_v));
    memset(s_cache_head, 0, sizeof(s_cache_head));
    memset(s_cache_date, 0, sizeof(s_cache_date));
    memset(s_cache_sub, 0, sizeof(s_cache_sub));
    memset(s_cache_fest, 0, sizeof(s_cache_fest));
    memset(s_cache_wk, 0, sizeof(s_cache_wk));
    memset(s_cache_ban_t, 0, sizeof(s_cache_ban_t));
    memset(s_cache_ban_r, 0, sizeof(s_cache_ban_r));
    memset(s_cache_t0, 0, sizeof(s_cache_t0));
    memset(s_cache_t1, 0, sizeof(s_cache_t1));
    memset(s_cache_title, 0, sizeof(s_cache_title));
    memset(s_cache_loc, 0, sizeof(s_cache_loc));
    memset(s_cache_hint, 0, sizeof(s_cache_hint));
    memset(s_target, 0, sizeof(s_target));
    memset(&s_day, 0, sizeof(s_day));
    memset(s_cache_mon, 0, sizeof(s_cache_mon));
    memset(s_cache_mon_lunar, 0, sizeof(s_cache_mon_lunar));
    s_loaded = false;
    s_sig = -1;
    s_last_expanded = -1;
    s_sub_font = NULL;

    const lv_coord_t inner_w = P_SCHED_W - 2; /* 144 */
    const lv_coord_t inner_h = P_SCHED_H - 2; /* 257 */

    /* ---- 标题带 -------------------------------------------------------- */
    s_v.lbl_head = make_label(parent, UI_FONT_MED, 7, 2, 68, "今日日程");

    /* 右上角年月徽章：62x15 圆角微框，居中显示 "2026年12月"（月历模式反色） */
    s_v.date_pill = make_box(parent, 76, 4, 62, 15, 3);
    lv_obj_set_style_bg_color(s_v.date_pill, UI_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_v.date_pill, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_v.date_pill, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_v.date_pill, UI_LINE, LV_PART_MAIN);

    s_v.lbl_date = ui_create_label(s_v.date_pill, "--年--月", UI_FONT_TINY, UI_TEXT);
    lv_obj_align(s_v.lbl_date, LV_ALIGN_CENTER, 0, 0);

    s_v.lbl_sub = make_label(parent, UI_FONT_SMALL, 7, 22, inner_w - 14, "");
    lv_label_set_long_mode(s_v.lbl_sub, LV_LABEL_LONG_DOT);

    s_v.lbl_fest = make_label(parent, UI_FONT_SMALL, 7, 22, inner_w - 14, "");
    lv_obj_set_style_text_align(s_v.lbl_fest, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(s_v.lbl_fest, LV_LABEL_LONG_DOT);

    ui_create_hline(parent, 5, SCHED_HEAD_LINE_Y, inner_w - 10, UI_LINE);

    /* ---- 周条 ---------------------------------------------------------- */
    create_week_strip(parent);
    s_v.strip_line = ui_create_hline(parent, 5, SCHED_STRIP_LINE_Y, inner_w - 10, UI_GRAY_80);

    /* ---- 整月日历（默认隐藏） ------------------------------------------ */
    create_month_grid(parent);

    /* ---- 全天横幅 + 日程卡片 ------------------------------------------- */
    create_banner(parent);
    for (int i = 0; i < CARD_MAX; i++) {
        create_card(parent, i);
    }

    s_v.lbl_empty = make_label(parent, UI_FONT_BODY, 0, SCHED_LIST_Y + 42, inner_w, "暂无日程");
    lv_obj_set_style_text_align(s_v.lbl_empty, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_add_flag(s_v.lbl_empty, LV_OBJ_FLAG_HIDDEN);

    /* ---- 底部上下文提示带 ---------------------------------------------- */
    ui_create_hline(parent, 5, inner_h - SCHED_FOOT_H, inner_w - 10, UI_GRAY_80);

    s_v.lbl_hint = make_label(parent, UI_FONT_SMALL, 5,
                              inner_h - SCHED_FOOT_H + 1, inner_w - 10, "");
    lv_obj_set_style_text_align(s_v.lbl_hint, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
}

static void create_month_grid(lv_obj_t *parent)
{
    static const char *const wd_letters[MON_COLS] = {
        "一", "二", "三", "四", "五", "六", "日",
    };

    const lv_coord_t inner_w = P_SCHED_W - 2;
    const lv_coord_t inner_h = P_SCHED_H - 2;

    s_mon = ui_create_panel(parent);
    lv_obj_set_pos(s_mon, 0, 0);
    lv_obj_set_size(s_mon, inner_w, inner_h);
    lv_obj_set_style_bg_opa(s_mon, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_mon, 0, LV_PART_MAIN);
    lv_obj_add_flag(s_mon, LV_OBJ_FLAG_HIDDEN);

    /* 月历周一到周日表头 + 细分隔线 */
    for (int c = 0; c < MON_COLS; c++) {
        const lv_coord_t x = MON_X0 + c * MON_CELL_W;
        s_mon_wd[c] = make_label(s_mon, UI_FONT_TINY, x, MON_WD_Y, MON_CELL_W - 1, wd_letters[c]);
        lv_obj_set_style_text_align(s_mon_wd[c], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    }
    ui_create_hline(s_mon, 5, MON_LINE_Y, inner_w - 10, UI_GRAY_80);

    /* 今日细框（当选中日 != 今日时显示） */
    s_mon_today_box = ui_create_panel(s_mon);
    lv_obj_set_size(s_mon_today_box, MON_CELL_W - 1, MON_CELL_H - 1);
    lv_obj_set_style_radius(s_mon_today_box, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_mon_today_box, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_mon_today_box, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_mon_today_box, UI_LINE, LV_PART_MAIN);
    lv_obj_add_flag(s_mon_today_box, LV_OBJ_FLAG_HIDDEN);

    /* 选中日反色实心框（覆盖公历日 + 农历/节气 + 日程点） */
    s_mon_box = ui_create_panel(s_mon);
    lv_obj_set_size(s_mon_box, MON_CELL_W - 1, MON_CELL_H - 1);
    lv_obj_set_style_radius(s_mon_box, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_mon_box, UI_INVERT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_mon_box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_mon_box, 0, LV_PART_MAIN);
    lv_obj_add_flag(s_mon_box, LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < MON_COLS * MON_ROWS; i++) {
        const lv_coord_t x = MON_X0 + (i % MON_COLS) * MON_CELL_W;
        const lv_coord_t y = MON_Y0 + (i / MON_COLS) * MON_CELL_H;

        s_mon_num[i] = make_label(s_mon, UI_FONT_SMALL, x, y, MON_CELL_W - 1, "");
        lv_obj_set_style_text_align(s_mon_num[i], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

        s_mon_lunar[i] = make_label(s_mon, UI_FONT_MICRO, x, y + 13, MON_CELL_W - 1, "");
        lv_obj_set_style_text_align(s_mon_lunar[i], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

        s_mon_dot[i] = make_box(s_mon, x + (MON_CELL_W - 1) / 2 - MON_DOT_SIZE / 2,
                                y + MON_DOT_DY, MON_DOT_SIZE, MON_DOT_SIZE, 0);
        lv_obj_set_style_bg_color(s_mon_dot[i], UI_TEXT, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(s_mon_dot[i], LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_add_flag(s_mon_dot[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static int fit_cards(lv_coord_t list_y)
{
    const lv_coord_t bottom = (P_SCHED_H - 2) - SCHED_FOOT_H - 1;
    const lv_coord_t avail = bottom - list_y;
    if (avail <= 0) {
        return 0;
    }
    int n = (avail + SCHED_CARD_GAP) / (SCHED_CARD_H + SCHED_CARD_GAP);
    if (n > CARD_MAX) {
        n = CARD_MAX;
    }
    return n;
}

static void layout_view(bool has_banner, bool expanded)
{
    if (expanded) {
        lv_obj_set_pos(s_mon, 0, 0);
        return;
    }

    for (int i = 0; i < WEEK_DAYS; i++) {
        const lv_coord_t x = SCHED_STRIP_X + i * SCHED_STRIP_CELL_W;
        lv_obj_set_pos(s_v.wk_letter[i], x, SCHED_STRIP_LETTER_Y - INK_TINY);
        lv_obj_set_pos(s_v.wk_box[i], x + 1, SCHED_STRIP_BOX_Y);
        lv_obj_set_pos(s_v.wk_dot[i], x + SCHED_STRIP_CELL_W / 2 - 1, SCHED_STRIP_DOT_Y);
    }

    const lv_coord_t ban_y = SCHED_LIST_Y;
    lv_obj_set_pos(s_v.ban, SCHED_CARD_X, ban_y);

    const lv_coord_t card_y0 = ban_y + (has_banner ? SCHED_BAN_H + SCHED_CARD_GAP : 0);
    for (int i = 0; i < CARD_MAX; i++) {
        lv_obj_set_pos(s_v.card[i], SCHED_CARD_X,
                       card_y0 + i * (SCHED_CARD_H + SCHED_CARD_GAP));
    }

    const lv_coord_t mid = (card_y0 + ((P_SCHED_H - 2) - SCHED_FOOT_H - 1)) / 2;
    lv_obj_set_pos(s_v.lbl_empty, 0, mid - 10);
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

static void load_day(const char *target)
{
    memset(&s_day, 0, sizeof(s_day));
    if (scheduler_get_day(target, &s_day) != ESP_OK) {
        s_day.count = 0;
    }

    const int wd = date_wday(target);
    for (int i = 0; i < WEEK_DAYS; i++) {
        char iso[12];
        date_shift(target, i - wd, iso, sizeof(iso));
        sched_day_t d;
        memset(&d, 0, sizeof(d));
        s_week_has[i] = (scheduler_get_day(iso, &d) == ESP_OK) && (d.count > 0);
    }
}

static void update_week_strip(const char *today, const char *target)
{
    uint8_t new_mask = 0;
    for (int i = 0; i < WEEK_DAYS; i++) {
        if (s_week_has[i]) {
            new_mask |= (uint8_t)(1u << i);
        }
    }

    char key[40];
    snprintf(key, sizeof(key), "%s|%s|%02x", today, target, (unsigned)new_mask);
    if (strcmp(key, s_strip_key) == 0) {
        return;
    }
    (void)strlcpy(s_strip_key, key, sizeof(s_strip_key));
    s_week_dots_mask = new_mask;

    const int wd = date_wday(target);
    char iso[12];

    for (int i = 0; i < WEEK_DAYS; i++) {
        date_shift(target, i - wd, iso, sizeof(iso));
        char num[8];
        snprintf(num, sizeof(num), "%d", date_day_of(iso));
        set_cached(s_v.wk_num[i], s_cache_wk[i], sizeof(s_cache_wk[i]), num);

        const bool is_target = (strcmp(iso, target) == 0);
        const bool is_today = (strcmp(iso, today) == 0);

        if (is_target) {
            lv_obj_set_style_bg_color(s_v.wk_box[i], UI_INVERT_BG, LV_PART_MAIN);
            lv_obj_set_style_bg_opa(s_v.wk_box[i], LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_width(s_v.wk_box[i], 0, LV_PART_MAIN);
            lv_obj_set_style_text_color(s_v.wk_num[i], UI_INVERT_TEXT, LV_PART_MAIN);
        } else if (is_today) {
            lv_obj_set_style_bg_opa(s_v.wk_box[i], LV_OPA_TRANSP, LV_PART_MAIN);
            lv_obj_set_style_border_width(s_v.wk_box[i], 1, LV_PART_MAIN);
            lv_obj_set_style_border_color(s_v.wk_box[i], UI_LINE, LV_PART_MAIN);
            lv_obj_set_style_text_color(s_v.wk_num[i], UI_TEXT, LV_PART_MAIN);
        } else {
            lv_obj_set_style_bg_opa(s_v.wk_box[i], LV_OPA_TRANSP, LV_PART_MAIN);
            lv_obj_set_style_border_width(s_v.wk_box[i], 0, LV_PART_MAIN);
            lv_obj_set_style_text_color(s_v.wk_num[i], UI_TEXT, LV_PART_MAIN);
        }

        if (s_week_has[i]) {
            lv_obj_remove_flag(s_v.wk_dot[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_v.wk_dot[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/** 仅当存在用户全天事件时占用独立横幅（节气/节日倒计时已融合进标题副行）。 */
static bool build_all_day_banner(char *title, size_t title_len, char *right, size_t right_len)
{
    for (int i = 0; i < s_day.count; i++) {
        if (s_day.items[i].all_day && s_day.items[i].title[0]) {
            ui_utf8_copy(title, title_len, s_day.items[i].title);
            (void)strlcpy(right, "全天", right_len);
            return true;
        }
    }
    return false;
}

static void set_card_time(int idx, const sched_event_t *e)
{
    if (e->all_day) {
        set_cached(s_v.card_t0[idx], s_cache_t0[idx], sizeof(s_cache_t0[idx]), "全天");
        lv_obj_add_flag(s_v.card_t1[idx], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_v.card_dash[idx], LV_OBJ_FLAG_HIDDEN);
        return;
    }

    set_cached(s_v.card_t0[idx], s_cache_t0[idx], sizeof(s_cache_t0[idx]),
               e->start[0] ? e->start : "--:--");
    set_cached(s_v.card_t1[idx], s_cache_t1[idx], sizeof(s_cache_t1[idx]),
               e->end[0] ? e->end : "");
    lv_obj_remove_flag(s_v.card_t1[idx], LV_OBJ_FLAG_HIDDEN);
    if (e->end[0]) {
        lv_obj_remove_flag(s_v.card_dash[idx], LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_v.card_dash[idx], LV_OBJ_FLAG_HIDDEN);
    }
}

void view_schedule_update(const app_snapshot_t *snap, bool force)
{
    if (snap == NULL) {
        return;
    }

    if (s_dirty) {
        s_dirty = false;
        s_loaded = false;
        s_mon_render_key[0] = '\0';
    }

    if (force) {
        memset(s_cache_head, 0, sizeof(s_cache_head));
        memset(s_cache_date, 0, sizeof(s_cache_date));
        memset(s_cache_sub, 0, sizeof(s_cache_sub));
        memset(s_cache_fest, 0, sizeof(s_cache_fest));
        memset(s_cache_wk, 0, sizeof(s_cache_wk));
        memset(s_cache_ban_t, 0, sizeof(s_cache_ban_t));
        memset(s_cache_ban_r, 0, sizeof(s_cache_ban_r));
        memset(s_cache_t0, 0, sizeof(s_cache_t0));
        memset(s_cache_t1, 0, sizeof(s_cache_t1));
        memset(s_cache_title, 0, sizeof(s_cache_title));
        memset(s_cache_loc, 0, sizeof(s_cache_loc));
        memset(s_cache_hint, 0, sizeof(s_cache_hint));
        s_strip_key[0] = '\0';
        s_mon_render_key[0] = '\0';
        s_loaded = false;
        s_sig = -1;
    }

    char today[12];
    char target[12];
    today_iso(snap, today, sizeof(today));
    const int day_off = (int)snap->prefs.sched_day_offset;
    if (day_off != 0) {
        date_shift(today, day_off, target, sizeof(target));
    } else {
        (void)strlcpy(target, today, sizeof(target));
    }

    if (!s_loaded || strcmp(target, s_target) != 0) {
        const bool day_changed = (strcmp(target, s_target) != 0);
        load_day(target);
        (void)strlcpy(s_target, target, sizeof(s_target));
        s_loaded = true;
        if (day_changed) {
            s_scroll = 0;
        }
        s_sig = -1;
    }

    /* ---- 标题带 -------------------------------------------------------- */
    int ty = 0, tm_ = 0, td = 0;
    const bool target_ok = (sscanf(target, "%d-%d-%d", &ty, &tm_, &td) == 3);
    int cur_y = 0, cur_m = 0, cur_d = 0;
    const bool today_ok = (sscanf(today, "%d-%d-%d", &cur_y, &cur_m, &cur_d) == 3);

    char head[24];
    if (s_expanded) {
        const bool same_month = target_ok && today_ok && (ty == cur_y) && (tm_ == cur_m);
        (void)strlcpy(head, same_month ? "本月日历" : "整月日历", sizeof(head));
    } else if (day_off == 0) {
        (void)strlcpy(head, "今日日程", sizeof(head));
    } else if (day_off == 1) {
        (void)strlcpy(head, "明日日程", sizeof(head));
    } else if (day_off == -1) {
        (void)strlcpy(head, "昨日日程", sizeof(head));
    } else {
        char wd_head[8] = { 0 };
        app_state_date_to_weekday(target, wd_head, sizeof(wd_head));
        snprintf(head, sizeof(head), "%s日程", wd_head);
    }
    set_cached(s_v.lbl_head, s_cache_head, sizeof(s_cache_head), head);

    char date_txt[24];
    if (target_ok) {
        snprintf(date_txt, sizeof(date_txt), "%04d年%d月", ty, tm_);
    } else {
        (void)strlcpy(date_txt, "--年--月", sizeof(date_txt));
    }
    set_cached(s_v.lbl_date, s_cache_date, sizeof(s_cache_date), date_txt);

    /* 副行：完整当天农历（干支年 + 月 + 日）+ 当日节气/节日或 7 天内倒计时 */
    char sub[48] = "农历--";
    char fest[24] = "";
    const lv_font_t *want_sub_font = UI_FONT_SMALL;
    const lv_coord_t sub_max_w = (P_SCHED_W - 2) - 14; /* 130 px */

    if (target_ok) {
        lunar_date_t ld;
        if (lunar_from_solar(ty, tm_, td, &ld)) {
            const char *ev_today = (ld.festival != NULL) ? ld.festival : ld.solar_term;
            char ev_short[16] = { 0 };
            int ev_days = -1;
            if (ev_today != NULL) {
                (void)strlcpy(fest, ev_today, sizeof(fest));
                ev_days = 0;
            } else {
                char fname[16] = { 0 };
                ev_days = lunar_find_festival(ty, tm_, td, 7, fname, sizeof(fname));
                if (ev_days > 0) {
                    /* 倒计时去掉末尾“节”字（如“重阳节”→“重阳”），为完整干支年腾空间 */
                    (void)strlcpy(ev_short, fname, sizeof(ev_short));
                    const size_t flen = strlen(ev_short);
                    if (flen > 3 && strcmp(ev_short + flen - 3, "节") == 0) {
                        ev_short[flen - 3] = '\0';
                    }
                    snprintf(fest, sizeof(fest), "%s %u天后", ev_short, (unsigned)ev_days % 100u);
                }
            }

            if (fest[0] == '\0') {
                snprintf(sub, sizeof(sub), "农历%s年%s%s",
                         ld.year_ganzhi, ld.month_name, ld.day_name);
                if (measure_text_w(UI_FONT_SMALL, sub) > sub_max_w) {
                    want_sub_font = UI_FONT_TINY;
                }
            } else {
                /* 右侧有节气/节日时：农历十一月用传统二字“冬月”，避免和倒计时挤压 */
                const char *m_disp = (!ld.leap && ld.month == 11) ? "冬月" : ld.month_name;
                snprintf(sub, sizeof(sub), "%s年%s%s", ld.year_ganzhi, m_disp, ld.day_name);

                if (measure_text_w(UI_FONT_SMALL, sub) +
                        measure_text_w(UI_FONT_SMALL, fest) + 4 <= sub_max_w) {
                    want_sub_font = UI_FONT_SMALL;
                } else {
                    want_sub_font = UI_FONT_TINY;
                    if (ev_days > 0 &&
                        measure_text_w(UI_FONT_TINY, sub) +
                            measure_text_w(UI_FONT_TINY, fest) + 4 > sub_max_w) {
                        snprintf(fest, sizeof(fest), "%s%u天后",
                                 ev_short, (unsigned)ev_days % 100u);
                    }
                    if (ev_days > 0 &&
                        measure_text_w(UI_FONT_TINY, sub) +
                            measure_text_w(UI_FONT_TINY, fest) + 4 > sub_max_w) {
                        snprintf(fest, sizeof(fest), "%s%u天",
                                 ev_short, (unsigned)ev_days % 100u);
                    }
                }
            }
        }
    }
    if (s_sub_font != want_sub_font) {
        s_sub_font = want_sub_font;
        const lv_coord_t sy = (want_sub_font == UI_FONT_SMALL) ? 22 : 23;
        lv_obj_set_style_text_font(s_v.lbl_sub, want_sub_font, LV_PART_MAIN);
        lv_obj_set_style_text_font(s_v.lbl_fest, want_sub_font, LV_PART_MAIN);
        lv_obj_set_y(s_v.lbl_sub, sy);
        lv_obj_set_y(s_v.lbl_fest, sy);
    }
    if (fest[0] != '\0') {
        const lv_coord_t fw = measure_text_w(want_sub_font, fest);
        const lv_coord_t sw = (sub_max_w > fw + 4) ? (sub_max_w - fw - 4) : 66;
        lv_obj_set_width(s_v.lbl_sub, sw);
    } else {
        lv_obj_set_width(s_v.lbl_sub, sub_max_w);
    }
    set_cached(s_v.lbl_sub, s_cache_sub, sizeof(s_cache_sub), sub);
    set_cached(s_v.lbl_fest, s_cache_fest, sizeof(s_cache_fest), fest);

    /* ---- 展开/收起月历 ------------------------------------------------- */
    if ((int)s_expanded != s_last_expanded) {
        s_last_expanded = (int)s_expanded;
        for (int i = 0; i < WEEK_DAYS; i++) {
            lv_obj_t *objs[] = { s_v.wk_letter[i], s_v.wk_box[i], s_v.wk_num[i], s_v.wk_dot[i] };
            for (size_t k = 0; k < sizeof(objs) / sizeof(objs[0]); k++) {
                if (s_expanded) {
                    lv_obj_add_flag(objs[k], LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_remove_flag(objs[k], LV_OBJ_FLAG_HIDDEN);
                }
            }
        }
        if (s_expanded) {
            lv_obj_add_flag(s_v.strip_line, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_mon, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(s_v.date_pill, UI_INVERT_BG, LV_PART_MAIN);
            lv_obj_set_style_border_width(s_v.date_pill, 0, LV_PART_MAIN);
            lv_obj_set_style_text_color(s_v.lbl_date, UI_INVERT_TEXT, LV_PART_MAIN);
        } else {
            lv_obj_remove_flag(s_v.strip_line, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_mon, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(s_v.date_pill, UI_BG, LV_PART_MAIN);
            lv_obj_set_style_border_width(s_v.date_pill, 1, LV_PART_MAIN);
            lv_obj_set_style_text_color(s_v.lbl_date, UI_TEXT, LV_PART_MAIN);
        }
        s_sig = -1;
    }

    if (s_expanded && target_ok) {
        char rkey[28];
        snprintf(rkey, sizeof(rkey), "%s|%s", today, target);
        if (strcmp(rkey, s_mon_render_key) != 0) {
            (void)strlcpy(s_mon_render_key, rkey, sizeof(s_mon_render_key));
            char mkey[12];
            snprintf(mkey, sizeof(mkey), "%04d-%02d", ty, tm_);
            if (strcmp(mkey, s_mon_key) != 0) {
                (void)strlcpy(s_mon_key, mkey, sizeof(s_mon_key));
                for (int i = 0; i < MON_COLS * MON_ROWS; i++) {
                    s_cache_mon[i][0] = '\0';
                    s_cache_mon_lunar[i][0] = '\0';
                }
            }
            char first[12];
            snprintf(first, sizeof(first), "%04d-%02d-01", ty, tm_);
            const int wd1 = date_wday(first);
            const int target_idx = (td - 1) + wd1;
            int today_idx = -1;

            for (int i = 0; i < MON_COLS * MON_ROWS; i++) {
                char iso[12];
                date_shift(first, i - wd1, iso, sizeof(iso));
                const int dd = date_day_of(iso);
                const int mm = date_month_of(iso);
                const bool in_month = (mm == tm_);

                char num[4] = "";
                const char *lcell = "";
                if (in_month) {
                    snprintf(num, sizeof(num), "%d", dd);
                    lunar_date_t cld;
                    if (lunar_from_solar(ty, tm_, dd, &cld) && cld.cell_text != NULL) {
                        lcell = cld.cell_text;
                    }
                    if (strcmp(iso, today) == 0) {
                        today_idx = i;
                    }
                }
                set_cached(s_mon_num[i], s_cache_mon[i], sizeof(s_cache_mon[i]), num);
                set_cached(s_mon_lunar[i], s_cache_mon_lunar[i],
                           sizeof(s_cache_mon_lunar[i]), lcell);

                const bool is_sel = (i == target_idx);
                lv_obj_set_style_text_color(s_mon_num[i],
                                            is_sel ? UI_INVERT_TEXT : UI_TEXT, LV_PART_MAIN);
                lv_obj_set_style_text_color(s_mon_lunar[i],
                                            is_sel ? UI_INVERT_TEXT : UI_TEXT, LV_PART_MAIN);

                sched_day_t d;
                memset(&d, 0, sizeof(d));
                const bool has = in_month && (scheduler_get_day(iso, &d) == ESP_OK) && (d.count > 0);
                if (has) {
                    lv_obj_set_style_bg_color(s_mon_dot[i],
                                              is_sel ? UI_INVERT_TEXT : UI_TEXT, LV_PART_MAIN);
                    lv_obj_remove_flag(s_mon_dot[i], LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(s_mon_dot[i], LV_OBJ_FLAG_HIDDEN);
                }
            }

            if (today_idx >= 0 && today_idx != target_idx) {
                const lv_coord_t tx = MON_X0 + (today_idx % MON_COLS) * MON_CELL_W;
                const lv_coord_t ty_box = MON_Y0 + (today_idx / MON_COLS) * MON_CELL_H;
                lv_obj_set_pos(s_mon_today_box, tx, ty_box);
                lv_obj_remove_flag(s_mon_today_box, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_mon_today_box, LV_OBJ_FLAG_HIDDEN);
            }

            const int row = (target_idx >= 0) ? (target_idx / MON_COLS) : 0;
            const int col = (target_idx >= 0) ? (target_idx % MON_COLS) : 0;
            const lv_coord_t bx = MON_X0 + col * MON_CELL_W;
            const lv_coord_t by = MON_Y0 + row * MON_CELL_H;
            lv_obj_set_pos(s_mon_box, bx, by);
            lv_obj_remove_flag(s_mon_box, LV_OBJ_FLAG_HIDDEN);
        }
    }

    update_week_strip(today, target);

    /* ---- 全天事件横幅 -------------------------------------------------- */
    char ban_t[24] = { 0 };
    char ban_r[12] = { 0 };
    const bool has_banner = build_all_day_banner(ban_t, sizeof(ban_t), ban_r, sizeof(ban_r));
    if (has_banner && !s_expanded) {
        set_cached(s_v.ban_title, s_cache_ban_t, sizeof(s_cache_ban_t), ban_t);
        set_cached(s_v.ban_right, s_cache_ban_r, sizeof(s_cache_ban_r), ban_r);
        lv_obj_remove_flag(s_v.ban, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_v.ban, LV_OBJ_FLAG_HIDDEN);
    }

    /* ---- 确定重点强调项（今日首个未结束项，否则第 0 项） ---------------- */
    int active_ei = -1;
    if (s_day.count > 0) {
        if (day_off == 0) {
            const int now_min = snap->local.tm_hour * 60 + snap->local.tm_min;
            for (int i = 0; i < s_day.count; i++) {
                const int em = parse_hhmm_min(s_day.items[i].end);
                const int sm = parse_hhmm_min(s_day.items[i].start);
                if (s_day.items[i].all_day || em >= now_min || (em < 0 && sm >= now_min)) {
                    active_ei = i;
                    break;
                }
            }
        }
        if (active_ei < 0) {
            active_ei = 0;
        }
    }

    /* ---- 日程卡片 ------------------------------------------------------ */
    const lv_coord_t list_y = SCHED_LIST_Y + (has_banner ? SCHED_BAN_H + SCHED_CARD_GAP : 0);
    int visible = fit_cards(list_y);
    if (visible > s_day.count) {
        visible = s_day.count;
    }

    int max_scroll = (int)s_day.count - visible;
    if (max_scroll < 0) max_scroll = 0;
    if (s_scroll < 0) s_scroll = 0;
    if (s_scroll > max_scroll) s_scroll = max_scroll;

    for (int i = 0; i < CARD_MAX; i++) {
        if (i >= visible || s_expanded) {
            lv_obj_add_flag(s_v.card[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        const int ei = s_scroll + i;
        if (ei >= (int)s_day.count) {
            lv_obj_add_flag(s_v.card[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        const sched_event_t *e = &s_day.items[ei];

        set_card_time(i, e);
        if (ei == active_ei) {
            lv_obj_remove_flag(s_v.card_accent[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_v.card_accent[i], LV_OBJ_FLAG_HIDDEN);
        }

        set_cached(s_v.card_title[i], s_cache_title[i], sizeof(s_cache_title[i]),
                   e->title[0] ? e->title : "(无标题)");

        if (e->location[0]) {
            set_cached(s_v.card_loc[i], s_cache_loc[i], sizeof(s_cache_loc[i]), e->location);
            lv_obj_remove_flag(s_v.card_loc[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_v.card_loc[i], LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_remove_flag(s_v.card[i], LV_OBJ_FLAG_HIDDEN);
    }

    if (visible == 0 && !s_expanded) {
        lv_obj_remove_flag(s_v.lbl_empty, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_v.lbl_empty, LV_OBJ_FLAG_HIDDEN);
    }

    const int sig = (has_banner ? 1 : 0) | (visible << 2) | (s_expanded ? 64 : 0);
    if (sig != s_sig) {
        s_sig = sig;
        layout_view(has_banner, s_expanded);
    }

    /* ---- 底部上下文提示 ------------------------------------------------ */
    char hint[40];
    const int hidden = (int)s_day.count - visible - s_scroll;
    if (s_expanded) {
        if (s_day.count > 0) {
            snprintf(hint, sizeof(hint), "共 %d 项 · 长按收起", (int)s_day.count);
        } else {
            (void)strlcpy(hint, "无日程 · 长按收起", sizeof(hint));
        }
    } else if (s_scroll > 0 || hidden > 0) {
        snprintf(hint, sizeof(hint), "%d-%d/%d · 双击翻",
                 s_scroll + 1, s_scroll + visible, (int)s_day.count);
    } else if (s_day.count > 0) {
        snprintf(hint, sizeof(hint), "共 %d 项 · 长按月历", (int)s_day.count);
    } else {
        (void)strlcpy(hint, "暂无日程 · 长按月历", sizeof(hint));
    }
    set_cached(s_v.lbl_hint, s_cache_hint, sizeof(s_cache_hint), hint);
}

void view_schedule_mark_dirty(void)
{
    s_dirty = true;
}

void view_schedule_scroll(int delta)
{
    if (s_expanded) {
        return;
    }
    s_scroll += delta;
    if (s_scroll < 0) {
        s_scroll = 0;
    }
}

void view_schedule_calendar_toggle(void)
{
    s_expanded = !s_expanded;
    s_dirty = true;
}

bool view_schedule_is_expanded(void)
{
    return s_expanded;
}
