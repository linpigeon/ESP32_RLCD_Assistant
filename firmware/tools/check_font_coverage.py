#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
check_font_coverage.py — 核对"界面里用到的每个字符，字体里都有字形"。

为什么需要：
    本项目用的是**按需收录**的点阵字体（tools/build_fonts.py 里的 CJK_UI
    字符串），只收录写进去的汉字。漏一个字的后果是：那个字在屏幕上变成
    空白/占位块，而**编译、烧录、运行都不报任何错** —— 只有肉眼能发现。
    改一句文案（比如把"暂无日程"改成"今日无安排"）就可能悄悄漏字。

    所以这个脚本把 UI 源码里所有字符串字面量抽出来，逐个字符对照
    生成好的字模，列出缺字。

用法：
    python tools/check_font_coverage.py            # 有缺字返回 1
    python tools/check_font_coverage.py -v         # 同时打印统计
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from typing import Dict, List, Set

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)
UI_DIR = os.path.join(PROJECT_DIR, "components", "ui")
FONT_DIR = os.path.join(UI_DIR, "fonts")

# 需要检查的源码：递归扫 components/ui 与 main，因为这些文件里才有
# 真正传给 LVGL 的字符串字面量（数据层 app_core 只存天气文本，不写死中文）。
SCAN_DIRS = [
    os.path.join(PROJECT_DIR, "components", "ui"),
    os.path.join(PROJECT_DIR, "main"),
]
# ★ 另外单独把"生成出来的课表"加进来。
#   它不在上面两个目录里，但只要里面有字，就一定会显示在右栏日程上；
#   漏掉它的后果是整屏课程名与教室名变成方框，而检查全绿。
#   （实测第一次导入课表就漏了 47 个字。）
SCAN_FILES = [
    os.path.join(PROJECT_DIR, "components", "app_core", "course_table.c"),
]
SKIP_DIR_NAMES = {"fonts", "lvgl"}
# 字体里一定有的：ASCII 可打印
ASCII_OK = {chr(c) for c in range(0x20, 0x7F)}

STR_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')
UNI_RE = re.compile(r"static const uint16_t unicode_list\[\]\s*=\s*\{(.*?)\};", re.S)
RANGE_RE = re.compile(r"\.range_start\s*=\s*(\d+)")

# 真正"会显示到屏幕上"的字符串：作为文本传给 LVGL 控件的那一类，
# **以及拼装这些文本的调用**。
#
# ★ 这里曾经漏掉一大类，导致检查通过而屏幕上是方框：
#   页脚那种文案是 `snprintf(foot, ..., "%.2fV")` 之后
#   `strncat(foot, "  ·  等待天气数据", ...)` 拼出来的，
#   一个字面量都没有直接出现在 label 调用里 —— 于是"等/数/据"缺字
#   在检查里完全看不见，实物上却是一排方框。
#   教训：**只要某个字符串可能流向控件，就必须算进来**，宁可多算几个
#   （多收录几个字形只多几百字节），也不要漏。
RENDER_CALLS = (
    "ui_create_label",
    "lv_label_set_text", "lv_label_set_text_fmt", "lv_label_set_text_static",
    "lv_textarea_set_text", "lv_textarea_add_text",
    "lv_dropdown_set_options", "lv_dropdown_set_selected",
    "lv_table_set_cell_value", "lv_spinbox_set_value",
    # ---- 本工程自己的写文案包装函数 ----
    #   ★ 必须把它们列进来：文案是作为**实参**传进去的，
    #     而函数体内部只是 `lv_label_set_text(lbl, text)`（text 是变量），
    #     所以光扫 lv_label_set_text 是**扫不到**这些字符串的。
    #     漏掉 set_cached 的后果：view_schedule 的 "KEY 查看明日 · 双击刷新"
    #     从未被检查，实物上"查看/双击/刷新"显示成方框。
    "set_cached",
    # ---- 拼装文本的调用（缓冲区最终都会进控件）----
    "snprintf", "vsnprintf", "sprintf",
    "strncat", "strcat", "strlcpy", "strncpy", "strcpy",
)


def font_charset(path: str) -> Set[str]:
    text = open(path, encoding="utf-8").read()
    m_uni = UNI_RE.search(text)
    m_range = RANGE_RE.search(text)
    if not m_uni or not m_range:
        return set()
    rstart = int(m_range.group(1))
    rcp = [int(t) for t in re.findall(r"\d+", m_uni.group(1))]
    return {chr(rstart + r) for r in rcp}


