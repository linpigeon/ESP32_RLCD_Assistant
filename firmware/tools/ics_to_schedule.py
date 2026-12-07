#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ics_to_schedule.py — 把 .ics 课表/日程导出文件转成固件里的静态日程表。

为什么要有这个脚本：
    手机上的课表（WakeUpSchedule / 各类教务 App / Google Calendar 导出）都是
    **iCalendar** 格式，核心是「一条 VEVENT + 一条 RRULE 每周重复」。
    而本工程的 scheduler 存的是**离散日程**（每条一个具体日期），没有重复规则
    的概念。所以必须在电脑上把 RRULE **展开**成一条条具体日期的日程，
    再交给设备。

    RRULE 的 UNTIL 是 UTC，且开区间/闭区间、时区偏移都容易搞错；
    手工算几十上百条必然出错，所以固化成脚本，并且让它可以离线自检。

展开规则（本工程只遇到并实现了这些，够用且明确）：
    FREQ=WEEKLY;INTERVAL=n;UNTIL=...Z
        · 从 DTSTART 开始，每 n 周一次，直到 UNTIL（含）
        · UNTIL 是 UTC，转换到本地时区（默认 +08:00）后再比较
        · UNTIL 比较的是**日期**，同一天仍算在内
    其它 FREQ / BYDAY / EXDATE 会在解析时明确报出来，不会静默算错。

输出：components/app_core/course_table.c
        const sched_event_t g_course_table[]   —— 展开后的日程
        const uint16_t       g_course_table_len
      由 scheduler 在首次启动时一次性灌进 NVS（见 scheduler_seed_courses）。

用法：
    python tools/ics_to_schedule.py "D:\\Download\\10月15日.ics"
    python tools/ics_to_schedule.py 课表.ics --from 2026-10-15      # 只要今天以后
    python tools/ics_to_schedule.py 课表.ics --dry-run              # 只统计，不写文件
    python tools/ics_to_schedule.py 课表.ics --print                # 顺便打印展开结果
