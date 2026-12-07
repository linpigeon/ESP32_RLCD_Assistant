#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
lunar.py — 公历 → 农历 + 节日（preview_ui.py 用，和固件 lunar.c 同表同算法）。

★ 这是 components/app_core/lunar.c 的 Python 镜像，唯一用途是让
  tools/preview_ui.py 画出「农历九月初八 / 重阳节 2天后」这类动态文案。
  改表或改算法时两边必须一起改，然后跑：

      python tools/lunar.py --selftest      # 交叉校验已知节日
      python tools/lunar.py 2026-10-17      # 看某天的农历

自检用的都是"外部已知"的日期（春节 / 中秋 / 重阳），不是本算法自己算出来的，
否则表错了也测不出来。
"""

from __future__ import annotations

import datetime as _dt
import math as _math
import sys

# 1901..2099，与 lunar.c / LVGL lv_calendar_chinese.c 完全一致
TABLE = [
    0x04AE53, 0x0A5748, 0x5526BD, 0x0D2650, 0x0D9544, 0x46AAB9, 0x056A4D, 0x09AD42, 0x24AEB6, 0x04AE4A,
    0x6A4DBE, 0x0A4D52, 0x0D2546, 0x5D52BA, 0x0B544E, 0x0D6A43, 0x296D37, 0x095B4B, 0x749BC1, 0x049754,
    0x0A4B48, 0x5B25BC, 0x06A550, 0x06D445, 0x4ADAB8, 0x02B64D, 0x095742, 0x2497B7, 0x04974A, 0x664B3E,
    0x0D4A51, 0x0EA546, 0x56D4BA, 0x05AD4E, 0x02B644, 0x393738, 0x092E4B, 0x7C96BF, 0x0C9553, 0x0D4A48,
    0x6DA53B, 0x0B554F, 0x056A45, 0x4AADB9, 0x025D4D, 0x092D42, 0x2C95B6, 0x0A954A, 0x7B4ABD, 0x06CA51,
    0x0B5546, 0x555ABB, 0x04DA4E, 0x0A5B43, 0x352BB8, 0x052B4C, 0x8A953F, 0x0E9552, 0x06AA48, 0x6AD53C,
    0x0AB54F, 0x04B645, 0x4A5739, 0x0A574D, 0x052642, 0x3E9335, 0x0D9549, 0x75AABE, 0x056A51, 0x096D46,
    0x54AEBB, 0x04AD4F, 0x0A4D43, 0x4D26B7, 0x0D254B, 0x8D52BF, 0x0B5452, 0x0B6A47, 0x696D3C, 0x095B50,
    0x049B45, 0x4A4BB9, 0x0A4B4D, 0xAB25C2, 0x06A554, 0x06D449, 0x6ADA3D, 0x0AB651, 0x093746, 0x5497BB,
    0x04974F, 0x064B44, 0x36A537, 0x0EA54A, 0x86B2BF, 0x05AC53, 0x0AB647, 0x5936BC, 0x092E50, 0x0C9645,
    0x4D4AB8, 0x0D4A4C, 0x0DA541, 0x25AAB6, 0x056A49, 0x7AADBD, 0x025D52, 0x092D47, 0x5C95BA, 0x0A954E,
    0x0B4A43, 0x4B5537, 0x0AD54A, 0x955ABF, 0x04BA53, 0x0A5B48, 0x652BBC, 0x052B50, 0x0A9345, 0x474AB9,
    0x06AA4C, 0x0AD541, 0x24DAB6, 0x04B64A, 0x69573D, 0x0A4E51, 0x0D2646, 0x5E933A, 0x0D534D, 0x05AA43,
    0x36B537, 0x096D4B, 0xB4AEBF, 0x04AD53, 0x0A4D48, 0x6D25BC, 0x0D254F, 0x0D5244, 0x5DAA38, 0x0B5A4C,
    0x056D41, 0x24ADB6, 0x049B4A, 0x7A4BBE, 0x0A4B51, 0x0AA546, 0x5B52BA, 0x06D24E, 0x0ADA42, 0x355B37,
    0x09374B, 0x8497C1, 0x049753, 0x064B48, 0x66A53C, 0x0EA54F, 0x06B244, 0x4AB638, 0x0AAE4C, 0x092E42,
    0x3C9735, 0x0C9649, 0x7D4ABD, 0x0D4A51, 0x0DA545, 0x55AABA, 0x056A4E, 0x0A6D43, 0x452EB7, 0x052D4B,
    0x8A95BF, 0x0A9553, 0x0B4A47, 0x6B553B, 0x0AD54F, 0x055A45, 0x4A5D38, 0x0A5B4C, 0x052B42, 0x3A93B6,
    0x069349, 0x7729BD, 0x06AA51, 0x0AD546, 0x54DABA, 0x04B64E, 0x0A5743, 0x452738, 0x0D264A, 0x8E933E,
    0x0D5252, 0x0DAA47, 0x66B53B, 0x056D4F, 0x04AE45, 0x4A4EB9, 0x0A4D4C, 0x0D1541, 0x2D92B5,
]
assert len(TABLE) == 199

STEMS = "甲乙丙丁戊己庚辛壬癸"
BRANCHES = "子丑寅卯辰巳午未申酉戌亥"
ZODIAC = "鼠牛虎兔龙蛇马羊猴鸡狗猪"
MONTH_NAME = ["正月", "二月", "三月", "四月", "五月", "六月",
              "七月", "八月", "九月", "十月", "十一月", "腊月"]
MONTH_CELL = ["正月", "二月", "三月", "四月", "五月", "六月",
              "七月", "八月", "九月", "十月", "冬月", "腊月"]
LEAP_MONTH_NAME = ["闰" + m for m in MONTH_NAME]
LEAP_MONTH_CELL = ["闰" + m[0] for m in MONTH_CELL]
DAY_NAME = ["初一", "初二", "初三", "初四", "初五", "初六", "初七", "初八", "初九", "初十",
            "十一", "十二", "十三", "十四", "十五", "十六", "十七", "十八", "十九", "二十",
            "廿一", "廿二", "廿三", "廿四", "廿五", "廿六", "廿七", "廿八", "廿九", "三十"]

LUNAR_FESTIVALS = {(1, 1): "春节", (1, 15): "元宵节", (5, 5): "端午节",
                   (8, 15): "中秋节", (9, 9): "重阳节", (12, 8): "腊八节"}
SOLAR_FESTIVALS = {(1, 1): "元旦", (5, 1): "劳动节", (10, 1): "国庆节"}
FESTIVAL_SHORT = {"春节": "春节", "元宵节": "元宵", "端午节": "端午", "中秋节": "中秋",
                  "重阳节": "重阳", "腊八节": "腊八", "除夕": "除夕",
                  "元旦": "元旦", "劳动节": "劳动", "国庆节": "国庆"}
TERM_NAMES = [
    "小寒", "大寒", "立春", "雨水", "惊蛰", "春分",
    "清明", "谷雨", "立夏", "小满", "芒种", "夏至",
    "小暑", "大暑", "立秋", "处暑", "白露", "秋分",
    "寒露", "霜降", "立冬", "小雪", "大雪", "冬至",
]
_TERM_CACHE: dict[int, list[int]] = {}


def _sun_apparent_lon_deg(jde: float) -> float:
    t = (jde - 2451545.0) / 36525.0
    l0 = (280.46646 + 36000.76983 * t + 0.0003032 * t * t) % 360.0
    m = _math.radians((357.52911 + 35999.05029 * t - 0.0001537 * t * t) % 360.0)
    c = (1.914602 - 0.004817 * t - 0.000014 * t * t) * _math.sin(m) \
        + (0.019993 - 0.000101 * t) * _math.sin(2.0 * m) \
        + 0.000289 * _math.sin(3.0 * m)
    omega = _math.radians(125.04 - 1934.136 * t)
    return (l0 + c - 0.00569 - 0.00478 * _math.sin(omega)) % 360.0


def _jd_from_ymd(y: int, m: int, d: int) -> float:
    if m <= 2:
        y -= 1
        m += 12
    a = y // 100
    b = 2 - a + a // 4
    return int(365.25 * (y + 4716)) + int(30.6001 * (m + 1)) + d + b - 1524.5


def _ymd_from_jd(jd: float):
    z = int(jd + 0.5)
    alpha = int((z - 1867216.25) / 36524.25)
    a = z + 1 + alpha - alpha // 4
    b = a + 1524
    c = int((b - 122.1) / 365.25)
    d = int(365.25 * c)
    e = int((b - d) / 30.6001)
    day = B_day = b - d - int(30.6001 * e)
    month = e - 1 if e < 14 else e - 13
    year = c - 4716 if month > 2 else c - 4715
    return year, month, day


def solar_term_of(d: _dt.date):
    if not 1901 <= d.year <= 2099:
        return None
    days = _TERM_CACHE.get(d.year)
    if days is None:
        days = []
        for idx in range(24):
            target = (285 + idx * 15) % 360
            jd = _jd_from_ymd(d.year, idx // 2 + 1, 6 if idx % 2 == 0 else 21)
            for _ in range(5):
                lon = _sun_apparent_lon_deg(jd)
                diff = (target - lon + 180.0) % 360.0 - 180.0
                jd += diff * (365.2422 / 360.0)
            _, _, od = _ymd_from_jd(jd - 69.0 / 86400.0 + 8.0 / 24.0)
            days.append(od)
        _TERM_CACHE[d.year] = days
    base = (d.month - 1) * 2
    if d.day == days[base]:
        return TERM_NAMES[base]
    if d.day == days[base + 1]:
        return TERM_NAMES[base + 1]
    return None

_MONTH_TOTAL = [0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365]


def _leap_month(t: int) -> int:
    return (t >> 20) & 0x0F


def _month_len(t: int, idx: int) -> int:
    if not 0 <= idx <= 12:
        return 29
    return 30 if (t & (0x80000 >> idx)) else 29


def month_days(lunar_year: int, month: int, leap: bool = False) -> int:
    if not 1901 <= lunar_year <= 2099:
        return 0
    t = TABLE[lunar_year - 1901]
    lm = _leap_month(t)
    idx = month - 1
    if lm and (month > lm or (month == lm and leap)):
        idx += 1
    return _month_len(t, idx)


def solar_to_lunar(d: _dt.date):
    """返回 (lunar_year, month, day, leap)；超出 1901..2099 返回 None。"""
    y, m, day = d.year, d.month, d.day
    if not 1901 <= y <= 2099:
        return None
    t = TABLE[y - 1901]

    spring = (t & 0x1F) - 1
    if ((t & 0x60) >> 5) != 1:
        spring += 31

    by_greg = _MONTH_TOTAL[m - 1] + day - 1
    if y % 4 == 0 and m > 2:
        by_greg += 1

    if by_greg >= spring:
        rest = by_greg - spring
        month, index, leap = 1, 1, False
        length = _month_len(t, index - 1)
        while rest >= length:
            rest -= length
            index += 1
            if month == _leap_month(t):
                leap = not leap
                if not leap:
                    month += 1
            else:
                month += 1
            length = _month_len(t, index - 1)
        return y, month, rest + 1, leap

    back = spring - by_greg
    y -= 1
    t = TABLE[y - 1901]
    month = 12
    index = 12 if _leap_month(t) == 0 else 13
    leap = False
    length = _month_len(t, index - 1)
    while back > length:
        back -= length
        index -= 1
        if not leap:
            month -= 1
        if month == _leap_month(t):
            leap = not leap
        length = _month_len(t, index - 1)
    return y, month, length - back + 1, leap


def festival_of(d: _dt.date):
    """当天的节日名（农历优先，其次公历），没有返回 None。"""
    conv = solar_to_lunar(d)
    if conv:
        y, m, day, leap = conv
        if not leap:
            if (m, day) in LUNAR_FESTIVALS:
                return LUNAR_FESTIVALS[(m, day)]
            if m == 12 and day == month_days(y, 12, False):
                return "除夕"
    return SOLAR_FESTIVALS.get((d.month, d.day))


def ganzhi_year(lunar_year: int) -> str:
    idx = (lunar_year - 4) % 60
    return STEMS[idx % 10] + BRANCHES[idx % 12]


def lunar_text(d: _dt.date) -> str:
    """「农历丙午年十月廿八」这种完整年月日写法。"""
    conv = solar_to_lunar(d)
    if not conv:
        return ""
    y, m, day, leap = conv
    name = LEAP_MONTH_NAME[m - 1] if leap else MONTH_NAME[m - 1]
    return f"农历{ganzhi_year(y)}年{name}{DAY_NAME[day - 1]}"


def lunar_cell_text(d: _dt.date) -> str:
    """月历格 2 字短标（节日 > 节气 > 初一月名 > 日名）。"""
    f = festival_of(d)
    if f:
        return FESTIVAL_SHORT.get(f, f[:2])
    st = solar_term_of(d)
    if st:
        return st
    conv = solar_to_lunar(d)
    if not conv:
        return ""
    _y, m, day, leap = conv
    if day == 1:
        return LEAP_MONTH_CELL[m - 1] if leap else MONTH_CELL[m - 1]
    return DAY_NAME[day - 1]


def next_festival(d: _dt.date, max_days: int = 7):
    """返回 (天数差, 节日或节气名)；找不到返回 (None, None)。"""
    for i in range(max_days + 1):
        cur = d + _dt.timedelta(days=i)
        name = festival_of(cur) or solar_term_of(cur)
        if name:
            return i, name
    return None, None


# --------------------------------------------------------------------------
# 自检
# --------------------------------------------------------------------------
SELFTEST = [
    # (公历, 期望农历 (年, 月, 日, 闰), 说明) —— 期望值来自外部日历，不是本算法
    (_dt.date(2024, 2, 10), (2024, 1, 1, False), "2024 春节"),
    (_dt.date(2025, 1, 29), (2025, 1, 1, False), "2025 春节"),
    (_dt.date(2026, 2, 17), (2026, 1, 1, False), "2026 春节"),
    (_dt.date(2026, 2, 16), (2025, 12, 29, False), "2026 除夕（腊月廿九）"),
    (_dt.date(2026, 3, 3),  (2026, 1, 15, False), "2026 元宵"),
    (_dt.date(2026, 6, 19), (2026, 5, 5, False), "2026 端午"),
    (_dt.date(2026, 9, 25), (2026, 8, 15, False), "2026 中秋"),
    (_dt.date(2025, 10, 6), (2025, 8, 15, False), "2025 中秋"),
    (_dt.date(2026, 10, 16), (2026, 9, 7, False), "截图「昨天」= 九月初七"),
    (_dt.date(2026, 10, 17), (2026, 9, 8, False), "截图拍摄日 = 九月初八"),
    (_dt.date(2026, 10, 18), (2026, 9, 9, False), "重阳节"),
    (_dt.date(2026, 1, 25), (2025, 12, 7, False), "春节前跨年"),
]


def _selftest() -> int:
    bad = 0
    for solar, expect, note in SELFTEST:
        got = solar_to_lunar(solar)
        ok = got == expect
        bad += 0 if ok else 1
        print(f"  [{'OK ' if ok else 'BAD'}] {solar} -> {got}  期望 {expect}   {note}")

    # 连续性：2024..2030 每天都必须落在合法范围内，且逐日只前进一天
    prev = None
    errs = 0
    cur = _dt.date(2024, 1, 1)
    while cur <= _dt.date(2030, 12, 31):
        y, m, d, leap = solar_to_lunar(cur)
        if not (1 <= m <= 12 and 1 <= d <= 30):
            errs += 1
        if prev:
            py, pm, pd, pl = prev
            forward = (m == pm and d == pd + 1) or \
                      (d == 1 and ((m == pm + 1) or (m == pm and leap != pl))) or \
                      (pm == 12 and m == 1 and d == 1)
            if not forward:
                errs += 1
                if errs < 5:
                    print("  连续性错误:", cur, prev, "->", (y, m, d, leap))
        prev = (y, m, d, leap)
        cur += _dt.timedelta(days=1)

    print(f"\n已知日期 {len(SELFTEST)} 项，错 {bad}；连续性 2024..2030 错 {errs}")
    return 0 if bad == 0 and errs == 0 else 1


def main(argv) -> int:
    if not argv or argv[0] in ("-h", "--help"):
        print(__doc__)
        return 0
    if argv[0] == "--selftest":
        return _selftest()
    for arg in argv:
        d = _dt.date.fromisoformat(arg)
        conv = solar_to_lunar(d)
        y, m, day, leap = conv
        print(f"{d}  星期{'一二三四五六日'[d.weekday()]}  "
              f"{'闰' if leap else ''}{MONTH_NAME[m - 1]}{DAY_NAME[day - 1]}  "
              f"节日={festival_of(d)}  下一个={next_festival(d)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
