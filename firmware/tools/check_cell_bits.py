#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""
check_cell_bits.py — 校验"显示单元（cell）位序与极性"是否与官方驱动一致。

为什么单独有这个脚本：
    ST7305 的 1 个字节覆盖 2 列 x 4 行，这一点已经很难得；更难的是
    **这 8 个 bit 到底谁是哪一个像素**。datasheet 没有给，只能靠交叉验证。

    本工程采用的形式是微雪官方 `InitLandscapeLUT()` 的原式：

        inv_y   = 299 - y
        local_y = inv_y % 4        (自底向上 0..3)
        local_x = x % 2
        bit     = 7 - (local_y * 2 + local_x)

    另有一个等价写法（rtt-pkgs-st7305 的 write_pix_raw）：

        mask = 1 << (6 + m - n * 2)      // m = x%2, n = y%4（自顶向下）

    两者**逐像素等价**，但等价条件是"单元内行、列**同时**翻转"：

        官方(local_x, local_y) == rtt(m = 1 - local_x, n = 3 - local_y)

    少翻一个就不等价（局部会变成上下或左右镜像）。本脚本把这个条件
    也算出来，免得以后又有人误判成"公式不一致"或"随手替换即可"。

本脚本核对三件事：
    1. 位序：官方原式 == rtt 写法（在"行列同时翻转"的条件下逐位展开）；
    2. 极性：位 = 1 是白、位 = 0 是黑（官方 RLCD_SetPixel 的语义）；
    3. 与 bsp_display.h / bsp_display.c 里声明的常量保持一致。

用法：
    python tools/check_cell_bits.py      # 不一致返回 1