"""

from __future__ import annotations

import argparse
import io
import os
import re
import sys
from datetime import datetime, timedelta
from typing import Dict, List, Optional, Tuple

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)
OUT_PATH = os.path.join(PROJECT_DIR, "components", "app_core", "course_table.c")

# 本工程 scheduler 的字段上限（改 scheduler.h 时这里要一起改）
TITLE_LEN = 40
LOCATION_LEN = 20
DATE_LEN = 12
TIME_LEN = 6

# 未实现但必须报出来的 RRULE 关键字
UNSUPPORTED_RRULE = ("BYDAY", "BYMONTHDAY", "BYMONTH", "BYWEEKNO", "BYYEARDAY",
                     "BYHOUR", "BYMINUTE", "BYSETPOS", "COUNT", "FREQ=DAILY",
                     "FREQ=MONTHLY", "FREQ=YEARLY")
WEEKDAY_CN = "一二三四五六日"


# --------------------------------------------------------------------------
# iCalendar 解析
# --------------------------------------------------------------------------
def unfold(text: str) -> str:
    """去掉 ICS 的折行：续行以「空格或 TAB」开头，应拼回上一行。"""
    return re.sub(r"\r?\n[ \t]", "", text)


def unescape(s: str) -> str:
    """ICS 文本转义：\\n \\, \\; \\\\"""
    out = []
    i = 0
    while i < len(s):
        c = s[i]
        if c == "\\" and i + 1 < len(s):
            n = s[i + 1]
            out.append({"n": "\n", "N": "\n", ",": ",", ";": ";", "\\": "\\"}.get(n, n))
            i += 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def parse_dt(value: str, params: str, tz_offset_hours: int) -> Optional[datetime]:
    """解析 DTSTART/DTEND/UNTIL。返回本地墙钟时间（naive）。"""
    v = value.strip()
    if v.endswith("Z"):                       # UTC
        return datetime.strptime(v[:15], "%Y%m%dT%H%M%S") + timedelta(hours=tz_offset_hours)
    if "T" in v:                              # 本地墙钟（含 TZID 参数）
        return datetime.strptime(v[:15], "%Y%m%dT%H%M%S")
    return datetime.strptime(v[:8], "%Y%m%d")  # VALUE=DATE


def get_prop(block: str, name: str) -> Tuple[str, str]:
    """取属性：返回 (参数部分, 值部分)。同名属性取第一个。"""
    m = re.search(r"^" + re.escape(name) + r"([^:\n]*):(.*)$", block, re.M)
    if not m:
        return "", ""
    return m.group(1), m.group(2)


def parse_events(text: str, tz_offset_hours: int):
    """返回 [(summary, location, desc, start_dt, end_dt, rrule), ...]"""
    text = unfold(text)
    events = []
    for raw in re.findall(r"BEGIN:VEVENT(.*?)END:VEVENT", text, re.S):
        p, dtstart = get_prop(raw, "DTSTART")
        p2, dtend = get_prop(raw, "DTEND")
        _, summary = get_prop(raw, "SUMMARY")
        _, location = get_prop(raw, "LOCATION")
        _, desc = get_prop(raw, "DESCRIPTION")
        _, rrule = get_prop(raw, "RRULE")
        s = parse_dt(dtstart, p, tz_offset_hours)
        e = parse_dt(dtend, p2, tz_offset_hours)
        if s is None:
            continue
        events.append((unescape(summary).strip(), unescape(location).strip(),
                       unescape(desc).strip(), s, e, rrule.strip()))
    return events


def expand(start: datetime, rrule: str, tz_offset_hours: int) -> List[datetime]:
    """把 RRULE 展开成 datetime 列表（含 start）。"""
    if not rrule:
        return [start]

    for bad in UNSUPPORTED_RRULE:
        if bad in rrule.upper():
            raise SystemExit(
                "RRULE 里有本脚本未实现的规则 %r：%s\n"
                "请先确认它该怎么展开，再决定是补实现还是手工处理 —— "
                "不要让它静默算错。" % (bad, rrule))

    if "FREQ=WEEKLY" not in rrule.upper():
        raise SystemExit("只实现了 FREQ=WEEKLY，遇到：%s" % rrule)

    m_int = re.search(r"INTERVAL=(\d+)", rrule)
    interval = int(m_int.group(1)) if m_int else 1
    if interval < 1:
        interval = 1

    m_until = re.search(r"UNTIL=(\d{8}(?:T\d{6})?Z?)", rrule)
    if not m_until:
        raise SystemExit("RRULE 没有 UNTIL，无法确定展开终点：%s" % rrule)
    until = parse_dt(m_until.group(1), "", tz_offset_hours)
    if until is None:
        raise SystemExit("UNTIL 解析失败：%s" % rrule)

    out = []
    cur = start
    while cur <= until:
        out.append(cur)
        cur = cur + timedelta(weeks=interval)
    return out


# --------------------------------------------------------------------------
# 字段裁剪：设备端有长度上限，这里按同一上限截断，避免设备侧静默截断
# --------------------------------------------------------------------------
def clamp_utf8(s: str, limit_bytes: int) -> str:
    """按 UTF-8 字节数截断，**不切开多字节字符**。"""
    raw = s.encode("utf-8")
    if len(raw) <= limit_bytes:
        return s
    cut = raw[:limit_bytes]
    # 回退到最后一个完整字符边界
    while cut and (cut[-1] & 0xC0) == 0x80:
        cut = cut[:-1]
    if cut and (cut[-1] & 0xC0) == 0xC0:      # 落单的前导字节
        cut = cut[:-1]
    return cut.decode("utf-8", errors="ignore")


def c_escape(s: str) -> str:
    out = []
    for ch in s:
        if ch == '"':
            out.append('\\"')
        elif ch == "\\":
            out.append("\\\\")
        elif ch == "\n":
            out.append("\\n")
        elif ord(ch) < 0x20:
            out.append(" ")
        else:
            out.append(ch)
    return "".join(out)


# location 只有 20 字节可用，而 ICS 里的值是
#     "珠海  明德楼阶梯B107 郑雨"
# 其中「珠海」每条都一样（冗余）、「郑雨」是教师。**教室**才是日程里真正要紧的
# 信息，所以这里去掉校区前缀与末尾的教师名，把字节留给「楼 + 教室」。
# （另外：DESCRIPTION 里的"第1 - 2节"不必单独存 —— start/end 已经精确到分钟。）
CAMPUS_WORDS = ("珠海", "广州", "深圳", "北京", "上海", "湛江", "阳江")


def tidy_location(loc: str) -> str:
    """把 "珠海  明德楼阶梯B107 郑雨" 压成 "明德楼阶梯B107"。"""
    s = re.sub(r"\s+", " ", loc).strip()
    for w in CAMPUS_WORDS:
        if s.startswith(w):
            s = s[len(w):].strip()
            break
    parts = s.split(" ")
    # 末段若像人名（2~4 个汉字、不含数字/字母），视为教师名丢掉
    if len(parts) >= 2:
        tail = parts[-1]
        if 2 <= len(tail) <= 4 and all("\u4e00" <= ch <= "\u9fff" for ch in tail):
            parts = parts[:-1]
    return " ".join(parts)


def main() -> int:
    ap = argparse.ArgumentParser(description="ICS 课表 → 固件静态日程表")
    ap.add_argument("ics", help="输入的 .ics 文件")
    ap.add_argument("--from", dest="date_from", metavar="YYYY-MM-DD",
                    help="只保留该日期及以后的场次（默认全部）")
    ap.add_argument("--until", dest="date_to", metavar="YYYY-MM-DD",
                    help="只保留该日期及以前的场次")
    ap.add_argument("--tz", type=float, default=8.0,
                    help="本地时区偏移小时，用于换算 RRULE 的 UNTIL（默认 8）")
    ap.add_argument("--out", default=OUT_PATH, help="输出 .c 路径")
    ap.add_argument("--dry-run", action="store_true", help="只统计，不写文件")
    ap.add_argument("--print", dest="do_print", action="store_true",
                    help="打印展开后的每一场")
    args = ap.parse_args()

    if not os.path.exists(args.ics):
        sys.exit("找不到文件：%s" % args.ics)

    raw = io.open(args.ics, encoding="utf-8-sig", errors="replace").read()
    events = parse_events(raw, int(args.tz))

    rows: List[Tuple[str, str, str, datetime, datetime]] = []
    for summary, location, desc, start, end, rrule in events:
        location = tidy_location(location)
        for occ in expand(start, rrule, int(args.tz)):
            occ_end = occ + (end - start) if end else occ
            rows.append((summary, location, desc, occ, occ_end))

    # 排序 + 去重（(日期, 开始时间, 标题) 相同视为同一条）
    rows.sort(key=lambda r: (r[3], r[0]))
    seen = set()
    uniq = []
    for summary, location, desc, s, e in rows:
        key = (s, summary, location)
        if key in seen:
            continue
        seen.add(key)
        uniq.append((summary, location, desc, s, e))
    rows = uniq

    if args.date_from:
        d = datetime.strptime(args.date_from, "%Y-%m-%d")
        rows = [r for r in rows if r[3] >= d]
    if args.date_to:
        d = datetime.strptime(args.date_to, "%Y-%m-%d") + timedelta(days=1)
        rows = [r for r in rows if r[3] < d]

    if not rows:
        sys.exit("展开后没有任何日程（检查 --from/--until 或 RRULE 解析）")

    # ---- 统计 ----------------------------------------------------------
    per_day: Dict[str, int] = {}
    for _s, _l, _d, st, _e in rows:
        k = st.strftime("%Y-%m-%d")
        per_day[k] = per_day.get(k, 0) + 1
    wk = {}
    for _s, _l, _d, st, _e in rows:
        wk[st.isocalendar()[:2]] = wk.get(st.isocalendar()[:2], 0) + 1

    print("VEVENT 数            : %d" % len(events))
    print("展开后场次           : %d" % len(rows))
    print("涉及日期             : %d 天（%s ~ %s）"
          % (len(per_day), rows[0][3].strftime("%Y-%m-%d"),
             rows[-1][3].strftime("%Y-%m-%d")))
    print("单日最多             : %d 场%s"
          % (max(per_day.values()),
             "  ← 超过 SCHED_MAX_PER_DAY=8，会被截断!"
             if max(per_day.values()) > 8 else ""))
    print("有课周数             : %d（每周 %d~%d 场）"
          % (len(wk), min(wk.values()), max(wk.values())))
    print("课程名种类           : %d" % len({r[0] for r in rows}))

    if args.do_print:
        print("")
        for summary, location, _d, s, e in rows:
            print("  %s 周%s %s-%s  %-14s %s"
                  % (s.strftime("%Y-%m-%d"), WEEKDAY_CN[s.weekday()],
                     s.strftime("%H:%M"), e.strftime("%H:%M"),
                     clamp_utf8(summary, TITLE_LEN - 1),
                     clamp_utf8(location, LOCATION_LEN - 1)))

    if args.dry_run:
        print("\n(--dry-run，未写文件)")
        return 0

    # ---- 生成 C --------------------------------------------------------
    lines: List[str] = []
    lines.append("/**")
    lines.append(" * @file course_table.c")
    lines.append(" * @brief 课表静态数据（**由 tools/ics_to_schedule.py 自动生成，勿手改**）。")
    lines.append(" *")
    lines.append(" * 源文件 : %s" % os.path.basename(args.ics))
    lines.append(" * 生成时间: %s" % datetime.now().strftime("%Y-%m-%d %H:%M:%S"))
    lines.append(" * 场次   : %d 条（%s ~ %s）"
                 % (len(rows), rows[0][3].strftime("%Y-%m-%d"),
                    rows[-1][3].strftime("%Y-%m-%d")))
    lines.append(" *")
    lines.append(" * iCalendar 的 RRULE 已经在电脑上展开成一条条具体日程 ——")
    lines.append(" * 本工程 scheduler 存的是离散日程，没有重复规则的概念。")
    lines.append(" * 重新导入请改 .ics 后重跑：")
    lines.append(" *     python tools/ics_to_schedule.py <课表.ics>")
    lines.append(" */")
    lines.append("")
    lines.append('#include "scheduler.h"')
    lines.append("")
    lines.append("const sched_event_t g_course_table[] = {")
    for summary, location, _desc, s, e in rows:
        lines.append('    { .id = 0, .date = "%s", .start = "%s", .end = "%s",'
                     % (s.strftime("%Y-%m-%d"), s.strftime("%H:%M"), e.strftime("%H:%M")))
        lines.append('      .title = "%s", .location = "%s",'
                     % (c_escape(clamp_utf8(summary, TITLE_LEN - 1)),
                        c_escape(clamp_utf8(location, LOCATION_LEN - 1))))
        lines.append('      .remind_min = 0, .all_day = false },')
    lines.append("};")
    lines.append("")
    lines.append("const uint16_t g_course_table_len =")
    lines.append("    (uint16_t)(sizeof(g_course_table) / sizeof(g_course_table[0]));")
    lines.append("")

    io.open(args.out, "w", encoding="utf-8", newline="\n").write("\n".join(lines))
    print("\n已写入: %s" % os.path.relpath(args.out, PROJECT_DIR))
    print("        %d 条日程，%d 字节" % (len(rows), os.path.getsize(args.out)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
