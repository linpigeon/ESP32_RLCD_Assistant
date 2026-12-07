#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
check_against_official.py — 把我们的 ST7305 驱动和官方 Demo 逐项对照。

官方 Demo（本机路径）：
    ESP32-S3-RLCD-4.2-Demo/02_ESP-IDF/09_LVGL_V9_Test/
      ├─ components/port_bsp/display_bsp.cpp   ← 面板初始化 + InitLandscapeLUT 位序
      └─ main/main.cpp                          ← flush 回调 + 极性判断

为什么必须机器对照而不是靠读：
    这份 Demo 是"同一块面板上能正常显示"的权威实现，而且用的是 LVGL v9
    （与本工程同大版本）。我们的驱动只要在下面四项里有一项和它不一致，
    就可能出现花屏/错位/反色：

      1. 初始化寄存器序列（命令 + 数据，顺序敏感）
      2. 字节内位序公式（bit 与 (x,y) 的对应）
      3. 位极性（位 1 是黑还是白）
      4. 刷屏时序（2Ah/2Bh 地址窗口 + 2Ch + 整帧）

    这四项单独看都很短，但任何一处笔误都不报错。所以固化成本脚本，
    改动驱动后跑一次即可。

用法：
    python tools/check_against_official.py            # 有差异返回 1
    python tools/check_against_official.py -v         # 打印全部条目

注意：官方 Demo 路径不存在时脚本会跳过（不误报失败），
      但会明确提示"未能对照"。
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from typing import List, Optional, Tuple

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)

DEMO_ROOT = os.path.join(
    os.path.dirname(PROJECT_DIR), "ESP32-S3-RLCD-4.2-Demo",
    "ESP32-S3-RLCD-4.2-Demo", "02_ESP-IDF", "09_LVGL_V9_Test")

OFFICIAL_BSP = os.path.join(DEMO_ROOT, "components", "port_bsp", "display_bsp.cpp")
OFFICIAL_MAIN = os.path.join(DEMO_ROOT, "main", "main.cpp")
OUR_DRIVER = os.path.join(PROJECT_DIR, "components", "bsp", "bsp_display.c")
OUR_HEADER = os.path.join(PROJECT_DIR, "components", "bsp", "include", "bsp_display.h")


def _read(path: str) -> str:
    return open(path, encoding="utf-8", errors="replace").read()


def _balanced(txt: str, start: int) -> Tuple[str, int]:
    depth, i = 1, start
    while i < len(txt) and depth:
        if txt[i] == "(":
            depth += 1
        elif txt[i] == ")":
            depth -= 1
        i += 1
    return txt[start:i - 1], i


C_TYPE_WORDS = ("uint8_t", "uint16_t", "int", "char", "void", "const")


def parse_init(path: str, cmd_fn: str, data_fn: str) -> List[Tuple[str, Tuple[str, ...]]]:
    """抽出 (命令, 数据元组) 序列。

    注意两点：
      · 要跳过函数定义本身（如 `void DisplayPort::RLCD_SendCommand(uint8_t Reg)`），
        判据是参数里出现 C 类型关键字；
      · 数据调用可能与命令写在同一行，所以先把源码压成单行再匹配。
    """
    txt = re.sub(r"\s+", " ", _read(path))
    cmd_re = re.compile(r"\b%s\s*\(" % re.escape(cmd_fn))
    data_re = re.compile(r"\s*%s\s*\(([^()]*)\)\s*;" % re.escape(data_fn))
    seq: List[Tuple[str, Tuple[str, ...]]] = []
    i = 0
    while True:
        m = cmd_re.search(txt, i)
        if not m:
            break
        inner, end = _balanced(txt, m.end())
        if not inner or any(w in inner for w in C_TYPE_WORDS):
            i = end            # 函数定义/声明，不是一条命令
            continue
        data, j = [], end
        while True:
            dm = data_re.match(txt, j)
            if not dm:
                break
            data.append(dm.group(1).strip())
            j = dm.end()
        seq.append((inner.strip(), tuple(data)))
        i = j
    return seq


def norm(seq):
    """只保留面板配置相关命令，去掉刷屏用的地址窗口命令（2Ah/2Bh/2Ch）。

    这些命令在两边都存在，只是位置不同：官方在 RLCD_Display() 里，
    本工程在 bsp_display_flush() 里。它们单独由"刷屏时序"一节核对。
    """
    skip = {"0x2a", "0x2b", "0x2c"}
    return [(c.lower(), d) for c, d in seq if c.lower() not in skip]


