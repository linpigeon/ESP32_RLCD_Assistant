/**
 * @file ui_theme.h
 * @brief 界面设计常量：配色、字号、间距、面板几何。
 *
 * 设计原则（针对 4.2" 单色反射屏）：
 *   1. 只用「纯黑 / 纯白 / 少数几档抖动灰」，不依赖任何颜色信息；
 *      反射屏在强光下对比度最好，弱光下偏灰，因此正文一律纯黑。
 *   2. 大面积留白 + 细边框分区，避免用色块填满 —— 反射屏上大面积黑块
 *      看起来非常"重"，整片翻转也很显眼。
 *   3. 时间用 56px 做视觉锚点，其余信息按字号分档递减，形成清晰层级。
 *
 * 版式（横屏 400 × 300，外边距 8px）：
 *
 *     8                                                       392
 *     +--------------------------------------------------------+
 *     | 通知栏 384 x 24（贯穿整个屏幕）                          |
 *     +-------------------+   +--------------------------------+
 *     |  左上 时钟 + 今日天气 |   |  右栏 日程 132 x 256           |
 *     |  244 x 76          |   |  （日历可展开成整月）            |
 *     +-------------------+   |                                |
 *     |  预留区 244 x 176   |   |                                |
 *     |  （左右两栏）        |   |                                |
 *     +-------------------+   +--------------------------------+
 *     8        252  260                                     392
 *
 * 各区域内部布局示意：
 *
 *   左上区 (244x76)
 *     +----------------------------------------+
 *     | 08:42                |    金湾          |  40px 时钟 + 竖向分栏
 *     |                      |  18°/46%          |  18px 温度 + 11px 湿度
 *     |                      |  24~15°           |  11px 当天气温范围
 *     |                      |  晴间多云 风2级   |  12px 天气情况与风力，不显示秒
 *     | -------------------------------------- |  y=108 分隔线
 *     +----------------------------------------+
 *
 *   左下区 (244x100 = 通知栏 24 + 预留区 76)
 *     +----------------------------------------+
 *     | [92%][WiFi][牙] 30.8℃ 43% 剩余287.84度 ● |  24px 通知栏，全部靠左
 *     +----------------------------------------+
 *     | 主机/AI 状态、电脑资源、模型额度          |  76px 上位机状态区
 *     +----------------------------------------+
 *
 *   右栏 (132x284)
 *     +------------------+
 *     | 今日日程      2026/11 |  标题带（16px + 11px）
 *     | 农历九月初七          |  农历副行，靠左
 *     |------------------|
 *     | 一 二 三 四 五 六 日 |  周条（周一起）
 *     | 12 13 14 15[16]17 18|  目标日反色，有课的日子加小黑点
 *     |------------------|
 *     | 重阳节     2天后    |  节日/全天横幅（可选）
 *     | 14:00 . 形势与政策Ⅲ |  时间轴卡片：左列起止时间，
 *     |   |    明德楼B107   |  右侧标题 + 地点
 *     | 15:40 .            |
 *     |------------------|
 *     | KEY 明日 双击刷新   |  提示带
 *     +------------------+
 */

#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 屏幕
 * ========================================================================== */
#define UI_W            400
#define UI_H            300
#define UI_MARGIN       8

/* ==========================================================================
 * 配色
 *
 * 用 8bpp 灰度定义；到屏之前会被移植层的 8x8 Bayer 抖动量化成 1bit，
 * 所以 UI_GRAY(n) 的实际观感是「规则网点」而不是真正的灰。
 *
 * ★ 经验值：小字号（<=12px）配抖动灰会糊掉，一律用纯黑。
 *   灰色只用在 14px 以上的分隔线和较大元素上。
 * ========================================================================== */
#define UI_WHITE        lv_color_hex(0xFFFFFF)
#define UI_BLACK        lv_color_hex(0x000000)

/** n: 0(黑) .. 255(白) */
#define UI_GRAY(n)      lv_color_make((uint8_t)(n), (uint8_t)(n), (uint8_t)(n))

#define UI_GRAY_20      UI_GRAY(51)    /* 极浅：卡片底纹 */
#define UI_GRAY_40      UI_GRAY(102)   /* 浅：次要分隔线 */
#define UI_GRAY_60      UI_GRAY(153)   /* 中：卡片间竖线 */
#define UI_GRAY_80      UI_GRAY(204)   /* 很浅：装饰线 */

/* 语义色：正文保持纯黑以保证反射屏上的可读性 */
#define UI_TEXT         UI_BLACK
#define UI_TEXT_DIM     UI_GRAY(90)    /* 仅用于 >=14px 的次要文字 */
#define UI_TEXT_MUTED   UI_GRAY(140)   /* 仅用于 >=16px 的弱化文字 */
#define UI_LINE         UI_BLACK
#define UI_LINE_SOFT    UI_GRAY_60
#define UI_BG           UI_WHITE
#define UI_INVERT_BG    UI_BLACK
#define UI_INVERT_TEXT  UI_WHITE