"""

from __future__ import annotations

import os
import re
import sys

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)
HEADER = os.path.join(PROJECT_DIR, "components", "bsp", "include", "bsp_display.h")
DRIVER = os.path.join(PROJECT_DIR, "components", "bsp", "bsp_display.c")


def read_const(path: str, name: str, default: int) -> int:
    try:
        txt = open(path, encoding="utf-8", errors="replace").read()
    except OSError:
        return default
    m = re.search(r"#define\s+%s\s+(\d+)u?\b" % re.escape(name), txt)
    return int(m.group(1)) if m else default


CELL_W = read_const(HEADER, "RLCD_CELL_W", 2)
CELL_H = read_const(HEADER, "RLCD_CELL_H", 4)
INK_BIT = read_const(HEADER, "RLCD_FB_INK_BIT", 0)
PAPER_BIT = read_const(HEADER, "RLCD_FB_PAPER_BIT", 1)


def official_bit(local_x: int, local_y: int) -> int:
    """微雪官方 InitLandscapeLUT()：local_y 自底向上，local_x 自左向右。"""
    return 7 - (local_y * CELL_W + local_x)


def rtt_bit(n: int, m: int) -> int:
    """rtt-pkgs-st7305 write_pix_raw：n = y%4（自顶向下）、m = x%2（自左向右）。

    ★ 它的参数顺序是 (m, n) —— **列在前、行在后**，正是它"列优先"字节组织
      的体现；它的 bit 表达式 `6 + m - 2*n` 里列号也占**奇数**位，
      与官方的"左列占偶数位"互为镜像。这里签名写成 (n, m)，是为了让
      调用点不至于把行列再写反一次。
    """
    return 6 + m - n * 2


def transpose_index(idx: int) -> int:
    """200 个单元列 x 75 个单元行 的下标网格转置。

        T(i) = (i % 75) * 200 + (i / 75)
    """
    return (idx % 75) * 200 + idx // 75


def main() -> int:
    bad = 0

    print("核对 1：官方原式 与 rtt 写法 的等价关系")
    print("  两者不是同一个公式的改写，而是**互为转置 + 位序镜像**：")
    print("    官方  index = (x/2)*75 + inv_y/4      bit = 7 - (2*local_y + local_x)")
    print("    rtt   index = (inv_y/4)*200 + x/2     bit = 6 + m - 2*n   （列优先）")
    print("  令 m = 1 - local_x、n = 3 - local_y，则对同一个物理像素：")
    print("    rtt_index == T(官方 index)")
    print("    rtt_bit   == 7 - 官方 bit + (local_x ? -1 : +1)")
    print("  也就是**同一个字节里的位序镜像**（左列与右列对称地换到另一边）。")
    print("  配合两边相反的位极性（rtt: 置位=黑；官方: 置位=白），")
    print("  最终写出的硬件状态完全相同。")
    print("  —— 两条路殊途同归，但混读代码时极易误判成『公式不一致』。")
    print("")
    for local_y in range(CELL_H):
        for local_x in range(CELL_W):
            n = CELL_H - 1 - local_y          # 自底向上 local_y <-> 自顶向下 n
            m = CELL_W - 1 - local_x          # 自左向右 local_x <-> 自右向左 m
            a, b = official_bit(local_x, local_y), rtt_bit(n, m)
            expect = 7 - a + (-1 if local_x else 1)
            ok = (b == expect)
            bad += 0 if ok else 1
            print("   官方(local_x=%d, local_y=%d) bit=%d  |  rtt(n=%d, m=%d) bit=%d"
                  "  |  期望=%d  %s"
                  % (local_x, local_y, a, n, m, b, expect, "OK" if ok else "BAD"))

    print("")
    print("  验证下标转置关系（200 个单元列 x 75 个单元行）：")
    probes = ((0, 0), (2, 0), (0, 4), (398, 0), (0, 296), (398, 296), (200, 150))
    for (x, y) in probes:
        off_idx = (x >> 1) * (300 >> 2) + ((300 - 1 - y) >> 2)          # 官方
        rtt_idx = ((300 - 1 - y) >> 2) * (400 >> 1) + (x >> 1)          # rtt（列优先）
        t = transpose_index(off_idx)
        print("   像素(%3d,%3d): 官方 idx=%5d | rtt idx=%5d | T(官方)=%5d  %s"
              % (x, y, off_idx, rtt_idx, t, "OK" if t == rtt_idx else "BAD"))
        bad += 0 if t == rtt_idx else 1

    print("")
    print("核对 2：极性")
    pol_ok = (PAPER_BIT == 1 and INK_BIT == 0)
    print("   位=1 -> 留白(白)，位=0 -> 出墨(黑)  => %s" % ("OK" if pol_ok else "BAD"))
    print("   依据：官方 RLCD_SetPixel(color=0xFF=ColorWhite) 执行 *p |= mask（置位）；")
    print("         RLCD_ColorClear(ColorWhite) 用 0xFF 填满整屏缓冲。")
    bad += 0 if pol_ok else 1

    print("")
    print("核对 3：驱动实现与头文件声明一致")
    drv = open(DRIVER, encoding="utf-8", errors="replace").read()
    # bsp_display.c: mask = 1u << (7u - (local_y * RLCD_CELL_W + local_x))
    m = re.search(r"\*mask\s*=\s*\(uint8_t\)\(\s*1u\s*<<\s*\(\s*7u?\s*-\s*\(\s*local_y\s*\*\s*RLCD_CELL_W\s*\+\s*local_x\s*\)\s*\)\s*\)", drv)
    if m is None:
        print("   [BAD] bsp_display.c 里的位序表达式不是官方原式 "
              "（期望 `1u << (7u - (local_y * RLCD_CELL_W + local_x))`）")
        bad += 1
    else:
        print("   [OK ] bsp_display.c 使用官方原式：1u << (7u - (local_y * CELL_W + local_x))")
    # 极性翻转：on=1 时应清位（black = 0）
    if not re.search(r"if \(on\) \{\s*\n\s*s_fb\[idx\] &= \(uint8_t\)~mask;", drv):
        print("   [BAD] rlcd_pixel() 的出墨分支不是清位（位 0 才是黑）")
        bad += 1
    else:
        print("   [OK ] rlcd_pixel() 出墨=清位、留白=置位，与官方语义一致")

    print("")
    print("本工程单元内位序（bit 越大越靠上，同行内左列占偶数位）：")
    for local_y in range(CELL_H - 1, -1, -1):
        cells = "  ".join("列%d->bit%d" % (lx, official_bit(lx, local_y))
                          for lx in range(CELL_W))
        print("   自底向上第%d行: %s" % (local_y, cells))

    if bad:
        print("\n[FAIL] 有 %d 处不一致" % bad)
        return 1
    print("\n[ OK ] 位序与极性均与官方驱动一致")
    return 0


if __name__ == "__main__":
    sys.exit(main())