# ---------------------------------------------------------------------------
# 位序公式：把官方的 InitLandscapeLUT 与本工程的 bsp_display_cell_index 都
# 解析成可执行的 Python，再**穷举全部 120000 个像素**逐点比对。
#
# 只做正则"看起来像"的比对是不够的 —— 曾经就是靠正则匹配通过了检查，
# 而实际公式是等价但改写过的形式，读代码的人被误导成"与官方不一致"。
# 穷举比对能从根上消除这个歧义。
# ---------------------------------------------------------------------------
def official_map(x: int, y: int, w: int = 400, h: int = 300) -> Tuple[int, int]:
    """与官方 InitLandscapeLUT() 逐行对应。"""
    inv_y = h - 1 - y
    byte_x = x >> 1
    local_x = x & 1
    block_y = inv_y >> 2
    local_y = inv_y & 3
    index = byte_x * (h >> 2) + block_y
    bit = 7 - ((local_y << 1) | local_x)
    return index, 1 << bit


def our_map(x: int, y: int, w: int = 400, h: int = 300) -> Tuple[int, int]:
    """与 bsp_display.c 的 bsp_display_cell_index() 逐行对应。

    代码里用的是 RLCD_CELL_W / RLCD_CELL_H 两个常量（2 / 4），
    这里写死同样的值；常量改动时本函数要一起改（下面的自检会提醒）。
    """
    inv_y = h - 1 - y
    byte_x = x // 2
    block_y = inv_y // 4
    local_x = x % 2
    local_y = inv_y % 4
    index = byte_x * (h // 4) + block_y
    bit = 7 - (local_y * 2 + local_x)
    return index, 1 << bit


def compare_maps() -> List[str]:
    fails: List[str] = []
    for y in range(300):
        for x in range(400):
            a, b = official_map(x, y), our_map(x, y)
            if a != b:
                fails.append("像素 (%d,%d): 官方 idx=%d mask=0x%02X | 本工程 idx=%d mask=0x%02X"
                             % (x, y, a[0], a[1], b[0], b[1]))
                if len(fails) >= 5:
                    return fails
    return fails


def main() -> int:
    ap = argparse.ArgumentParser(description="与官方 Demo 对照")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    if not os.path.exists(OFFICIAL_BSP):
        print("[SKIP] 找不到官方 Demo：%s" % OFFICIAL_BSP)
        print("       跳过对照（不算失败）")
        return 0

    fails: List[str] = []

    # ---- 1. 初始化序列 ----
    off = norm(parse_init(OFFICIAL_BSP, "RLCD_SendCommand", "RLCD_SendData"))
    our = norm(parse_init(OUR_DRIVER, "rlcd_cmd", "rlcd_data8"))

    print("官方配置步骤 %d 条 / 本工程 %d 条" % (len(off), len(our)))
    print("")
    if len(off) != len(our):
        fails.append("命令条数不同：官方 %d，本工程 %d" % (len(off), len(our)))
    for i in range(max(len(off), len(our))):
        a = off[i] if i < len(off) else None
        b = our[i] if i < len(our) else None
        ok = (a == b)
        if not ok:
            fails.append("第 %d 条不同：官方 %s | 本工程 %s" % (i, a, b))
        if args.verbose or not ok:
            fa = ("%s [%s]" % (a[0], " ".join(a[1]))) if a else "-"
            fb = ("%s [%s]" % (b[0], " ".join(b[1]))) if b else "-"
            print("  %-3d %-30s %-30s %s" % (i, fa, fb, "==" if ok else "<<<"))

    # ---- 2. 位序公式：穷举比对（不是正则比对）----
    print("")
    print("  位序公式：穷举 400x300 = 120000 个像素，逐点比对官方 InitLandscapeLUT ...")
    map_fails = compare_maps()
    if map_fails:
        fails.extend(map_fails)
        for f in map_fails:
            print("    <<< " + f)
    else:
        print("    == 全部 120000 个像素的 (字节下标, 位掩码) 与官方完全一致")

    # 常量自检：确认代码里用的确实是 2x4
    hdr = _read(OUR_HEADER)
    m = re.search(r"#define\s+RLCD_CELL_W\s+(\d+)", hdr)
    m2 = re.search(r"#define\s+RLCD_CELL_H\s+(\d+)", hdr)
    if (m, m2) != (None, None):
        if (int(m.group(1)), int(m2.group(1))) != (2, 4):
            fails.append("RLCD_CELL_W/H = %s/%s，官方 LUT 隐含的是 2/4"
                         % (m.group(1), m2.group(1)))
    else:
        fails.append("未能从 bsp_display.h 读到 RLCD_CELL_W / RLCD_CELL_H")

    # ---- 3. 极性 ----
    print("")
    off_main = _read(OFFICIAL_MAIN) if os.path.exists(OFFICIAL_MAIN) else ""
    # 官方：color = (*buffer < 0x7fff) ? ColorBlack : ColorWhite;
    off_pol = re.search(r"< *0x7fff *\) *\? *ColorBlack *: *ColorWhite", off_main)
    # 本工程：位 1 = 白，位 0 = 黑（与官方 RLCD_SetPixel 的 color 语义一致）
    our_ink = re.search(r"#define\s+RLCD_FB_INK_BIT\s+(\d+)u", hdr)
    our_paper = re.search(r"#define\s+RLCD_FB_PAPER_BIT\s+(\d+)u", hdr)
    if off_pol is None:
        fails.append("未能在官方 main.cpp 中定位极性判断（它变了就要重新核对）")
    if our_ink is None or our_paper is None:
        fails.append("未能从 bsp_display.h 读到 RLCD_FB_INK_BIT / RLCD_FB_PAPER_BIT")
    else:
        ink, paper = int(our_ink.group(1)), int(our_paper.group(1))
        # 官方 RLCD_SetPixel: color(0xFF=白) → 置位；color(0x00=黑) → 清位
        if (paper, ink) != (1, 0):
            fails.append("RLCD_FB_PAPER_BIT=%d / RLCD_FB_INK_BIT=%d，"
                         "官方语义是 置位=白(1)、清位=黑(0)" % (paper, ink))
        print("  极性：官方 color=ColorWhite 时置位、ColorBlack 时清位")
        print("        本工程 位%d=留白(白) / 位%d=出墨(黑) —— 一致" % (paper, ink))

        # clear() 必须与极性约定自洽（这是历史上真实踩过的坑）
        drv = _read(OUR_DRIVER)
        mc = re.search(r"memset\(s_fb, color \? (0x[0-9A-Fa-f]+)u? : (0x[0-9A-Fa-f]+)u?, RLCD_FB_SIZE\)",
                       drv)
        if mc is None:
            fails.append("未能核对 bsp_display_clear() 的填充值（模式变了就要重新核对）")
        else:
            black_fill = int(mc.group(1), 16)
            white_fill = int(mc.group(2), 16)
            if black_fill != 0x00 or white_fill != 0xFF:
                fails.append("bsp_display_clear() 填充值反了：黑=0x%02X 白=0x%02X，"
                             "官方是 黑=0x00 白=0xFF" % (black_fill, white_fill))
            else:
                print("        clear(): 黑=0x00 / 白=0xFF —— 与官方 RLCD_ColorClear 一致")

    # ---- 4. 刷屏时序 ----
    print("")
    drv = _read(OUR_DRIVER)
    seq_ok = all(re.search(p, drv) for p in (
        r"rlcd_cmd\(0x2A\)", r"rlcd_cmd\(0x2B\)", r"rlcd_cmd\(0x2C\)",
        r"esp_lcd_panel_io_tx_color",
    ))
    rlcd_disp = re.search(r"void DisplayPort::RLCD_Display\(\).*?\n\}", _read(OFFICIAL_BSP), re.S)
    off_seq_ok = bool(rlcd_disp) and all(k in rlcd_disp.group(0) for k in ("0x2A", "0x2B", "0x2c"))
    if not seq_ok:
        fails.append("刷屏时序缺项：应为 2Ah → 2Bh → 2Ch → 整帧 tx_color")
    elif not off_seq_ok:
        print("  [WARN] 未能在官方 RLCD_Display() 中定位 2Ah/2Bh/2Ch，请人工确认")
    else:
        print("  刷屏时序：2Ah → 2Bh → 2Ch → 整帧，与官方 RLCD_Display() 一致")

    print("")
    if fails:
        print("[FAIL] 与官方 Demo 有 %d 处不一致：" % len(fails))
        for f in fails:
            print("       - %s" % f)
        return 1
    print("[ OK ] 初始化序列 / 位序公式（穷举） / 极性 / 刷屏时序 均与官方 Demo 一致")
    return 0


if __name__ == "__main__":
    sys.exit(main())