def source_chars(path: str) -> Set[str]:
    """取"会显示到屏幕上"的字符串里的字符。

    做法：
      1. 去掉注释；
      2. 标出所有 `ESP_LOGx(...)` 的**区间** —— 那里的中文只进串口，
         不会进字体（"首帧渲染完成"之类），算进来只会产生噪音；
      3. 对 RENDER_CALLS 里每个调用做**圆括号配平**取整条调用，
         收集其参数里的字符串字面量；只要该字面量不落在日志区间里就算数。

    ★ 与旧版的区别：旧版只收集"直接传给控件"的字面量，于是
      `snprintf` / `strncat` 拼出来的页脚文案完全没被检查到，
      结果"等/数/据"缺字在检查里看不见、实物上却是一排方框。
      现在把拼装类调用也算进来（见 RENDER_CALLS 的注释）。
    """
    raw = open(path, encoding="utf-8").read()
    text = re.sub(r"/\*.*?\*/", " ", raw, flags=re.S)      # 去块注释
    text = re.sub(r"//[^\n]*", " ", text)                  # 去行注释

    # 标出 ESP_LOGx(...) 覆盖的区间，后面按位置过滤
    log_spans = []
    log_re = re.compile(r"ESP_LOG[A-Z]\s*\(")
    for m in log_re.finditer(text):
        j, depth = m.end(), 1
        while j < len(text) and depth:
            if text[j] == "(":
                depth += 1
            elif text[j] == ")":
                depth -= 1
            j += 1
        log_spans.append((m.start(), j))

    def in_log(pos: int) -> bool:
        return any(a <= pos < b for a, b in log_spans)

    chars: Set[str] = set()
    for call in RENDER_CALLS:
        pat = re.compile(re.escape(call) + r"\s*\(")
        for m in pat.finditer(text):
            if in_log(m.start()):
                continue
            j, depth = m.end(), 1
            while j < len(text) and depth:
                if text[j] == "(":
                    depth += 1
                elif text[j] == ")":
                    depth -= 1
                j += 1
            for s in STR_RE.finditer(text[m.end():j]):
                if in_log(m.end() + s.start()):
                    continue
                chars |= set(s.group(1).replace("\\n", " ").replace("\\t", " "))
    return chars


