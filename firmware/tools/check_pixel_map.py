#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
check_pixel_map.py — 校验 ST7305 帧缓冲映射公式（bsp_display_cell_index）。

为什么需要这个：
    "字节里 8 个 bit 怎么排" 是全工程最贵的一处知识 —— 它不能从
    ST7305 datasheet 直接读出来（datasheet 7.2.3 只给寻址窗口，不给
    字节内像素形状），只能靠官方驱动实测。一旦改公式，出错的现象是
    "文字被涂抹/重影"而不是崩溃，非常容易带病发布。

    这个脚本把 C 侧公式在电脑上原样跑一遍，用**穷举**证明它仍然是双射：
    400x300 = 120000 个像素必须恰好一一对应 15000 字节 x 8 bit。
    只要有一处重叠或越界，脚本立刻报错。

    公式本体是官方 `InitLandscapeLUT()`（见 bsp_display.h 的说明）。
    与官方逐点的一致性由 check_against_official.py 负责核对；
    本脚本只负责"它自己是不是一个合法的双射"。

用法：
    python tools/check_pixel_map.py          # 校验，失败返回 1

同时会打印一个字节块内的位序，便于和 bsp_display.h 的注释对照。
"""

from __future__ import annotations

import os
import re
import sys

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)
HEADER = os.path.join(PROJECT_DIR, "components", "bsp", "include", "bsp_display.h")


def read_const(name: str, default: int) -> int:
    """从 bsp_display.h 读一个 #define 数值，读不到就用默认值。

    这样常量改了脚本会自动跟上，不会出现"脚本和驱动各说各话"。
    """
    try:
        txt = open(HEADER, encoding="utf-8", errors="replace").read()
    except OSError:
        return default
    m = re.search(r"#define\s+%s\s+(\d+)\b" % re.escape(name), txt)
    return int(m.group(1)) if m else default


RLCD_W = read_const("RLCD_W", 400)
RLCD_H = read_const("RLCD_H", 300)
RLCD_FB_SIZE = (RLCD_W * RLCD_H) // 8
CELL_W = read_const("RLCD_CELL_W", 2)
CELL_H = read_const("RLCD_CELL_H", 4)
H4 = RLCD_H // CELL_H            # 75：每个单元列的单元行数（stride）

# 行序开关（见 Kconfig 的 RLCD_PIXEL_MAP）
sdk = os.path.join(PROJECT_DIR, "sdkconfig")
ROW_INVERTED_DEFAULT = True
if os.path.exists(sdk):
    s = open(sdk, encoding="utf-8", errors="replace").read()
    if "CONFIG_RLCD_PIXEL_MAP_ROW_NORMAL=y" in s:
        ROW_INVERTED_DEFAULT = False


def cell_index(x: int, y: int, row_inverted: bool = True):
    """与 bsp_display.c 的 bsp_display_cell_index() 逐行对应。

    官方 InitLandscapeLUT():
        inv_y   = 299 - y
        idx     = (x / 2) * 75 + inv_y / 4
        mask    = 1 << (7 - (2 * (inv_y % 4) + (x % 2)))

    row_inverted=False 时改用自顶向下的行序（仅用于确认默认值是对的）。
    """
    row_line = (RLCD_H - 1 - y) if row_inverted else y
    byte_x = x // CELL_W
    block_y = row_line // CELL_H
    local_x = x % CELL_W
    local_y = row_line % CELL_H
    idx = byte_x * H4 + block_y
    mask = 1 << (7 - (local_y * CELL_W + local_x))
    return idx, mask


def verify(row_inverted: bool) -> None:
    owners: dict[tuple[int, int], tuple[int, int]] = {}
    for y in range(RLCD_H):
        for x in range(RLCD_W):
            idx, mask = cell_index(x, y, row_inverted)
            if not (0 <= idx < RLCD_FB_SIZE):
                raise AssertionError(f"越界: ({x},{y}) -> 字节 {idx}")
            key = (idx, mask)
            if key in owners:
                raise AssertionError(
                    f"碰撞: 字节 {idx} 位 {mask.bit_length()-1} 被 "
                    f"{owners[key]} 和 ({x},{y}) 同时占用"
                )
            owners[key] = (x, y)

    if len(owners) != RLCD_W * RLCD_H:
        raise AssertionError(f"只用到 {len(owners)} 个 bit，应为 {RLCD_W*RLCD_H}")

    used_bytes = {i for (i, _) in owners}
    if len(used_bytes) != RLCD_FB_SIZE:
        raise AssertionError(f"只用到 {len(used_bytes)} 个字节，应为 {RLCD_FB_SIZE}")

    # 每个字节必须被 8 个像素完整占满（8 个 bit 各一次）
    per_byte: dict[int, list[int]] = {}
    for (i, m) in owners:
        per_byte.setdefault(i, []).append(m.bit_length() - 1)
    for b, bits in per_byte.items():
        if sorted(bits) != list(range(8)):
            raise AssertionError(f"字节 {b} 的位分布异常: {sorted(bits)}")


def main() -> int:
    order = [(True, "ROW_INVERTED（官方原式，默认）"), (False, "ROW_NORMAL（对照开关）")]
    if not ROW_INVERTED_DEFAULT:
        order.reverse()
    for inverted, tag in order:
        try:
            verify(inverted)
        except AssertionError as exc:
            print(f"[FAIL] {tag}: {exc}")
            return 1
        print(f"[ OK ] {tag}: 双射成立，{RLCD_W*RLCD_H} 像素 -> "
              f"{RLCD_FB_SIZE} 字节，无重叠、无越界")

    if not ROW_INVERTED_DEFAULT:
        print("[WARN] sdkconfig 选的是 ROW_NORMAL —— 屏幕内容应当是上下颠倒的对照状态")

    cols = {x // CELL_W for x in range(RLCD_W)}
    rows = {(RLCD_H - 1 - y) // CELL_H for y in range(RLCD_H)}
    print(f"[ OK ] 字节网格: {len(cols)} 个单元列 x {len(rows)} 个单元行 = "
          f"{len(cols)*len(rows)} 字节（应为 {RLCD_FB_SIZE}）")

    print("\n一个字节块内的位序（应为 bit7/6 = 最上面一行）:")
    for local_y in range(CELL_H - 1, -1, -1):
        y = RLCD_H - 1 - local_y
        cells = []
        for local_x in range(CELL_W):
            _, mask = cell_index(local_x, y)
            cells.append(f"列{local_x}->bit{mask.bit_length()-1}")
        print(f"    自底向上第{local_y}行: " + "  ".join(cells))
    print("    应与 bsp_display.h 一致：")
    print("      bit7 bit6 | bit5 bit4 | bit3 bit2 | bit1 bit0")
    print("       顶右 顶左 |  2右  2左  |  3右  3左  |  底右 底左")
    print("    （bit 越大越靠上；同一行内 左列占偶数位）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