/* ==========================================================================
 * 间距 / 圆角 / 线宽
 * ========================================================================== */
#define UI_GAP          4
#define UI_PAD          8
#define UI_RADIUS       6
#define UI_BORDER_W     1
#define UI_LINE_W       1

/* ==========================================================================
 * 字体：cn_12/时钟数字内置，其余字号由 ui_fonts_init() 从 SD 加载。
 * ========================================================================== */
#include "ui_fonts.h"

#define UI_FONT_MICRO   (&lv_font_cn_lunar_9)     /* 月历格 9px 农历/节气/节日微字 */
#define UI_FONT_TINY    ui_font_cn_11             /* 迷你月历数字、时间条 */
#define UI_FONT_SMALL   (&lv_font_cn_12)          /* 标签、正文副行、提示带 */
#define UI_FONT_BODY    ui_font_cn_14             /* 正文、卡片标题 */
#define UI_FONT_MED     ui_font_cn_16             /* 日程标题、媒体歌名 */
#define UI_FONT_LARGE   ui_font_cn_18b            /* 强调数字（温度、余额） */
#define UI_FONT_CLOCK   (&lv_font_cn_digits_46)   /* 加大版 46px 时钟 */

/* ==========================================================================
 * 面板几何（方案 A：精炼双层卡片仪表盘，400 x 300）
 *   顶栏       384 x 24   @(8, 6)    左-中-右三段均衡
 *   左上时钟卡  232 x 92   @(8, 35)   时钟+日期/预警 | 图标+实况天气
 *   左下智能卡  232 x 162  @(8, 132)  上层三日预报/PC监控 + 下层AI额度
 *   右栏日程卡  146 x 259  @(246, 35) 标题+农历节气 + 19px周条 + 3张宽卡
 * ========================================================================== */

#define P_STATUS_X          UI_MARGIN                 /* 8   */
#define P_STATUS_Y          6
#define P_STATUS_W          (UI_W - UI_MARGIN * 2)    /* 384 */
#define P_STATUS_H          24

#define P_CLOCK_X           UI_MARGIN                 /* 8   */
#define P_CLOCK_Y           35
#define P_CLOCK_W           232
#define P_CLOCK_H           92

#define P_RESERVE_X         UI_MARGIN                 /* 8   */
#define P_RESERVE_Y         132
#define P_RESERVE_W         P_CLOCK_W                 /* 232 */
#define P_RESERVE_H         162
#define P_AI_X              UI_MARGIN                 /* 8   */
#define P_AI_Y              132
#define P_AI_W              114                       /* 左卡：AI 额度 + Agent 状态 */
#define P_AI_H              162
#define P_PC_X              (P_AI_X + P_AI_W + UI_GAP) /* 126 */
#define P_PC_Y              132
#define P_PC_W              114                       /* 右卡：PC 资源 / 媒体 / 离线 */
#define P_PC_H              162

#define P_SCHED_X           246
#define P_SCHED_Y           35
#define P_SCHED_W           146
#define P_SCHED_H           259

/* --- 通知栏内部（相对通知栏内框，382 x 22） --- */
#define STAT_ICON_Y         3       /* 16x16 图标垂直居中于 22px 内高 */
#define STAT_TEXT_Y         5       /* 12px 文本 label y（墨迹垂直居中） */
#define STAT_BATT_W         30      /* 电池框宽（右对齐，可容纳 100%） */
#define STAT_BATT_H         14
#define STAT_BATT_Y         4
#define STAT_ICON_GAP       20      /* 相邻图标步进（16px 图标 + 4px 间隙） */
#define STAT_DOT_Y          8
#define STAT_DOT_SIZE       6

/* --- 左上区内部（相对内框 230 x 90）：左侧 46px 时钟+日期/预警 | 右侧实况天气 --- */
#define CLOCK_TIME_X        3       /* 46px 时钟（-2px字距，23:59 宽 132px -> 135 < 136） */
#define CLOCK_TIME_Y        3
#define CLOCK_DATE_X        7       /* 日期+星期副行（12px） */
#define CLOCK_DATE_Y        66
#define CLOCK_DATE_W        124
#define CLOCK_ALERT_X       4       /* 有气象预警时原位变为反色预警胶囊（4..132，距分栏线留 4px） */
#define CLOCK_ALERT_Y       66
#define CLOCK_ALERT_W       128
#define CLOCK_ALERT_H       18

#define CLOCK_SPLIT_X       136     /* 时间区与天气区竖向分栏线 */
#define CLOCK_WX_X          139     /* 天气区起点（139..227 = 88px，方案 B 放大字体版） */
#define CLOCK_WX_W          88
#define CLOCK_WX_ICON_X     140
#define CLOCK_WX_ICON_Y     3       /* 22x22 天气图标 */
#define CLOCK_TEMP_X        164     /* 18px 粗体温度 */
#define CLOCK_TEMP_Y        7
#define CLOCK_CITY_X        139     /* 城市名（14px 优先，超宽降 12px，右对齐） */
#define CLOCK_CITY_Y        10
#define CLOCK_CITY_W        88
#define CLOCK_WX_TXT_Y      28      /* 天气·风力（14px 优先，超宽降 12px/11px） */
#define CLOCK_WX_BAR_Y      47      /* 今日气温刻度条行：12px 最低温 [━━●━━] 最高温 */
#define CLOCK_WX_SUB_Y      67      /* 底行：左 [水滴]14px 湿度% + 右 12px 体感温度 */