def main() -> int:
    ap = argparse.ArgumentParser(description="核对字体对 UI 文案的覆盖")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    font_files = sorted(f for f in os.listdir(FONT_DIR) if f.endswith(".c"))
    if not font_files:
        sys.exit("没有字体文件，先跑 tools/build_fonts.py")

    sets: Dict[str, Set[str]] = {
        f: font_charset(os.path.join(FONT_DIR, f)) for f in font_files
    }

    # ★ 不再对所有字体取交集。
    #
    #   原来算的是 set.intersection(所有字体)，即"要求每个字在每一支字体里都有"。
    #   这在概念上就是错的：不同字号服务不同控件 ——
    #   时钟字体（cn_digits_56）只画 "08:42"，压根不需要汉字。
    #   一旦给时钟字体做了瘦身（16 字形），交集就塌成十几个字符，
    #   于是所有 UI 文案都报"缺字"，而字体其实完全正常。
    #
    #   正确做法是按用途分组：
    #     · 通用文字字体（正文/标签/日程…）→ 必须覆盖 UI 文案
    #     · 时钟字体                      → 只必须覆盖它真正会画的字符
    #   分组依据直接读 build_fonts.py 的 FONT_CHARSET_MODE，避免两边各写一份。
    clock_only: Set[str] = set()
    lunar_only: Set[str] = set()
    try:
        sys.path.insert(0, TOOLS_DIR)
        import build_fonts  # type: ignore
        clock_only = {n for n, mode in build_fonts.FONT_CHARSET_MODE.items()
                      if mode == "clock"}
        lunar_only = {n for n, mode in build_fonts.FONT_CHARSET_MODE.items()
                      if mode == "lunar"}
    except Exception:  # noqa: BLE001
        pass

    specialized = clock_only | lunar_only
    text_fonts = [f for f in font_files
                  if not any(f == "lv_font_%s.c" % n for n in specialized)]
    if not text_fonts:
        text_fonts = font_files
    common = set.intersection(*(sets[f] for f in text_fonts))

    # 时钟字体必须覆盖它自己声明要画的字符（数字、冒号、度号、AM/PM）。
    # 漏了会表现为时钟或温度数字变方框，而且因为不在 UI 文案里，
    # 上面那套"扫源码字面量"根本查不到。
    clock_missing: List[str] = []
    for n in clock_only:
        f = "lv_font_%s.c" % n
        if f not in sets:
            continue
        try:
            sys.path.insert(0, TOOLS_DIR)
            import build_fonts  # type: ignore
            req = {c for c in build_fonts.CLOCK_CHARSET}
        except Exception:  # noqa: BLE001
            req = set("0123456789:")
        clock_missing += sorted(c for c in req if c not in sets[f])
    clock_missing = sorted(set(clock_missing))

    # 月历 9px 农历/节气微字同样核对它声明的全部专用字符
    lunar_missing: List[str] = []
    for n in lunar_only:
        f = "lv_font_%s.c" % n
        if f not in sets:
            continue
        try:
            sys.path.insert(0, TOOLS_DIR)
            import build_fonts  # type: ignore
            req = {c for c in build_fonts.LUNAR_CHARSET}
        except Exception:  # noqa: BLE001
            req = set()
        lunar_missing += sorted(c for c in req if c not in sets[f])
    lunar_missing = sorted(set(lunar_missing))

    sources: List[str] = []
    for d in SCAN_DIRS:
        for root, dirs, files in os.walk(d):
            dirs[:] = [x for x in dirs if x not in SKIP_DIR_NAMES]
            for f in files:
                if f.endswith((".c", ".h")):
                    sources.append(os.path.join(root, f))
    for p in SCAN_FILES:
        if os.path.exists(p):
            sources.append(p)

    need: Set[str] = set()
    per_file: Dict[str, Set[str]] = {}
    for p in sources:
        got = source_chars(p)
        per_file[p] = got
        need |= got

    need -= {"\\"}                     # 转义残留
    need = {c for c in need if ord(c) >= 0x20}
    missing = sorted(c for c in need if c not in common and c not in ASCII_OK)

    # ---- 生成器侧自检：编译出来的字体必须真的包含 CJK_UI 声明要收的字 ----
    #   为什么单独查这一条：只要"生成脚本改了但没重新生成"、
    #   或者某个字被 Pillow 判成 0 宽而静默跳过，
    #   检查器和产物就会各说各话 —— 本项目的方框问题正是这么来的。
    declared: Set[str] = set()
    gen_missing: List[str] = []
    try:
        sys.path.insert(0, TOOLS_DIR)
        import build_fonts  # type: ignore
        declared = {c for c in build_fonts.CJK_UI if ord(c) > 0x7F}
        gen_missing = sorted(c for c in declared if c not in common)
    except Exception as exc:  # noqa: BLE001
        print("  [WARN] 无法读取 tools/build_fonts.py 的 CJK_UI：%s" % exc)

    if args.verbose:
        print("字体文件        : %s" % ", ".join(font_files))
        print("每个字体字形数  : %s" % [len(sets[f]) for f in font_files])
        print("通用文字字体    : %s" % ", ".join(text_fonts))
        print("时钟专用字体    : %s" % (", ".join(sorted(clock_only)) or "(无)"))
        print("扫描源码        : %d 个文件" % len(sources))
        print("UI 用到的非 ASCII 字符数: %d"
              % len({c for c in need if c not in ASCII_OK}))
        print("CJK_UI 声明字数 : %d" % len(declared))
        print("")

    if clock_missing:
        print("[FAIL] 时钟字体缺少它自己要用到的字符：%s" % "".join(clock_missing))
        print("       这些字符不进 UI 文案扫描，只能在生成器侧核对。")
        return 1

    if lunar_missing:
        print("[FAIL] 农历微字字体缺少 LUNAR_CHARSET 字符：%s" % "".join(lunar_missing))
        print("       处理：重跑 python tools/build_fonts.py --only cn_lunar_9")
        return 1

    if gen_missing:
        print("[FAIL] build_fonts.py 的 CJK_UI 声明要收 %d 个字，"
              "但通用字体里没有：" % len(gen_missing))
        print("       %s" % "".join(gen_missing))
        print("")
        print("处理：重跑 python tools/build_fonts.py（并确认字体文件已更新）")
        return 1

    if missing:
        print("[FAIL] 有 %d 个字符在 UI 里用到、但字体里没有字形：" % len(missing))
        print("       %s" % "".join(missing))
        print("")
        print("处理：把缺的字补进 tools/build_fonts.py 的 CJK_UI，再跑")
        print("      python tools/build_fonts.py")
        for p, got in per_file.items():
            used = sorted(got & set(missing))
            if used:
                rel = os.path.relpath(p, PROJECT_DIR)
                print("      %-28s 缺: %s" % (rel, "".join(used)))
        return 1

    print("[ OK ] UI 文案用到的字符，字体全部覆盖（%d 个非 ASCII 字符）"
          % len({c for c in need if c not in ASCII_OK}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
