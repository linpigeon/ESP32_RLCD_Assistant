#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
preview_ui.py — 4.2 英寸单色反射屏（RLCD）主界面「版式预览」渲染脚本。

目标屏幕：
    400 x 300（横屏），1 bit / 像素，纯黑白，无背光。

为什么要这个脚本：
    LVGL 的界面代码只能在真机上看到效果，而真机不一定在手边。本脚本用与固件
    **完全相同的坐标数字** + 同族字体，在 PC 上用 Pillow 先把版式画出来，用于：
      1. 写 LVGL 代码之前先确认排版（有没有压字、有没有溢出）；
      2. 当作设计稿给用户 / 自己看。

几何参数的唯一权威来源是 components/ui/ui_theme.h。本文件里每个常量后面的
注释都标了它对应的 ui_theme.h 宏名（例如 `# 对应 ui_theme.h: P_CLOCK_W`），
以及对应哪一段 C 布局代码（例如 view_clock.c 的 create_day_card）。
改固件几何时请同步改这里，否则预览会骗人。

坐标系约定（和 LVGL 的对象树一致）：
    · 三个面板用**屏幕绝对坐标**（P_* 宏）；
    · 面板内部元素用**相对面板左上角的坐标**（CLOCK_*/STATUS_*/SCHED_* 宏，
      因为固件里它们是面板的子对象，lv_obj_set_pos 传的就是相对坐标）。

渲染流程（和真屏幕观感对齐）：
    · 一律先在 8bpp 灰度图（mode "L"）上绘制；
    · 全部画完后统一做 8x8 Bayer 有序抖动降到 1bit；
    · 再转成 RGB 白底黑字输出 PNG。
    这样浅灰会变成点阵，和 RLCD 上"看起来是灰的"完全一致。

★ 可读性铁律（来自 ui_theme.h 的注释，也是 docs/ui_preview.png 的对照结论）：
    11~12px 的小字配抖动灰会糊成一团，所以正文一律纯黑；
    层级差异靠字号（56 / 16 / 14 / 11）体现，而不是靠灰色。
    灰色只留给 >=14px 的分隔线，或者本来就该"很浅"的装饰线。

用法：
    python tools/preview_ui.py                      # 默认 2x 输出 docs/ui_preview.png
    python tools/preview_ui.py --out docs/ui_preview_alert.png --alert
    python tools/preview_ui.py --out docs/ui_preview_tomorrow.png --tomorrow
    python tools/preview_ui.py --contact            # 额外输出 1:1 的 docs/ui_preview_1x.png
    python tools/preview_ui.py --no-dither          # 关闭抖动，纯阈值二值化
    python tools/preview_ui.py --scale 3 --out docs/ui_preview_3x.png