/* --- 右栏内部（146 x 259，内框 144 x 257） --- */
#define SCHED_HEAD_H        40
#define SCHED_HEAD_LINE_Y   40

/* 周条：7 列 x 19px = 133px，x=5 起居中于 144px 内宽 */
#define SCHED_STRIP_X       5
#define SCHED_STRIP_CELL_W  19
#define SCHED_STRIP_LETTER_Y 44
#define SCHED_STRIP_BOX_W   17
#define SCHED_STRIP_BOX_H   16
#define SCHED_STRIP_BOX_Y   57
#define SCHED_STRIP_DOT_Y   76
#define SCHED_STRIP_DOT_SZ  2
#define SCHED_STRIP_LINE_Y  82

/* 全天事件横幅（仅存在全天日程时显示，节气倒计时已并入标题副行） */
#define SCHED_LIST_Y        87
#define SCHED_BAN_H         22
#define SCHED_BAN_TITLE_X   12
#define SCHED_BAN_TITLE_Y   5
#define SCHED_BAN_RIGHT_X   134
#define SCHED_BAN_RIGHT_Y   6

/* 日程卡片：138 x 46（左 3px 强调条 + 28px 起止时间列 + 竖线 + 100px 标题/地点） */
#define SCHED_CARD_X        3
#define SCHED_CARD_W        138
#define SCHED_CARD_H        46
#define SCHED_CARD_GAP      6
#define SCHED_CARD_RADIUS   4
#define SCHED_CARD_MAX      3
#define SCHED_CARD_TIME_X   3       /* 相对卡片内框（内宽 136） */
#define SCHED_CARD_TIME_W   28
#define SCHED_CARD_T0_Y     7
#define SCHED_CARD_T1_Y     27
#define SCHED_CARD_SPLIT_X  32      /* 时间列与内容区竖分隔线（相对卡片内框） */
#define SCHED_CARD_TITLE_X  35      /* 相对卡片内框（35..135 = 100px，完整容纳 6~9 字课名） */
#define SCHED_CARD_TITLE_Y  6
#define SCHED_CARD_TITLE_W  100
#define SCHED_CARD_LOC_Y    26
#define SCHED_CARD_LOC_W    100
#define SCHED_CARD_LOC_SPACE 0

#define SCHED_FOOT_H        19      /* 底部提示带 */

/* ==========================================================================
 * 辅助
 * ========================================================================== */

/** @brief 应用屏幕底色（去掉 LVGL 默认样式）。 */
void ui_theme_apply_screen(lv_obj_t *scr);

/** @brief 创建无内边距、无滚动的透明容器（所有子面板的基础）。 */
lv_obj_t *ui_create_panel(lv_obj_t *parent);

/** @brief 给面板套上「白底 + 1px 黑边 + 圆角」的统一外观。 */
void ui_apply_card_style(lv_obj_t *obj);

/** @brief 创建一条水平分隔线。 */
lv_obj_t *ui_create_hline(lv_obj_t *parent, lv_coord_t x, lv_coord_t y, lv_coord_t w,
                          lv_color_t color);

/** @brief 创建一条竖直分隔线。 */
lv_obj_t *ui_create_vline(lv_obj_t *parent, lv_coord_t x, lv_coord_t y, lv_coord_t h,
                          lv_color_t color);

/** @brief 创建文本对象（左对齐，无内边距）。 */
lv_obj_t *ui_create_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                          lv_color_t color);

/** @brief 创建单色图标对象（A8 位图 + recolor 着色）。 */
lv_obj_t *ui_create_icon(lv_obj_t *parent, const void *src, lv_color_t color);

/** @brief 设置图标颜色（换底色时需要）。 */
void ui_set_icon_color(lv_obj_t *icon, lv_color_t color);

static inline void ui_utf8_copy(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (src[i] != '\0') {
        const unsigned char c = (unsigned char)src[i];
        size_t n = 1;
        if ((c & 0xE0) == 0xC0) {
            n = 2;
        } else if ((c & 0xF0) == 0xE0) {
            n = 3;
        } else if ((c & 0xF8) == 0xF0) {
            n = 4;
        }
        if (i + n >= cap) {
            break;
        }
        bool ok = true;
        for (size_t k = 1; k < n; k++) {
            if (((unsigned char)src[i + k] & 0xC0) != 0x80) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            n = 1;
        }
        for (size_t k = 0; k < n; k++) {
            dst[i + k] = src[i + k];
        }
        i += n;
    }
    dst[i] = '\0';
}

#ifdef __cplusplus
}
#endif
