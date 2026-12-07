#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
fb_to_png.py — 把设备 dump 出来的 15000 字节帧缓冲还原成 400x300 位图。

公式与 components/bsp/bsp_display.c 的 bsp_display_cell_index() 一致，
也就是微雪官方 InitLandscapeLUT() 的原式：

    inv_y   = 299 - y
    idx     = (x / 2) * 75 + inv_y / 4
    bit     = 7 - (2 * (inv_y % 4) + (x % 2))

极性：位 = 1 是留白（白），位 = 0 是出墨（黑）。

用法：
    python tools/fb_to_png.py <dump.log> [out.png]

dump.log 里应有 `FBH <偏移> <64位十六进制>` 形式的行（`bsp_lvgl.c` 早期版本
在 `CONFIG_RLCD_TEXT_PROBE` 诊断模式下会打印它；该开关在显示层重构时
随探针代码一并删除，现在需要临时加回这段 dump 才能用本脚本）。
"""

import os
import re
import sys

from PIL import Image

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)

W, H = 400, 300
H4 = H // 4          # 75：每个单元列的单元行数


def read_cell_w() -> int:
    """从 bsp_display.h 读 RLCD_CELL_W（改常量时这里自动跟上）。"""
    path = os.path.join(PROJECT_DIR, "components", "bsp", "include", "bsp_display.h")
    try:
        txt = open(path, encoding="utf-8", errors="replace").read()
    except OSError:
        return 2
    m = re.search(r"#define\s+RLCD_CELL_W\s+(\d+)", txt)
    return int(m.group(1)) if m else 2


def cell(x: int, y: int):
    """返回 (字节下标, 位号)。"""
    inv_y = H - 1 - y
    idx = (x // 2) * H4 + (inv_y // 4)
    bit = 7 - ((inv_y % 4) * 2 + (x % 2))
    return idx, bit


def main(argv) -> int:
    if len(argv) < 2:
        print(__doc__)
        return 2

    raw = open(argv[1], encoding="utf-8", errors="replace").read()

    chunks = {}
    for m in re.finditer(r"FBH (\d+) ([0-9A-Fa-f]{64})", raw):
        chunks[int(m.group(1))] = bytes.fromhex(m.group(2))

    if not chunks:
        print("没有找到 FBH 数据（需要先打开 CONFIG_RLCD_TEXT_PROBE）")
        return 1

    fb = bytearray(15000)
    for off, data in chunks.items():
        fb[off:off + len(data)] = data
    print("帧缓冲字节数: %d" % len(fb))
    print("非 0 字节数: %d / 15000  (位 1 = 白，所以全 0 = 全黑屏)" % sum(1 for b in fb if b))

    # 按驱动公式还原
    im = Image.new("L", (W, H), 255)
    px = im.load()
    for y in range(H):
        for x in range(W):
            idx, bit = cell(x, y)
            px[x, y] = 255 if ((fb[idx] >> bit) & 1) else 0

    out = argv[2] if len(argv) > 2 else os.path.join("docs", "fb_from_device.png")
    im.save(out)
    print("->", out)

    # 对照：按"朴素线性 1bpp 位图"（每行 50 字节、MSB 在左）还原一份。
    # 若两张图不同，说明面板不是这么读的、映射确实有影响。
    im2 = Image.new("L", (W, H), 255)
    p2 = im2.load()
    for y in range(H):
        for x in range(W):
            i = (y * W + x) // 8
            b = 7 - (x % 8)
            p2[x, y] = 255 if ((fb[i] >> b) & 1) else 0
    out2 = out.replace(".png", "_linear.png")
    im2.save(out2)
    print("->", out2)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
