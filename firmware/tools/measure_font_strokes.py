#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
measure_font_strokes.py — 量化 1bpp 字模的"笔画保真度"，并对比栅格化策略。

为什么需要这个指标：
    小字号汉字在 1bpp 屏上最典型的故障不是"糊"，而是**笔画整条消失**：
    11~12px 的横画只有 1 像素高、灰度峰值往往只有 60~100，
    直接从 TTF 灰度按 >=128 二值化就会把它判没，字形中间出现整行空白 ——
    屏幕上看起来就是"字被横切成几截"。这个现象在编译、烧录、运行日志里
    全都没有任何提示，只能靠提前测量。

    所以本脚本定义两个可量化的判据：
      · 断行数   —— 字形中间出现"上下都有墨、自己全空"的整行（直接故障）
      · 有缺口字形数 —— 至少有一处断行的字形个数

    它对每个 (字号, 超采样倍率, 阈值) 组合跑一遍，用来客观地选策略，
    而不是凭肉眼说"好像清楚一点"。

结论（已被 tools/build_fonts.py 采用）：
    1x + thr128 在 11/12/14px 都有断笔；3x(BOX) + thr64 四个字号全为 0。

用法：
    python tools/measure_font_strokes.py            # 扫描策略表
    python tools/measure_font_strokes.py --check    # 只校验当前策略，有问题返回 1
"""

from __future__ import annotations

import argparse
import sys

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:  # pragma: no cover
    sys.exit("需要 Pillow： python -m pip install pillow")

TTF = r"C:\Windows\Fonts\msyh.ttc"
SAMPLES = "今日日程天气湿度室内电量充电已连接网络时间安排"
SIZES = (11, 12, 14, 16)

# 与 tools/build_fonts.py 保持一致
CURRENT_SS = 3
CURRENT_THR = 64


def render(ch: str, size: int, ss: int, thr: int):
    """返回二值点阵（1 = 墨），或 None。"""
    big_font = ImageFont.truetype(TTF, size * ss, index=0)
    bbox = big_font.getbbox(ch)
    if bbox is None:
        return None
    x0, y0, x1, y1 = bbox
    w, h = (x1 - x0) // ss, (y1 - y0) // ss
    if w <= 0 or h <= 0:
        return None
    pad = 2
    big = Image.new("L", ((w + 2 * pad) * ss, (h + 2 * pad) * ss), 0)
    ImageDraw.Draw(big).text((pad * ss - x0, pad * ss - y0), ch, font=big_font, fill=255)
    small = big.resize((w + 2 * pad, h + 2 * pad), Image.BOX)
    return [[1 if small.getpixel((pad + x, pad + y)) >= thr else 0
             for x in range(w)] for y in range(h)], h


def evaluate(size: int, ss: int, thr: int):
    ink = broken = weak = 0
    for ch in SAMPLES:
        r = render(ch, size, ss, thr)
        if r is None:
            continue
        px, h = r
        ink += sum(sum(row) for row in px)
        b = sum(1 for y in range(1, h - 1)
                if sum(px[y]) == 0 and sum(px[y - 1]) > 0 and sum(px[y + 1]) > 0)
        broken += b
        weak += 1 if b else 0
    return ink, broken, weak


def main() -> int:
    ap = argparse.ArgumentParser(description="量化 1bpp 字模笔画保真度")
    ap.add_argument("--check", action="store_true",
                    help="只检查当前策略（3x/thr64）是否 0 断笔")
    args = ap.parse_args()

    if args.check:
        bad = 0
        for size in SIZES:
            ink, broken, weak = evaluate(size, CURRENT_SS, CURRENT_THR)
            flag = "OK" if broken == 0 else "FAIL"
            if broken:
                bad += 1
            print("  %2dpx  超采样 x%d 阈值 %-3d  断行 %-3d 有缺口字形 %-3d  [%s]"
                  % (size, CURRENT_SS, CURRENT_THR, broken, weak, flag))
        print("")
        if bad:
            print("[FAIL] %d 个字号出现断笔 —— 检查 tools/build_fonts.py 的"
                  " SUPERSAMPLE / BINARIZE_THRESHOLD" % bad)
            return 1
        print("[ OK ] 当前栅格化策略下，全部字号 0 断笔")
        return 0

    print("样例 %d 个常用汉字；判据：断行 = 字形中间出现整行空白（笔画被横切）"
          % len(SAMPLES))
    print("")
    print("%-5s %-4s %-5s %9s %8s %12s" %
          ("size", "ss", "thr", "ink", "断行", "有缺口字形"))
    for size in SIZES:
        for ss in (1, 2, 3):
            for thr in (64, 96, 128, 160, 192):
                ink, broken, weak = evaluate(size, ss, thr)
                mark = "   <-- 当前" if (ss == CURRENT_SS and thr == CURRENT_THR) else ""
                print("%-5d %-4d %-5d %9d %8d %12d%s"
                      % (size, ss, thr, ink, broken, weak, mark))
        print("")

    print("选择依据：断笔数是硬指标，必须为 0；同为 0 时墨量更少者更「轻」（更贴近原字形）。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