"""

from __future__ import annotations

import argparse
import datetime as _dt
import os
import sys

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:  # pragma: no cover
    sys.exit("需要 Pillow： python -m pip install pillow")

import lunar        # 同目录的农历换算（固件 lunar.c 的 Python 镜像）

# ==========================================================================
# 路径
# ==========================================================================
TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)

# 中文字体：常规用微软雅黑，粗体单独指定 msyhbd.ttc
FONT_REGULAR = r"C:\Windows\Fonts\msyh.ttc"      # 微软雅黑 Regular
FONT_BOLD = r"C:\Windows\Fonts\msyhbd.ttc"       # 微软雅黑 Bold
FONT_FALLBACKS = [
    r"C:\Windows\Fonts\simhei.ttf",              # 黑体
    r"C:\Windows\Fonts\simsun.ttc",              # 宋体
]

# ==========================================================================
# 画布 / 全局
# 对应 ui_theme.h: UI_W / UI_H / UI_MARGIN
# 对应 LVGL: lv_display_set_resolution(disp, UI_W, UI_H)
# ==========================================================================
SCREEN_W, SCREEN_H = 400, 300     # 对应 ui_theme.h: UI_W / UI_H
MARGIN = 8                        # 对应 ui_theme.h: UI_MARGIN

BLACK = 0
WHITE = 255

# 灰色的命名沿用 ui_theme.h 的 UI_GRAY(n) 约定：
# n 是 8bpp 灰度"亮度"（0=黑 .. 255=白），不是黑点密度。
# 真机上这些灰会被移植层用同一套 8x8 Bayer 抖动量化成 1bit，所以这里也走同一条路径。
GRAY_60 = 153                     # 对应 ui_theme.h: UI_GRAY_60  == UI_LINE_SOFT
GRAY_80 = 204                     # 对应 ui_theme.h: UI_GRAY_80（很浅的装饰线）
UI_LINE_SOFT = GRAY_60            # 对应 ui_theme.h: UI_LINE_SOFT（单元格竖线、时钟区分隔线）
UI_GRAY_80 = GRAY_80              # 对应 ui_theme.h: UI_GRAY_80（提示带上方的浅横线）

RADIUS = 6                        # 面板圆角，对应 ui_theme.h: UI_RADIUS 的量级
CARD_RADIUS = 4                   # 日程卡片 / 节日横幅圆角，对应 SCHED_CARD_RADIUS
CELL_RADIUS = 3                   # 周条日期框圆角，对应 view_schedule.c 的 radius 3

# ==========================================================================
# 面板几何（屏幕绝对坐标）
# 对应 ui_theme.h: P_CLOCK_* / P_STATUS_* / P_SCHED_*
# ==========================================================================

# --- 左上：时钟 + 三日天气 -------------------------------------------------
P_CLOCK_X, P_CLOCK_Y = 8, 36      # 通知栏占了最上面 24px，时钟栏从 36 开始
P_CLOCK_W, P_CLOCK_H = 244, 76    # 对应 ui_theme.h: P_CLOCK_W / P_CLOCK_H

# --- 左下：状态栏 ----------------------------------------------------------
# 右栏列表的滚动偏移（--scroll N，仅预览用）
PREVIEW_SCROLL = 0

P_STATUS_X, P_STATUS_Y = 8, 8        # 通知栏在整块最上方
P_STATUS_W, P_STATUS_H = 384, 24      # 贯穿整屏（400-2*8）

# --- 右：日程 --------------------------------------------------------------
P_SCHED_X, P_SCHED_Y = 260, 36        # 通知栏下面（对应 ui_theme.h）
P_SCHED_W, P_SCHED_H = 132, 256       # 300-36-8

# ==========================================================================
# 左上区内部（相对面板左上角）
# 对应 ui_theme.h: CLOCK_*，绘制在 view_clock.c
# ==========================================================================
CLOCK_TIME_X, CLOCK_TIME_Y = 10, 12       # 对应 ui_theme.h: CLOCK_TIME_X / CLOCK_TIME_Y
CLOCK_TIME_FONT_SIZE = 40                 # 对应 ui_theme.h: UI_FONT_CLOCK（40px 粗体）
CLOCK_TIME_BOLD = True
CLOCK_TIME_TEXT = "08:42"
CLOCK_SPLIT_X = 140                       # 时间区与天气区竖向分栏线

CLOCK_SEP_Y = 108                         # 对应 ui_theme.h: CLOCK_SEP_Y
CLOCK_SEP_X0, CLOCK_SEP_X1 = 10, 234      # 对应 view_clock.c: ui_create_hline(parent, 10, CLOCK_SEP_Y, P_CLOCK_W - 20, UI_LINE_SOFT)

# 当前天气：图标 + 温度，钉在时钟右侧的空白处，整列右对齐到面板内边界 CLOCK_SEP_X1
# 对应 view_clock.c: lv_obj_set_pos(img_now, 168, 14) / lv_obj_set_pos(lbl_now, 194, 16)
# 水平余量核算（面板内可用到 x=234）：
#   56px 的 "08:42" 实测约 145px，从 x=10 起 → 右缘约 155
#   图标左缘 168（留 13px 间隙），宽 22 → 到 190
#   温度 18px 的 "18°" 约 29px，从 194 起 → 右缘约 223
# 注：固件里温度超过 40px 时会自动降到 14px（见 view_clock.c 的 text_width_px）。
# 右上角三行：城市 / 温度 / 天气（从上到下，右对齐到 234）
# 对应 ui_theme.h: CLOCK_CITY_* / CLOCK_TEMP_Y / CLOCK_WX_Y
CITY_X, CITY_W = 146, 88                  # 对应 CLOCK_CITY_X / CLOCK_CITY_W
CITY_Y = 8                                # 城市 14px 墨迹 8..20
CITY_FONT_SIZE = 14                       # 对应 UI_FONT_BODY
CITY_TEXT = "金湾"
WEATHER_TEMP_X_RIGHT = 234                # 温度右对齐到面板内边界
WEATHER_TEMP_Y = 24                       # 温度墨迹 24..39（18px 数字偏移 +5）
WEATHER_TEMP_FONT_SIZE = 18               # 对应 ui_theme.h: UI_FONT_LARGE
WEATHER_TEMP_TEXT = "18°"
WEATHER_HUM_TEXT = "/46%"
WEATHER_HUM_Y = 27                        # "/湿度" 14px，紧跟温度右侧
WEATHER_HUM_FONT_SIZE = 14
WEATHER_RANGE_Y = 42                      # 当天气温范围，14px
WEATHER_RANGE_FONT_SIZE = 14
WEATHER_RANGE_TEXT = "24~15°"
WEATHER_TXT_Y = 56                        # 天气 14px 墨迹 56..68
WEATHER_TXT_FONT_SIZE = 14                # 对应 UI_FONT_BODY
WEATHER_TXT_TEXT = "晴间多云 风3级"

# 温湿度行（时钟栏底部，对应 ui_theme.h 的 CLOCK_INDOOR_*）
INDOOR_TEXT = "30.8℃ 43%"

# 电费（MQTT 订阅）：当前天气下方、日期行上方的空白
# 对应 ui_theme.h: CLOCK_ELEC_*，绘制在 view_clock.c 的 create/update_elec()
# 电费：原日期行最左侧，与天气摘要左缘一致
CLOCK_ELEC_X = 11
CLOCK_ELEC_Y = 73                         # 原日期行；底部不压 y=93 的预警
CLOCK_ELEC_BADGE_H = 17                   # cn_11 行高 15px，上下各留 1px
CLOCK_ELEC_FONT_SIZE = 11                 # 对应 ui_theme.h: UI_FONT_TINY
# 示例数据：(整行文本, 是否告警)；--elec-low 时用第二组
ELEC_NORMAL = ("剩余287.84度", False)
ELEC_LOW = ("不足18.40度", True)

# ==========================================================================
# 左下：通知栏（24px）+ 预留区（76px）
# 对应 ui_theme.h: STAT_* / P_STATUS_* / P_RESERVE_*，绘制在 view_status.c
# ==========================================================================
# P_STATUS_X/Y/W/H 在上面"面板几何"段里已经定义（通知栏在整块最上方 y=8），
# 这里不要再重定义，否则会把那边覆盖掉。
P_RESERVE_W = 244                         # 左栏宽（P_CLOCK_W），不是 384
P_RESERVE_Y = 116                         # 预留区：原时钟空余空间并入
P_RESERVE_H = 176
P_RESERVE_SPLIT_X = 122                   # 预留区左右分栏（相对面板 x）

STAT_ICON_Y = 4                           # 16x16 图标
STAT_ICON_SIZE = 16
STAT_TEXT_Y = 6                           # 11px 文本（墨迹 8..18）
STAT_TEXT_FONT_SIZE = 11                  # 对应 UI_FONT_TINY
STAT_BAT_X = 10
STAT_BATT_W, STAT_BATT_H = 28, 16
STAT_ICON_GAP = 28
STAT_DOT_Y, STAT_DOT_SIZE = 9, 6

# 示例内容
STAT_PCT_TEXT = "92%"
STAT_WIFI_ON = True                       # 已连接才画
STAT_BT_ON = True                         # 广播中才画
STAT_SVC_BAD = None                       # None = 三个服务都正常；"天气"/"MQTT"/"NTP" = 那个没就绪
STAT_ICON_WIFI = "W"
STAT_ICON_BT = "牙"

# 预留区提示文字
RESERVE_TEXT = "预留区"

# ==========================================================================
# 右栏内部（相对面板左上角）
# 对应 ui_theme.h: SCHED_*，绘制在 view_schedule.c
# ==========================================================================

# --- 标题带 ---------------------------------------------------------------
# 两行：16px「今日日程」+ 右侧 11px 日期；第二行 11px「周六 · 农历九月初八」
# 对应 view_schedule.c: s_v.lbl_head / lbl_date / lbl_sub
SCHED_HEAD_H = 34                         # 对应 ui_theme.h: SCHED_HEAD_H
SCHED_HEAD_X, SCHED_HEAD_Y = 6, 2
SCHED_HEAD_FONT_SIZE = 16                 # 对应 ui_theme.h: UI_FONT_MED
SCHED_HEAD_TODAY = "今日日程"
SCHED_HEAD_TOMORROW = "明日日程"

SCHED_DATE_FONT_SIZE = 11                 # 对应 ui_theme.h: UI_FONT_TINY
SCHED_DATE_Y = 5
SCHED_DATE_RIGHT = P_SCHED_W - 6          # 126，右对齐

# 副行：星期 · 农历（或节日）
SCHED_SUB_X, SCHED_SUB_Y = 6, 20
SCHED_SUB_FONT_SIZE = 11
SCHED_SUB_RIGHT = P_SCHED_W - 6           # 120 可用宽

# 标题带下的黑色横线：ui_create_hline(parent, 4, SCHED_HEAD_LINE_Y, P_SCHED_W - 8, UI_LINE)
SCHED_HEAD_LINE_Y = 33
SCHED_HEAD_LINE_X0, SCHED_HEAD_LINE_X1 = 4, 4 + (P_SCHED_W - 8)   # 4 .. 128

# --- 气象预警（左上区）：日期行下面、分隔线上面的 12px 一行 ---------------
# 对应 ui_theme.h: CLOCK_ALERT_*，绘制在 view_clock.c 的 update_alert()
CLOCK_ALERT_X = 11
CLOCK_ALERT_Y = 93                       # 文本墨迹顶端
CLOCK_ALERT_W = 223                      # 11..234
CLOCK_ALERT_BAR_X = 6                    # 左侧 2px 实心竖条
CLOCK_ALERT_BAR_W = 2
CLOCK_ALERT_BAR_H = 11
CLOCK_ALERT_FONT_SIZE = 12               # 对应 ui_theme.h: UI_FONT_SMALL
ALERT_TEXT = "珠海市气象台发布大风蓝色预警信号"

# --- 周条（7 列，周一起，与手机日历一致）-----------------------------------
SCHED_STRIP_X = 3                        # 对应 ui_theme.h: SCHED_STRIP_X
SCHED_STRIP_CELL_W = 18                  # 3 + 7*18 = 129，正好落进边框内
SCHED_STRIP_WEEK_BASELINE = 46           # 星期字的基线（相对面板），墨迹约 36..46
SCHED_STRIP_WEEK_FONT_SIZE = 11
SCHED_STRIP_BOX_W = 17                   # 日期数字的黑底框（目标日）
SCHED_STRIP_BOX_H = 15
SCHED_STRIP_BOX_Y = 48
SCHED_STRIP_NUM_Y = 50                   # 日期数字字形顶端（14px），在 15px 黑框里居中
SCHED_STRIP_NUM_FONT_SIZE = 14
SCHED_STRIP_DOT_Y = 64                   # 有日程的小圆点
SCHED_STRIP_DOT_SIZE = 2
SCHED_STRIP_LINE_Y = 68                  # 周条下浅线（UI_GRAY_80）

# --- 节日 / 全天横幅 -------------------------------------------------------
# 对应 view_schedule.c: 只有一行的圆角卡，左侧 12px 节日名、右侧 11px 倒计时
SCHED_BAN_X = 4
SCHED_BAN_W = P_SCHED_W - 8              # 124
SCHED_BAN_H = 24
SCHED_BAN_TITLE_X = 12
SCHED_BAN_TITLE_Y = 6                    # 相对横幅顶部
SCHED_BAN_TITLE_FONT_SIZE = 12
SCHED_BAN_RIGHT_X = P_SCHED_W - 12       # 120，右对齐
SCHED_BAN_RIGHT_Y = 7
SCHED_BAN_RIGHT_FONT_SIZE = 11

# --- 日程卡片 -------------------------------------------------------------
# 对应 view_schedule.c 的 create_event_card()：
#   左列是「开始时间 / 竖线 + 圆点 / 结束时间」的时间轴，右侧是标题 + 地点。
SCHED_LIST_Y = 72                        # 列表起点（无横幅时）
SCHED_CARD_X = 4
SCHED_CARD_W = P_SCHED_W - 8             # 124
SCHED_CARD_H = 44
SCHED_CARD_GAP = 4
SCHED_CARD_MAX = 4                       # 界面最多摆 4 张卡（数据上限 8 条/天）

SCHED_RAIL_CX = 19                       # 时间列中线（相对面板左边缘）
SCHED_TIME_FONT_SIZE = 11
SCHED_TIME_DY0 = 5                       # 开始时间：相对卡片顶
SCHED_TIME_DY1 = 26                      # 结束时间
SCHED_RAIL_Y0 = 16                       # 竖线（相对卡片顶）
SCHED_RAIL_Y1 = 25
SCHED_DOT_SIZE = 3                       # 竖线两端的圆点
SCHED_DOT_Y0 = 15
SCHED_DOT_Y1 = 24
SCHED_CARD_RADIUS = 4

SCHED_TITLE_X = 35                       # 相对面板
SCHED_TITLE_Y = 5                        # 相对卡片顶
SCHED_TITLE_FONT_SIZE = 14               # 对应 ui_theme.h: UI_FONT_BODY
SCHED_TITLE_W = 91                       # 35..126 = 91px，6 个汉字（84px）放得下
SCHED_LOC_X = 35
SCHED_LOC_Y = 27
SCHED_LOC_FONT_SIZE = 12
SCHED_LOC_W = 91
SCHED_LOC_SPACE = 0                  # 12px 已有自然字缝，不再加字距

# --- 底部提示带 -----------------------------------------------------------
SCHED_FOOT_H = 18                        # 对应 ui_theme.h: SCHED_FOOT_H
SCHED_FOOT_LINE_Y = P_SCHED_H - SCHED_FOOT_H - 1         # 265
SCHED_FOOT_LINE_X0, SCHED_FOOT_LINE_X1 = 4, 4 + (P_SCHED_W - 8)   # 4 .. 128
SCHED_FOOT_TEXT_Y = P_SCHED_H - SCHED_FOOT_H + 3         # 269
SCHED_FOOT_FONT_SIZE = 11
SCHED_HINT_TODAY = "KEY +1 · BOOT -1"
SCHED_HINT_TOMORROW = "KEY +1 · BOOT -1"

# 右栏内部的可用横向范围（用于越界自查）
SCHED_INNER_X0 = P_SCHED_X + 1                           # 261
SCHED_INNER_X1 = P_SCHED_X + P_SCHED_W - 1               # 391

# ==========================================================================
# 示例日程（来自真实课表 2026-10 那一周，和手机截图里的两节课一致）
# key 是 ISO 日期，值为 (开始, 结束, 标题, 地点)
# ==========================================================================
SAMPLE_EVENTS = {
    "2026-10-12": [
        ("08:00", "09:40", "中国近现代史纲要", "明德楼阶梯B107"),
        ("10:10", "11:50", "复变函数与积分变换", "博文楼阶梯D409"),
        ("16:00", "17:40", "概率论与数理统计B", "博文楼阶梯E203"),
        ("19:00", "20:40", "模拟电子技术", "六教M305"),
    ],
    "2026-10-13": [
        ("08:00", "09:40", "信号与系统", "六教M211"),
        ("10:10", "11:50", "大学英语BⅢ", "明德楼小教A313"),
        ("14:00", "15:40", "大学物理BⅡ", "博文楼阶梯E203"),
    ],
    "2026-10-14": [
        ("08:00", "09:40", "复变函数与积分变换", "博文楼阶梯D409"),
        ("10:10", "11:50", "匹克球", "田径场旁排球"),
    ],
    "2026-10-15": [
        ("08:00", "09:40", "信号与系统", "六教M206"),
        ("10:10", "11:50", "大学物理BⅡ", "博文楼阶梯E203"),
    ],
    "2026-10-16": [
        ("14:00", "15:40", "形势与政策Ⅲ", "明德楼阶梯B107"),
        ("16:00", "17:40", "模拟电子技术", "六教M210"),
    ],
    "2026-10-19": [
        ("08:00", "09:40", "中国近现代史纲要", "明德楼阶梯B107"),
        ("10:10", "11:50", "复变函数与积分变换", "博文楼阶梯D409"),
        ("16:00", "17:40", "概率论与数理统计B", "博文楼阶梯E203"),
        ("19:00", "20:40", "模拟电子技术", "六教M305"),
    ],
}

WEEK_LETTERS = "一二三四五六日"          # 周一起，和手机日历的排列一致


def schedule_metrics(alert: bool, n_events: int, banner: bool):
    """右栏纵向排版：返回 (shift, line_y, ban_y, card_ys)，y 都是相对面板。

    对应 view_schedule.c 的 layout_view()：只有横幅会占一档高度，
    横幅占 24px + 4px 间距，卡片按 38+4 的节距往下排。
    """
    shift = 0
    line_y = SCHED_STRIP_LINE_Y + shift
    ban_y = SCHED_LIST_Y + shift
    list_y = ban_y + (SCHED_BAN_H + SCHED_CARD_GAP if banner else 0)
    cards = [list_y + i * (SCHED_CARD_H + SCHED_CARD_GAP) for i in range(n_events)]
    return shift, line_y, ban_y, cards


# ==========================================================================
# Bayer 8x8 有序抖动矩阵（值 0..63）
# 经典递归构造：M(2n) = [[4M, 4M+2], [4M+3, 4M+1]]
# ==========================================================================
_BAYER_2 = ((0, 2), (3, 1))


def _build_bayer(order: int = 8):
    """递归展开出 order x order 的 Bayer 矩阵，幅度 0 .. order*order-1。"""
    m = _BAYER_2
    n = 2
    while n < order:
        size = n * 2
        new = [[0] * size for _ in range(size)]
        for r in range(n):
            for c in range(n):
                v = m[r][c] * 4
                new[r][c] = v
                new[r][c + n] = v + 2
                new[r + n][c] = v + 3
                new[r + n][c + n] = v + 1
        m = new
        n = size
    return m


BAYER8 = _build_bayer(8)          # 64 级阈值矩阵
BAYER_N = 8


# ==========================================================================
# 字体
# ==========================================================================
_font_cache: dict = {}
_font_files: dict = {}


def _resolve_font_file(bold: bool = False) -> str | None:
    """挑一个可用的中文字体文件：粗体走 msyhbd.ttc，常规走 msyh.ttc。"""
    key = bool(bold)
    if key in _font_files:
        return _font_files[key] or None
    candidates = [FONT_BOLD, FONT_REGULAR] if bold else [FONT_REGULAR, FONT_BOLD]
    candidates = candidates + FONT_FALLBACKS
    picked = ""
    for path in candidates:
        if os.path.exists(path):
            picked = path
            break
    _font_files[key] = picked
    return picked or None


def font(size: int, bold: bool = False):
    """取一个指定字号（近似）的字体对象，结果缓存。

    对应真机：ui_theme.h 的 UI_FONT_* 宏，由 tools/build_fonts.py 生成的
    lv_font_cn_* 位图字体；这里用同族矢量字体近似其墨迹宽度。
    """
    key = (size, bool(bold))
    if key in _font_cache:
        return _font_cache[key]

    obj = None
    for bold_try in ((True, False) if bold else (False, True)):
        path = _resolve_font_file(bold_try)
        if not path:
            continue
        try:
            obj = ImageFont.truetype(path, size, index=0)
            break
        except Exception:
            obj = None
    if obj is None:
        try:
            obj = ImageFont.load_default(size=size)
        except TypeError:            # 老版本 Pillow 的 load_default 不收 size
            obj = ImageFont.load_default()
    _font_cache[key] = obj
    return obj


# ==========================================================================
# 绘制小工具
# ==========================================================================
# ★ 文字单独画在一层，最后按 50% 阈值抠成纯黑白再贴回去。
#   原因：Pillow 用矢量字体渲染会做抗锯齿，11px 汉字边缘全是灰边，
#   再走 8x8 Bayer 抖动就变成"麻点"，和真机上的 1bpp 点阵字体完全不同 ——
#   周条那种 11px 小字会糊成一团，看起来像排版出了问题。
#   真机字体本来就是二值的（tools/build_fonts.py 用 1bpp），所以这里也按二值贴。
_TEXT_IMG: "Image.Image | None" = None
_TEXT_DRAW: "ImageDraw.ImageDraw | None" = None


def text_begin(size: tuple) -> None:
    """开始一张新的文字层（在 render() 里、画任何文字之前调用）。

    底色用 128（既不是黑也不是白），这样黑字（0）与反白字（255）各自
    能被阈值分离出来，而没画字的地方两张蒙版都不命中。
    """
    global _TEXT_IMG, _TEXT_DRAW
    _TEXT_IMG = Image.new("L", size, 128)
    _TEXT_DRAW = ImageDraw.Draw(_TEXT_IMG)


def text_commit(img: Image.Image) -> None:
    """把文字层抠成纯黑白贴回画布（黑字 / 反白字各一张蒙版）。"""
    if _TEXT_IMG is None:
        return
    black_mask = _TEXT_IMG.point(lambda v: 255 if v <= 96 else 0)
    white_mask = _TEXT_IMG.point(lambda v: 255 if v >= 160 else 0)
    img.paste(0, (0, 0), black_mask)
    img.paste(255, (0, 0), white_mask)


def text_w(draw: ImageDraw.ImageDraw, s: str, f) -> float:
    """文本渲染宽度。"""
    return draw.textlength(s, font=f)


def text_top(draw: ImageDraw.ImageDraw, s: str, f) -> float:
    """让字形视觉顶端落在给定 y 时，draw.text 该传的 y 偏移。"""
    try:
        return -draw.textbbox((0, 0), s, font=f)[1]
    except Exception:                # pragma: no cover
        return 0.0


def draw_text(draw, x: float, y: float, s: str, f, fill=BLACK):
    """在 (x, y) 以"左上角"为锚点绘制文本（y 是字形顶端，不是基线）。"""
    target = _TEXT_DRAW if _TEXT_DRAW is not None else draw
    target.text((x, y + text_top(draw, s, f)), s, font=f, fill=fill)


def draw_text_center(draw, cx: float, y: float, s: str, f, fill=BLACK):
    """以 cx 为水平中心、y 为字形顶端绘制文本。"""
    draw_text(draw, cx - text_w(draw, s, f) / 2.0, y, s, f, fill)


def draw_text_baseline(draw, cx: float, baseline_y: float, s: str, f, fill=BLACK):
    """以 cx 为水平中心、baseline_y 为基线绘制文本。

    为什么需要它：`draw_text` 是按"字形墨迹顶端"对齐的，遇到「一 / 二 / 三」
    这种墨迹只占字身一部分的字，整行会高低不齐（真机上 LVGL 按 line box 摆，
    不会有这个问题，但预览是对齐墨迹的）。周条的星期字正是这种行，所以单独
    走基线对齐。
    """
    w = text_w(draw, s, f)
    target = _TEXT_DRAW if _TEXT_DRAW is not None else draw
    try:
        target.text((cx - w / 2.0, baseline_y), s, font=f, fill=fill, anchor="ms")
    except ValueError:            # 位图兜底字体不支持 anchor
        draw_text(draw, cx - w / 2.0, baseline_y - f.getmetrics()[0], s, f, fill)


def draw_text_right(draw, xr: float, y: float, s: str, f, fill=BLACK):
    """以 xr 为右边界绘制文本。"""
    draw_text(draw, xr - text_w(draw, s, f), y, s, f, fill)


def text_w_spaced(draw, s: str, f, spacing: float) -> float:
    """带字距的文本宽度（等价于 LVGL 的 letter_space）。"""
    return sum(draw.textlength(c, font=f) for c in s) + spacing * max(0, len(s) - 1)


def draw_text_spaced(draw, x: float, y: float, s: str, f, spacing: float = 1.0,
                     max_w=None, fill=BLACK):
    """带字距地画一行文本：y 仍是"墨迹顶端"，但整行共用一条基线。

    为什么不能逐字调 draw_text：那是对齐每个字的墨迹顶端，遇到 "B107" 这种
    比汉字矮的数字就会上下跳。这里用 PIL 的 baseline 锚点，等价于 LVGL 按
    行盒排字 + letter_space。
    """
    if max_w is not None and text_w_spaced(draw, s, f, spacing) > max_w:
        ell = "…"
        body = s
        while body and text_w_spaced(draw, body + ell, f, spacing) > max_w:
            body = body[:-1]
        s = body + ell

    ascent = f.getmetrics()[0]
    bbox1 = draw.textbbox((0, 0), s, font=f)[1]
    baseline = y - bbox1 + ascent
    # ★ 走文字层（与 draw_text 一致）：否则这里的抗锯齿文字不会被二值化，
    #   最后过 Bayer 抖动就变成麻点（第一版就是这么糊掉的）。
    target = _TEXT_DRAW if _TEXT_DRAW is not None else draw
    for ch in s:
        target.text((x, baseline), ch, font=f, fill=fill, anchor="ls")
        x += draw.textlength(ch, font=f) + spacing


def ellipsize(draw, s: str, f, max_w: float) -> str:
    """把文本截断到 max_w 以内，结尾补 '…'。

    对应 LVGL: lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT) —— 真机上超出
    标签宽度的标题会变成 "项目评审…"。这里手工做同样的事，避免预览里标题
    直接画出面板边框（LVGL 的 label 是允许"溢出可见"的，这里必须显式截断）。
    """
    if text_w(draw, s, f) <= max_w:
        return s
    ell = "…"
    if text_w(draw, ell, f) > max_w:
        return ""
    body = s
    while body and text_w(draw, body + ell, f) > max_w:
        body = body[:-1]
    return body + ell


def rect_outline(draw, x0, y0, x1, y1, color=BLACK, width=1, radius=RADIUS):
    """1px 圆角矩形边框。

    对应 LVGL: lv_obj_set_style_border_width(obj, 1, 0);
               lv_obj_set_style_border_color(obj, lv_color_black(), 0);
               lv_obj_set_style_radius(obj, 6, 0);
    这里手动画，是为了避开 Pillow 的 round_rectangle 在 width=1 时描边偏虚的问题。
    """
    x0, y0, x1, y1 = int(round(x0)), int(round(y0)), int(round(x1)), int(round(y1))
    r = max(0, min(int(radius), (x1 - x0) // 2, (y1 - y0) // 2))
    d = draw
    # 四条直边
    d.line((x0 + r, y0, x1 - r, y0), fill=color, width=width)
    d.line((x0 + r, y1, x1 - r, y1), fill=color, width=width)
    d.line((x0, y0 + r, x0, y1 - r), fill=color, width=width)
    d.line((x1, y0 + r, x1, y1 - r), fill=color, width=width)
    # 四个圆角（arc 的角度端点正好落在直边端点上）
    d.arc((x0, y0, x0 + 2 * r, y0 + 2 * r), 180, 270, fill=color, width=width)
    d.arc((x1 - 2 * r, y0, x1, y0 + 2 * r), 270, 360, fill=color, width=width)
    d.arc((x0, y1 - 2 * r, x0 + 2 * r, y1), 90, 180, fill=color, width=width)
    d.arc((x1 - 2 * r, y1 - 2 * r, x1, y1), 0, 90, fill=color, width=width)


def hline(draw, y, x0, x1, color=BLACK, width=1):
    """水平线。对应 LVGL: lv_obj_set_pos(line, x, y); lv_obj_set_size(line, w, 1)"""
    draw.line((x0, y, x1, y), fill=color, width=width)


def vline(draw, x, y0, y1, color=BLACK, width=1):
    """竖直线。"""
    draw.line((x, y0, x, y1), fill=color, width=width)


def draw_weather_glyph(draw, box, kind: str, color=BLACK):
    """22x22 天气图标占位：简笔太阳 / 云 / 雨。

    真机上这里是 lv_image（icons.c 里的 A8 位图），本脚本只把"占位面积"画出来。
    """
    bx, by, bw, bh = box
    cx, cy = bx + bw / 2.0, by + bh / 2.0
    r = max(2, int(round(bw * 0.26)))

    if kind == "sun":
        draw.ellipse((round(cx - r), round(cy - r), round(cx + r), round(cy + r)),
                     outline=color, width=1)
        ray0, ray1 = r + 2, max(r + 2, int(round(bw * 0.48)))
        for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (1, -1), (-1, 1), (-1, -1)):
            draw.line((round(cx + dx * ray0), round(cy + dy * ray0),
                       round(cx + dx * ray1), round(cy + dy * ray1)), fill=color, width=1)
    elif kind == "cloud":
        w2 = bw * 0.44
        h2 = bh * 0.20
        cy2 = cy + bh * 0.10
        # 三个交叠的圆弧凑出云朵轮廓
        draw.arc((round(cx - w2), round(cy2 - h2 * 2), round(cx + w2), round(cy2 + h2 * 2)),
                 180, 360, fill=color, width=1)
        draw.arc((round(cx - w2 * 0.9), round(cy2 - h2 * 2.6),
                  round(cx + w2 * 0.5), round(cy2 + h2 * 0.6)), 180, 360, fill=color, width=1)
        draw.line((round(cx - w2), round(cy2), round(cx + w2), round(cy2)), fill=color, width=1)
    elif kind == "rain":
        draw_weather_glyph(draw, (bx, by - bh * 0.12, bw, bh * 0.8), "cloud", color)
        y0 = round(by + bh * 0.72)
        for k in range(3):
            x = round(bx + bw * (0.30 + 0.20 * k))
            draw.line((x, y0, x - 1, y0 + max(2, round(bh * 0.16))), fill=color, width=1)
    else:  # "partly"：小太阳 + 云
        draw_weather_glyph(draw, (bx + bw * 0.35, by, bw * 0.65, bh * 0.65), "sun", color)
        draw_weather_glyph(draw, (bx, by + bh * 0.25, bw * 0.85, bh * 0.75), "cloud", color)


def draw_warning_triangle(draw, box, color=BLACK):
    """16x16 预警图标占位：三角 + 感叹号。"""
    bx, by, bw, bh = box
    draw.polygon([(bx + bw / 2.0, by + 1),
                  (bx + bw - 1, by + bh - 2),
                  (bx + 1, by + bh - 2)], outline=color)
    xm = round(bx + bw / 2.0)
    draw.line((xm, round(by + bh * 0.42), xm, round(by + bh * 0.68)), fill=color, width=1)
    draw.point((xm, round(by + bh * 0.82)), fill=color)


def draw_placeholder_icon(draw, box, glyph: str, f, color=BLACK):
    """16x16 空心方框 + 居中的 1 个汉字，表示"图标位置待替换"。

    对应 LVGL: 这里的方框就是将来 lv_image 的位置和尺寸。
    """
    bx, by, bw, bh = box
    bx, by = int(round(bx)), int(round(by))
    draw.rectangle((bx, by, bx + bw - 1, by + bh - 1), outline=color)
    draw_text_center(draw, bx + bw / 2.0, by + (bh - f.size) / 2.0 - 1, glyph, f, color)


# ==========================================================================
# 左上区：时间 / 天气 / 今日天气摘要
# ==========================================================================
def draw_clock_panel(draw, tomorrow: bool = False, elec_low: bool = False,
                     boot: bool = False, alert: bool = False):
    """左上区：面板边框 → 56px 时钟 → 日期 → 当前天气 → 电费 → 分隔线 → 今日天气摘要。

    对应 LVGL: panel_clock = ui_create_panel(scr) + ui_apply_card_style()，
    坐标基准是面板左上角 (P_CLOCK_X, P_CLOCK_Y) = (8, 36)。
    boot=True 时画开机自检动画的第一段（"88:88" 全字段点亮）。
    """
    px, py = P_CLOCK_X, P_CLOCK_Y

    # --- 面板边框 -------------------------------------------------------
    # 对应 LVGL: lv_obj_set_pos(panel_clock, P_CLOCK_X, P_CLOCK_Y);
    #            lv_obj_set_size(panel_clock, P_CLOCK_W, P_CLOCK_H);
    rect_outline(draw, px, py, px + P_CLOCK_W - 1, py + P_CLOCK_H - 1)

    # --- 大时钟 56px 粗体 -----------------------------------------------
    # 对应 view_clock.c: lv_obj_set_pos(lbl_time, CLOCK_TIME_X, CLOCK_TIME_Y)
    #                    UI_FONT_CLOCK = lv_font_cn_digits_56
    # boot=True 时是开机自检动画的第一段（全字段点亮）
    f_clock = font(CLOCK_TIME_FONT_SIZE, bold=CLOCK_TIME_BOLD)
    clock_text = "88:88" if boot else CLOCK_TIME_TEXT
    draw_text(draw, px + CLOCK_TIME_X, py + CLOCK_TIME_Y, clock_text, f_clock, BLACK)

    # 开机自检期间右上角整块留白：固件的 boot_anim_show_extras() 会把
    # 天气/湿度/温度/电费临时隐藏，避免 175px 宽的 "88:88" 压到右侧内容。
    if not boot:
        # --- 右上角三行：城市 / 温度+湿度 / 天气（整组右对齐到 234）-------
        f_city = font(CITY_FONT_SIZE)
        city = ellipsize(draw, CITY_TEXT, f_city, CITY_W)
        draw_text(draw, px + CITY_X + CITY_W - text_w_spaced(draw, city, f_city, 0),
                  py + CITY_Y, city, f_city, BLACK)

        f_temp = font(WEATHER_TEMP_FONT_SIZE, bold=True)
        f_hum = font(WEATHER_HUM_FONT_SIZE)
        temp_w = text_w_spaced(draw, WEATHER_TEMP_TEXT, f_temp, 0)
        hum_w = text_w_spaced(draw, WEATHER_HUM_TEXT, f_hum, 0)
        group_left = px + WEATHER_TEMP_X_RIGHT - temp_w - hum_w
        draw_text(draw, group_left, py + WEATHER_TEMP_Y,
                  WEATHER_TEMP_TEXT, f_temp, BLACK)
        draw_text(draw, group_left + temp_w, py + WEATHER_HUM_Y,
                  WEATHER_HUM_TEXT, f_hum, BLACK)
        f_range = font(WEATHER_RANGE_FONT_SIZE)
        draw_text_right(draw, px + WEATHER_TEMP_X_RIGHT, py + WEATHER_RANGE_Y,
                        WEATHER_RANGE_TEXT, f_range, BLACK)

        f_wtxt = font(WEATHER_TXT_FONT_SIZE)
        wtxt = ellipsize(draw, WEATHER_TXT_TEXT, f_wtxt, CITY_W)
        draw_text(draw, px + CITY_X + CITY_W - text_w_spaced(draw, wtxt, f_wtxt, 0),
                  py + WEATHER_TXT_Y, wtxt, f_wtxt, BLACK)
        # --- 时间区与天气区约 3:2 分栏 -----------------------------------
        vline(draw, px + CLOCK_SPLIT_X, py + 8, py + 72, UI_LINE_SOFT)

    # --- 气象预警（日期下面那条空隙）------------------------------------
    # 对应 view_clock.c: update_alert()：左侧 2px 竖条 + 11px 正文
    if alert:
        draw.rectangle((px + CLOCK_ALERT_BAR_X, py + CLOCK_ALERT_Y,
                        px + CLOCK_ALERT_BAR_X + CLOCK_ALERT_BAR_W - 1,
                        py + CLOCK_ALERT_Y + CLOCK_ALERT_BAR_H - 1), fill=BLACK)
        f_alert = font(CLOCK_ALERT_FONT_SIZE)
        draw_text(draw, px + CLOCK_ALERT_X, py + CLOCK_ALERT_Y,
                  ellipsize(draw, ALERT_TEXT, f_alert, CLOCK_ALERT_W), f_alert, BLACK)

    # --- 分隔线（UI_LINE_SOFT 灰）---------------------------------------
    # 对应 view_clock.c: ui_create_hline(parent, 10, CLOCK_SEP_Y, P_CLOCK_W - 20, UI_LINE_SOFT)
    hline(draw, py + CLOCK_SEP_Y, px + CLOCK_SEP_X0, px + CLOCK_SEP_X1, UI_LINE_SOFT)

# ==========================================================================
# 左下区：状态
# ==========================================================================
def draw_status_panel(draw):
    """顶部状态栏：电池内百分比 + 左排 Wi-Fi / 蓝牙 / 服务灯。"""
    px, py = P_STATUS_X, P_STATUS_Y
    rect_outline(draw, px, py, px + P_STATUS_W - 1, py + P_STATUS_H - 1)
    f_icon = font(11, bold=True)
    f_text = font(STAT_TEXT_FONT_SIZE)

    bx, by = px + STAT_BAT_X, py + STAT_ICON_Y
    rect_outline(draw, bx, by, bx + STAT_BATT_W - 1, by + STAT_BATT_H - 1)
    draw.rectangle((bx + STAT_BATT_W, by + 5, bx + STAT_BATT_W + 1, by + 10), fill=BLACK)
    draw_text_center(draw, bx + STAT_BATT_W / 2, by + 2, STAT_PCT_TEXT, f_text, BLACK)

    x = bx + STAT_BATT_W + 10
    if STAT_WIFI_ON:
        draw_placeholder_icon(draw, (x, py + STAT_ICON_Y, STAT_ICON_SIZE, STAT_ICON_SIZE),
                              STAT_ICON_WIFI, f_icon, BLACK)
        x += STAT_ICON_GAP
    if STAT_BT_ON:
        draw_placeholder_icon(draw, (x, py + STAT_ICON_Y, STAT_ICON_SIZE, STAT_ICON_SIZE),
                              STAT_ICON_BT, f_icon, BLACK)
        x += STAT_ICON_GAP

    draw_text(draw, px + x, py + STAT_TEXT_Y, INDOOR_TEXT, f_text, BLACK)
    x += int(draw.textlength(INDOOR_TEXT, font=f_text)) + 12
    elec_text, elec_low_state = ELEC_NORMAL
    ew = int(draw.textlength(elec_text, font=f_text))
    draw_text(draw, px + x + 3, py + STAT_TEXT_Y, elec_text, f_text, BLACK)
    x += ew + 16

    dx, dy = px + x + 2, py + STAT_DOT_Y
    if STAT_SVC_BAD is None:
        draw.ellipse((dx, dy, dx + STAT_DOT_SIZE - 1, dy + STAT_DOT_SIZE - 1), fill=BLACK)
    else:
        draw.ellipse((dx, dy, dx + STAT_DOT_SIZE - 1, dy + STAT_DOT_SIZE - 1),
                     outline=BLACK, width=1)
        draw_text(draw, px + x + 12, py + STAT_TEXT_Y,
                  f"{STAT_SVC_BAD}未就绪", f_text, BLACK)


def draw_reserve_panel(draw):
    """扩大后的预留区：左栏 Kimi、右栏 DeepSeek，中间竖线分隔。"""
    px, py = P_STATUS_X, P_RESERVE_Y
    rect_outline(draw, px, py, px + P_RESERVE_W - 1, py + P_RESERVE_H - 1)
    vline(draw, px + P_RESERVE_SPLIT_X, py + 8, py + P_RESERVE_H - 8, UI_LINE_SOFT)
    f = font(11)

    def qbar(x, y, w, pct):
        rect_outline(draw, x, y, x + w - 1, y + 9)
        fw = int(round((w - 2) * pct / 100.0))
        if fw:
            draw.rectangle((x + 1, y + 1, x + fw, y + 8), fill=BLACK)

    draw_text(draw, px + 8, py + 12, "M 11.8%", f, BLACK)
    qbar(px + 64, py + 14, 54, 11.8)
    draw_text(draw, px + 8, py + 28, "R 6d11h", f, BLACK)
    draw_text(draw, px + 8, py + 48, "5H 65.1%", f, BLACK)
    qbar(px + 64, py + 50, 54, 65.1)
    draw_text(draw, px + 8, py + 64, "R 02:33:12", f, BLACK)
    draw_text(draw, px + 132, py + 12, "D 17.4%", f, BLACK)
    qbar(px + 188, py + 14, 46, 17.4)
    draw_text(draw, px + 132, py + 28, "2CNY", f, BLACK)


# ==========================================================================
# 右栏：日程
# ==========================================================================
# 整月日历（展开态）：6 周 x 7 天，对应 view_schedule.c 的 MON_*
MON_COLS, MON_ROWS = 7, 6
MON_CELL_W, MON_CELL_H = 18, 32
MON_X0, MON_Y0 = 4, 38
MON_NUM_FONT_SIZE = 12                    # 对应 ui_theme.h: UI_FONT_SMALL
MON_DOT_SIZE = 2
MON_DOT_DY = 22


def _draw_month_grid(draw, today: _dt.date, target: _dt.date):
    """展开态：整月日历铺满整个右栏。

    对应 view_schedule.c 的 create_month_grid() + update 里的整月分支：
      · 只画目标月内的日子，上下补位留空
      · 目标日黑底白字；有日程的日子下面一个 2x2 点
    """
    px, py = P_SCHED_X, P_SCHED_Y
    f_num = font(MON_NUM_FONT_SIZE)

    first = target.replace(day=1)
    wd1 = first.weekday()                 # 0=周一
    for i in range(MON_COLS * MON_ROWS):
        day = first + _dt.timedelta(days=i - wd1)
        cx = px + MON_X0 + (i % MON_COLS) * MON_CELL_W + MON_CELL_W / 2.0
        cy = py + MON_Y0 + (i // MON_COLS) * MON_CELL_H

        if day.month != target.month:
            continue                      # 只画本月

        if day == target:
            draw.rectangle((px + MON_X0 + (i % MON_COLS) * MON_CELL_W + 1, cy + 2,
                            px + MON_X0 + (i % MON_COLS) * MON_CELL_W + MON_CELL_W - 2,
                            cy + 19), fill=BLACK)
            color = WHITE
        else:
            color = BLACK

        draw_text_center(draw, cx, cy + 4, str(day.day), f_num, color)

        if SAMPLE_EVENTS.get(day.isoformat()):
            dx = int(cx - MON_DOT_SIZE / 2.0)
            dy = cy + MON_DOT_DY
            draw.rectangle((dx, dy, dx + MON_DOT_SIZE - 1, dy + MON_DOT_SIZE - 1), fill=BLACK)


def _draw_week_strip(draw, today: _dt.date, target: _dt.date, shift: float):
    """周条：周一起 7 列，每列「星期字 / 日期 / 有课的小圆点」。

    对应 view_schedule.c: update_week_strip()
      · 列 = 目标日所在那一周的周一..周日（和手机日历一样是周一起）
      · 目标日：黑底白字（UI_INVERT_BG）
      · 今天但非目标日：1px 方框
      · 当天有日程：数字下面一个 2x2 黑点
    """
    f_week = font(SCHED_STRIP_WEEK_FONT_SIZE)
    f_num = font(SCHED_STRIP_NUM_FONT_SIZE)

    base = P_SCHED_Y + shift
    monday = target - _dt.timedelta(days=target.weekday())

    for i in range(7):
        day = monday + _dt.timedelta(days=i)
        cx = P_SCHED_X + SCHED_STRIP_X + i * SCHED_STRIP_CELL_W + SCHED_STRIP_CELL_W / 2.0

        # 星期字按基线对齐：一二三四五六日的墨迹高度差别很大，按墨迹顶端对会高低不齐
        draw_text_baseline(draw, cx, base + SCHED_STRIP_WEEK_BASELINE,
                           WEEK_LETTERS[i], f_week, BLACK)

        bx0 = int(round(cx - SCHED_STRIP_BOX_W / 2.0))
        by0 = base + SCHED_STRIP_BOX_Y
        bx1, by1 = bx0 + SCHED_STRIP_BOX_W - 1, by0 + SCHED_STRIP_BOX_H - 1

        if day == target:
            draw.rectangle((bx0, by0, bx1, by1), fill=BLACK)
            color = WHITE
        else:
            if day == today:
                rect_outline(draw, bx0, by0, bx1, by1, BLACK, 1, 3)
            color = BLACK

        draw_text_center(draw, cx, base + SCHED_STRIP_NUM_Y, str(day.day), f_num, color)

        if SAMPLE_EVENTS.get(day.isoformat()):
            dx = int(round(cx - SCHED_STRIP_DOT_SIZE / 2.0))
            dy = base + SCHED_STRIP_DOT_Y
            draw.rectangle((dx, dy, dx + SCHED_STRIP_DOT_SIZE - 1,
                            dy + SCHED_STRIP_DOT_SIZE - 1), fill=BLACK)


def _banner_for(day: _dt.date):
    """横幅内容：当天节日 → 未来 7 天内的下一个节日；没有就返回 None。

    对应 view_schedule.c: make_banner()
      · 当天是节日：右侧写「今天」
      · 未来几天有节日：右侧写「N天后」（和截图里的「重阳节 2天后」一致）
    """
    fest = lunar.festival_of(day)
    if fest:
        return fest, "今天"
    days, name = lunar.next_festival(day, 7)
    if name:
        return name, f"{days}天后"
    return None


def _draw_banner(draw, y0: float, title: str, right: str):
    """节日 / 全天横幅：一行圆角卡，左 12px 名称 + 右 11px 倒计时。

    对应 view_schedule.c: create_banner() / update_banner()
    """
    x0 = P_SCHED_X + SCHED_BAN_X
    y0 = P_SCHED_Y + y0
    rect_outline(draw, x0, y0, x0 + SCHED_BAN_W - 1, y0 + SCHED_BAN_H - 1,
                 BLACK, 1, SCHED_CARD_RADIUS)

    f_title = font(SCHED_BAN_TITLE_FONT_SIZE)
    draw_text(draw, x0 + SCHED_BAN_TITLE_X, y0 + SCHED_BAN_TITLE_Y, title, f_title, BLACK)

    f_right = font(SCHED_BAN_RIGHT_FONT_SIZE)
    draw_text_right(draw, P_SCHED_X + SCHED_BAN_RIGHT_X,
                    y0 + SCHED_BAN_RIGHT_Y, right, f_right, BLACK)


def _draw_event_cards(draw, card_ys, events):
    """日程卡片：左列时间轴（开始 / 竖线 + 圆点 / 结束），右侧标题 + 地点。

    对应 view_schedule.c: create_event_card() / update_event_cards()
      · 卡片：x=4, w=124, h=38, 圆角 4, 1px 黑边
      · 时间：11px，在 34px 宽的时间列里居中（中线 x=21）
      · 竖线：x=21, y=卡片顶+15..+23；两端各一个 3x3 实心点
      · 标题：14px，宽 84（6 个汉字），超出用省略号（LV_LABEL_LONG_DOT）
      · 地点：11px，宽 84
    """
    f_time = font(SCHED_TIME_FONT_SIZE)
    f_title = font(SCHED_TITLE_FONT_SIZE)
    f_loc = font(SCHED_LOC_FONT_SIZE)

    for (start, end, title, loc), cy in zip(events, card_ys):
        y0 = P_SCHED_Y + cy
        x0 = P_SCHED_X + SCHED_CARD_X
        rect_outline(draw, x0, y0, x0 + SCHED_CARD_W - 1, y0 + SCHED_CARD_H - 1,
                     BLACK, 1, SCHED_CARD_RADIUS)

        cx = P_SCHED_X + SCHED_RAIL_CX
        half = SCHED_DOT_SIZE // 2

        for dot_y in (SCHED_DOT_Y0, SCHED_DOT_Y1):
            dy = y0 + dot_y
            draw.rectangle((cx - half, dy, cx + half, dy + SCHED_DOT_SIZE - 1), fill=BLACK)
        vline(draw, cx, y0 + SCHED_RAIL_Y0, y0 + SCHED_RAIL_Y1, BLACK)

        draw_text_center(draw, cx, y0 + SCHED_TIME_DY0, start, f_time, BLACK)
        draw_text_center(draw, cx, y0 + SCHED_TIME_DY1, end, f_time, BLACK)

        draw_text(draw, P_SCHED_X + SCHED_TITLE_X, y0 + SCHED_TITLE_Y,
                  ellipsize(draw, title, f_title, SCHED_TITLE_W), f_title, BLACK)
        # 地点：11px + 1px 字距（不加字距时相邻汉字笔画会粘成一团）
        draw_text_spaced(draw, P_SCHED_X + SCHED_LOC_X, y0 + SCHED_LOC_Y, loc, f_loc,
                         SCHED_LOC_SPACE, SCHED_LOC_W, BLACK)


def _fit_cards(list_y: float) -> int:
    """给定列表起点，算纵向能放下几张卡（对应 view_schedule.c 的同一套算法）。"""
    bottom = P_SCHED_H - SCHED_FOOT_H - 1
    avail = bottom - list_y
    if avail <= 0:
        return 0
    n = (avail + SCHED_CARD_GAP) // (SCHED_CARD_H + SCHED_CARD_GAP)
    return max(0, min(SCHED_CARD_MAX, n))


def draw_schedule_panel(draw, today: _dt.date, tomorrow: bool = False, alert: bool = False,
                       calendar: bool = False):
    """右栏：标题带 → 周条 → 节日横幅 → 日程卡片 → 提示带。

    这是 2026-10 改版后的版式：不再画 7x3 的迷你月历，改成和手机日历一致的
    「周条 + 时间轴卡片」，因为 132px 宽度下 21 天网格既看不清也占地方。
    """
    px, py = P_SCHED_X, P_SCHED_Y
    target = today + _dt.timedelta(days=1) if tomorrow else today
    events = SAMPLE_EVENTS.get(target.isoformat(), [])
    banner = _banner_for(target)

    shift, line_y, ban_y, _ = schedule_metrics(alert, 0, False)
    list_y = SCHED_LIST_Y + shift
    # --- 面板边框 -------------------------------------------------------
    rect_outline(draw, px, py, px + P_SCHED_W - 1, py + P_SCHED_H - 1)

    # --- 标题带 ---------------------------------------------------------
    # 真机的 cn_16 是常规字重（build_fonts.py 只对 cn_18b 用粗体），
    # 预览这里也跟着用常规，否则会低估标题宽度、看着像压住了右边的日期。
    f_head = font(SCHED_HEAD_FONT_SIZE)
    draw_text(draw, px + SCHED_HEAD_X, py + SCHED_HEAD_Y,
              SCHED_HEAD_TOMORROW if tomorrow else SCHED_HEAD_TODAY, f_head, BLACK)

    f_date = font(SCHED_DATE_FONT_SIZE)
    draw_text_right(draw, px + SCHED_DATE_RIGHT, py + SCHED_DATE_Y,
                    f"{target.year}/{target.month:02d}", f_date, BLACK)

    f_sub = font(SCHED_SUB_FONT_SIZE)
    fest = lunar.festival_of(target)
    sub = fest if fest else lunar.lunar_text(target)
    draw_text(draw, px + SCHED_SUB_X, py + SCHED_SUB_Y,
              ellipsize(draw, sub, f_sub, SCHED_SUB_RIGHT - SCHED_SUB_X), f_sub, BLACK)

    # 标题带下横线（UI_LINE 纯黑）
    hline(draw, py + SCHED_HEAD_LINE_Y, px + SCHED_HEAD_LINE_X0,
          px + SCHED_HEAD_LINE_X1, BLACK)

    # --- 展开态：整月日历铺满（周条/横幅/卡片都不画）-------------------
    if calendar:
        _draw_month_grid(draw, today, target)
        hline(draw, py + P_SCHED_H - SCHED_FOOT_H - 1,
              px + SCHED_HEAD_LINE_X0, px + SCHED_HEAD_LINE_X1, UI_GRAY_80)
        f_hint = font(SCHED_FOOT_FONT_SIZE)
        draw_text_center(draw, px + P_SCHED_W / 2.0, py + SCHED_FOOT_TEXT_Y,
                         "长按 BOOT 收起日历", f_hint, BLACK)
        return

    # --- 周条 -----------------------------------------------------------
    _draw_week_strip(draw, today, target, shift)

    # 周条下浅线（UI_GRAY_80）
    hline(draw, py + line_y, px + SCHED_HEAD_LINE_X0, px + SCHED_HEAD_LINE_X1, UI_GRAY_80)

    # --- 节日 / 全天横幅 -------------------------------------------------
    if banner:
        _draw_banner(draw, ban_y, banner[0], banner[1])
        list_y += SCHED_BAN_H + SCHED_CARD_GAP

    # --- 日程卡片 -------------------------------------------------------
    fit = _fit_cards(list_y)
    # 滚动窗口（--scroll N）：和固件一样夹到 [0, count-fit]
    max_scroll = max(0, len(events) - fit)
    sc = min(max(PREVIEW_SCROLL, 0), max_scroll)
    shown = events[sc:sc + fit]
    card_ys = [list_y + i * (SCHED_CARD_H + SCHED_CARD_GAP) for i in range(len(shown))]
    _draw_event_cards(draw, card_ys, shown)

    if not events:
        # 空态文字放在日程区正中间，和 view_schedule.c 的 layout_view() 一致
        f_empty = font(14)
        mid = (list_y + (P_SCHED_H - SCHED_FOOT_H - 1)) // 2
        draw_text_center(draw, px + P_SCHED_W / 2.0, py + mid - 10, "暂无日程", f_empty, BLACK)

    # --- 底部提示带 -----------------------------------------------------
    hline(draw, py + SCHED_FOOT_LINE_Y, px + SCHED_FOOT_LINE_X0,
          px + SCHED_FOOT_LINE_X1, UI_GRAY_80)
    f_hint = font(SCHED_FOOT_FONT_SIZE)
    if len(events) > fit or sc > 0:
        hint = f"{sc + 1}-{sc + len(shown)}/{len(events)} · 双击翻"
    else:
        hint = SCHED_HINT_TOMORROW if tomorrow else SCHED_HINT_TODAY
    draw_text_center(draw, px + P_SCHED_W / 2.0, py + SCHED_FOOT_TEXT_Y, hint, f_hint, BLACK)


# ==========================================================================
# 8x8 Bayer 有序抖动 → 1bit
# ==========================================================================
def bayer_dither(img: Image.Image, enable: bool = True) -> Image.Image:
    """把 8bpp 灰度图抖成 1bit（返回 mode "1" 的图像）。

    做法：给每个像素加一个 0..63 的 Bayer 偏移（换算到 0..255 的 +-16 区间），
    再和 128 比较。这样灰色会变成不同密度的点阵，黑色和白色保持纯净。
    enable=False 时退化成纯阈值二值化（--no-dither）。
    """
    if img.mode != "L":
        img = img.convert("L")

    if not enable:
        return img.point(lambda v: 255 if v >= 128 else 0, mode="L").convert("1", dither=Image.NONE)

    out = Image.new("L", img.size, WHITE)
    src = img.load()
    dst = out.load()
    bayer = BAYER8
    level = 256.0 / (BAYER_N * BAYER_N)          # 每个矩阵档位对应 4 级灰度
    w, h = img.size

    for y in range(h):
        row = bayer[y % BAYER_N]
        for x in range(w):
            # 偏移范围约 -127.5 .. +127.5：v + off >= 128 判黑
            off = (row[x % BAYER_N] + 0.5) * level - 128.0
            dst[x, y] = 0 if (src[x, y] + off) < 128.0 else 255

    return out.convert("1", dither=Image.NONE)


# ==========================================================================
# 渲染
# ==========================================================================
def render(today: _dt.date, tomorrow: bool = False, alert: bool = False,
           dither: bool = True, elec_low: bool = False, boot: bool = False,
           calendar: bool = False) -> Image.Image:
    """渲染一张 400x300 的 1bit 灰度图（模式为 "L"，值为 0/255）。"""
    img = Image.new("L", (SCREEN_W, SCREEN_H), WHITE)   # 背景白
    draw = ImageDraw.Draw(img)
    text_begin(img.size)      # 文字先画到独立图层，最后按二值贴回（见 text_commit）

    # 三个面板各画各的，坐标互不重叠
    draw_clock_panel(draw, tomorrow, elec_low, boot, alert)
    draw_status_panel(draw)
    draw_reserve_panel(draw)
    draw_schedule_panel(draw, today, tomorrow, alert, calendar)

    text_commit(img)           # 文字层 → 纯黑白（模拟 1bpp 点阵字体）

    # 统一抖动到 1bit
    bw = bayer_dither(img, enable=dither)
    return bw.convert("L")


def to_rgb(img: Image.Image) -> Image.Image:
    """1bit → RGB，白底黑字（Pillow 的 convert("RGB") 会把 0/255 映射成黑/白）。"""
    return img.convert("RGB")


# ==========================================================================
# main
# ==========================================================================
def parse_args(argv=None):
    p = argparse.ArgumentParser(
        description="渲染 400x300 单色反射屏主界面预览图（Pillow + Bayer 抖动）",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    p.add_argument("--out", default=os.path.join("docs", "ui_preview.png"),
                   help="输出 PNG 路径（相对路径基于项目根目录）")
    p.add_argument("--scale", type=int, default=2,
                   help="输出放大倍数（Image.NEAREST，方便肉眼查看）")
    p.add_argument("--alert", action="store_true",
                   help="显示气象预警（左上区日期行下面那一条）")
    p.add_argument("--tomorrow", action="store_true",
                   help="模拟按了 KEY：右栏显示「明日日程」，周条高亮明天")
    p.add_argument("--no-dither", action="store_true", help="关闭 8x8 Bayer 抖动，改用纯阈值")
    p.add_argument("--elec-low", action="store_true",
                   help="左上区显示电费告警状态（余额不足，数值反色）")
    p.add_argument("--scroll", type=int, default=0,
                   help="右栏列表的滚动偏移（0=第一页）")
    p.add_argument("--calendar", action="store_true",
                   help="模拟按了 BOOT 长按：右栏展开成整月日历")
    p.add_argument("--boot", action="store_true",
                   help="画开机自检动画的第一帧（时钟 88:88 全字段点亮）")
    p.add_argument("--contact", action="store_true",
                   help="额外输出一张 1:1 的 <out 同目录>/ui_preview_1x.png")
    p.add_argument("--today", default="2026-10-16",
                   help="周条高亮的当天日期（YYYY-MM-DD），方便预览不同日期的排版")
    return p.parse_args(argv)


def _abspath(path: str) -> str:
    """相对路径一律相对项目根目录解析，避免受当前工作目录影响。"""
    return path if os.path.isabs(path) else os.path.join(PROJECT_DIR, path)


def _save(img: Image.Image, path: str, scale: int) -> Image.Image:
    out = img if scale == 1 else img.resize((img.width * scale, img.height * scale),
                                            Image.NEAREST)
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    out.save(path)
    return out


def main(argv=None) -> int:
    args = parse_args(argv)

    if args.scale < 1:
        print("--scale 必须 >= 1", file=sys.stderr)
        return 2

    try:
        today = _dt.date.fromisoformat(args.today)
    except ValueError:
        print(f"--today 不是合法日期：{args.today}（应为 YYYY-MM-DD）", file=sys.stderr)
        return 2

    global PREVIEW_SCROLL
    PREVIEW_SCROLL = args.scroll
    img = render(today=today, tomorrow=args.tomorrow, alert=args.alert,
                 calendar=args.calendar,
                 dither=not args.no_dither, elec_low=args.elec_low, boot=args.boot)
    rgb = to_rgb(img)

    out_path = _abspath(args.out)
    saved = _save(rgb, out_path, args.scale)

    src = _resolve_font_file(False) or "(Pillow 内置位图字体)"
    print(f"字体     : {src}（粗体 {_resolve_font_file(True)}）")
    print(f"抖动     : {'关闭（纯阈值）' if args.no_dither else '8x8 Bayer 有序抖动'}")
    print(f"状态     : {'预警 ' if args.alert else ''}"
          f"{'电费告警 ' if args.elec_low else ''}"
          f"{'开机自检 ' if args.boot else ''}"
          f"{'明日 ' if args.tomorrow else '今日 '}今天 : {today.isoformat()}")
    print(f"输出     : {os.path.relpath(out_path, PROJECT_DIR)}  "
          f"{saved.width}x{saved.height}（逻辑 {SCREEN_W}x{SCREEN_H}, scale={args.scale}）")

    if args.contact:
        contact_path = os.path.join(os.path.dirname(out_path), "ui_preview_1x.png")
        _save(rgb, contact_path, 1)
        print(f"1:1 副本 : {os.path.relpath(contact_path, PROJECT_DIR)}  "
              f"{SCREEN_W}x{SCREEN_H}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
