#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
check_build_stamp.py — 打印"当前源码编译时刻"对应的版本戳图案（图案 8）。

用途：
    这一轮排查里反复出现"改了代码、照片没变"，而照片无法区分
    「新固件没烧进去」和「烧进去了但代码是错的」。图案 8 让屏幕自己
    报出版本：顶部一条全宽横条 + 下面 23 个等距方块。

    本脚本从 tools/build_stamp 或命令行给出的 __TIME__ 算出期望图案，
    你再和屏幕照片上数出来的格子对照，就能确定设备跑的是哪一版。

用法：
    python tools/check_build_stamp.py                 # 用当前时间当示例
    python tools/check_build_stamp.py 21:43:22        # 指定编译时刻
    python tools/check_build_stamp.py --from-build    # 从最近构建的 .bin 猜
"""

from __future__ import annotations

import argparse
import os
import re
import sys
import time

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)

CELLS = 23
FIRST_X = 8
PITCH = 16


def stamp_bits(hh: int, mm: int, ss: int) -> list:
    ver = ((hh * 60 + mm) * 60 + ss) & 0x3FFFFF
    return [True] + [bool((ver >> (22 - i)) & 1) for i in range(1, CELLS)]


def draw_ascii(bits: list) -> str:
    """画成屏幕示意（顶部全宽横条 + 23 格），便于和照片逐格对照。

    屏幕宽 400 设计像素；这里用 100 个 ASCII 列表示（1 列 = 4 设计像素）。
    刻度条第 i 格在 x = 8 + i*16，宽 4。
    """
    W = 100
    bar = ["."] * W
    for i, on in enumerate(bits):
        if not on:
            continue
        col = (FIRST_X + i * PITCH) // 4
        if 0 <= col < W:
            bar[col] = "#"

    lines = [
        "        0         1         2         3         4         5",
        "        0123456789012345678901234567890123456789012345678901234",
        "",
        "  y=20  " + "=" * W,
        "        ^ 顶部全宽横条：应横跨整个屏幕宽度",
        "",
        "  y=120 " + "".join(bar),
        "        ^ 版本条：23 个 4x4 方块，间距 16（每 4 个像素=1 列）",
        "",
        "  亮格清单: " + ", ".join(str(i) for i, b in enumerate(bits) if b),
    ]
    return "\n".join(lines)


def from_build() -> str:
    """从最近构建的 ELF 里读 app_desc 的时间字符串（尽力而为）。"""
    candidates = [
        os.path.join(PROJECT_DIR, "build", "esp32_rlcd_assistant.elf"),
        os.path.join(PROJECT_DIR, "build", "esp32_rlcd_assistant.bin"),
    ]
    for p in candidates:
        if not os.path.exists(p):
            continue
        data = open(p, "rb").read()
        m = re.search(rb"(\d\d):(\d\d):(\d\d)", data)
        if m:
            return m.group(0).decode()
    return ""


def main() -> int:
    ap = argparse.ArgumentParser(description="打印版本戳图案")
    ap.add_argument("time", nargs="?", help="__TIME__ 形式，如 21:43:22")
    ap.add_argument("--from-build", action="store_true",
                    help="从 build/ 里的固件猜编译时刻")
    args = ap.parse_args()

    t = args.time
    if not t and args.from_build:
        t = from_build()
        if not t:
            print("未能从 build/ 中读到时间串")
    if not t:
        t = time.strftime("%H:%M:%S")
        print("（未指定时刻，用当前时间做示例）")

    try:
        hh, mm, ss = (int(x) for x in t.split(":"))
    except ValueError:
        return int(bool(sys.stderr.write("时刻格式应为 hh:mm:ss\n")))

    ver = (hh * 60 + mm) * 60 + ss
    print("编译时刻 __TIME__ = %02d:%02d:%02d" % (hh, mm, ss))
    print("版本号 ver = hh*3600+mm*60+ss = %d (22 位内: %d)"
          % (ver, ver & 0x3FFFFF))
    print("")
    bits = stamp_bits(hh, mm, ss)
    print(draw_ascii(bits))
    print("")
    print("屏幕上的期望（图案 8）：")
    print("  1. 顶部有一条 400 设计像素宽的全宽横条；")
    print("  2. 下面 23 个 4x4 方块，间距 16 设计像素；")
    print("  3. 第 0 格必须亮（起点参照），其余按上面的图案。")
    print("")
    print("亮格清单:", ", ".join(str(i) for i, b in enumerate(bits) if b))
    return 0


if __name__ == "__main__":
    sys.exit(main())
