#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
sim_pipeline.py — 在电脑上完整模拟固件的显示管线，用于定位显示异常。

为什么需要它：
    屏幕上出现"涂抹/重影"时，可能是三个环节之一出错：
      1. LVGL 渲染出的 8bpp 灰度（我们无法在电脑上完全复现）
      2. 移植层的 8bpp → 1bpp 抖动
      3. 像素索引映射（帧缓冲字节/bit → 屏幕坐标）
    这个脚本把 (2)(3) 两部分用与固件**完全相同的代码**在电脑上跑一遍，
    再按几种"面板解读方式"把帧缓冲反解成图像。

    如果模拟结果与屏幕现象一致 → 问题在 (2) 或 (3)；
    如果模拟结果正常而屏幕不对 → 问题在硬件/SPI 层或 LVGL 渲染。

用法：
    python tools/sim_pipeline.py                 # 用内置测试图案
    python tools/sim_pipeline.py --image x.png   # 用真实图片做输入
"""

from __future__ import annotations

import argparse
import os
import sys

try:
    from PIL import Image, ImageDraw
except ImportError:
    sys.exit("需要 Pillow： python -m pip install pillow")

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)
OUT_DIR = os.path.join(PROJECT_DIR, "docs")

# ---- 与 bsp_display.h 保持一致 -------------------------------------------
RLCD_W = 400
RLCD_H = 300
RLCD_FB_SIZE = 15000
LUMA_INK_THRESHOLD = 128        # 与 bsp_display.c 的 LUMA_INK_THRESHOLD 相同


# ==========================================================================
#  映射公式（与 bsp_display.c 的 bsp_display_cell_index 逐位一致）
#
#  也就是微雪官方 InitLandscapeLUT() 的原式。**不要**换成那个"等价写法"
#  （列优先 + bit = 2*ly + lx）：两者虽然对同一物理像素写出相同硬件状态，
#  但中间的下标与位号都不同，混用会让本脚本与固件"看起来对不上"。
#  等价关系的严格证明见 tools/check_cell_bits.py。
# ==========================================================================
def fb_index_landscape(x: int, y: int):
    """C 侧 bsp_display_cell_index()：每字节 = 2 列 x 4 行。

    返回值是 (字节下标, 位号)。位号与官方 LUT 相同：
        bit = 7 - (2 * (inv_y % 4) + (x % 2))
    """
    H4 = RLCD_H >> 2                      # 75
    inv_y = RLCD_H - 1 - y
    return ((x >> 1) * H4 + (inv_y >> 2),
            7 - (((inv_y & 3) << 1) | (x & 1)))


# ==========================================================================
#  管线：8bpp 灰度 → 阈值 → 帧缓冲
# ==========================================================================
def render_to_fb(luma: list[list[int]], mapfn) -> bytearray:
    """与 bsp_display_write_luma_row() + rlcd_pixel() 一致。

    ★ 极性（与官方 RLCD_SetPixel / RLCD_ColorClear 相同）：
        位 = 1 → 留白（白）      位 = 0 → 出墨（黑）
      所以先整屏填 0xFF（白），再把要出墨的像素**清位**。

    判据与官方 flush 回调同源：官方拿 RGB565 与 0x7fff 比大小，等价于
    取高字节与 0x80 比；这里的输入已经是 8bpp，于是就是 luma < 128。

    这里刻意**不做** Bayer 抖动：12~16px 的中文笔画只有 1~2 像素宽，
    抖动会把抗锯齿边缘打成网点、在笔画上"啃"出洞（本脚本早先的对比图
    就是证据）。硬阈值对小字可读性最好。
    """
    fb = bytearray(b"\xFF" * RLCD_FB_SIZE)      # 先整屏留白（全 1）
    for y in range(RLCD_H):
        row = luma[y]
        for x in range(RLCD_W):
            if row[x] < LUMA_INK_THRESHOLD:
                idx, bit = mapfn(x, y)
                if idx < RLCD_FB_SIZE:
                    fb[idx] &= ~(1 << bit)      # 出墨 = 清位
    return fb


def fb_to_image(fb: bytes, mapfn) -> Image.Image:
    """按某个映射把帧缓冲反解成图像（用于人工核对）。"""
    img = Image.new("L", (RLCD_W, RLCD_H), 255)
    px = img.load()
    for y in range(RLCD_H):
        for x in range(RLCD_W):
            idx, bit = mapfn(x, y)
            if idx < RLCD_FB_SIZE and not ((fb[idx] >> bit) & 1):
                px[x, y] = 0                  # 位 = 0 → 出墨
    return img


# ==========================================================================
#  回归：单遍预取写入路径 == 逐像素写入路径
#
#  bsp_display_write_luma_row() 为了省掉每像素一次坐标换算，做了"预取下一个
#  像素的下标，两像素同字节时合并成一次读改写"的优化。这段逻辑在开发中
#  真的写错过两次（见函数 docstring 里的三条），而**在屏幕上极难看出来**：
#  写错一个位的现象只是"每隔一列或某几行像素错位"，纯色块上完全看不出来。
#
#  所以这里在电脑上把两条路都实现一遍，穷举所有 (x, y, count, 图案) 组合，
#  断言它们写出**逐字节相同**的帧缓冲。
# ==========================================================================
def ref_write_luma_row(fb: bytearray, x: int, y: int, px: list[int], count: int) -> None:
    """参考实现：与 bsp_display.c 的 rlcd_pixel() 逐行对应，一次一个像素。"""
    for i in range(count):
        xx = x + i
        if not (0 <= xx < RLCD_W) or not (0 <= y < RLCD_H):
            continue
        idx, bit = fb_index_landscape(xx, y)
        if px[i] < LUMA_INK_THRESHOLD:
            fb[idx] &= ~(1 << bit)          # 出墨：清位
        else:
            fb[idx] |= (1 << bit)           # 留白：置位


def cell_lookup(x: int, y: int):
    """与 bsp_display.c 的 cell_lookup() 逐行对应：(字节下标, 位掩码, 位号)。"""
    inv_y = RLCD_H - 1 - y
    local_x = x % 2
    local_y = inv_y % 4
    b = 7 - (local_y * 2 + local_x)
    return (x // 2) * (RLCD_H // 4) + inv_y // 4, 1 << b, b


def opt_write_luma_row(fb: bytearray, x: int, y: int, px: list[int], count: int) -> None:
    """优化实现：与 bsp_display.c 的单遍预取循环逐行对应。

    ★ 这个回归测试在开发过程中抓到了三个真实易错点，都记在这里：
      1) **不能**假设"同一行相邻两列必定同字节"。官方 bit 公式里 local_x
         占的是低位：`bit = 7 - (2*(inv_y%4) + x%2)`，于是偶数 x 占奇数位、
         奇数 x 占偶数位；当 `inv_y % 4 == 3` 时，一对相邻像素分属**相邻的
         两个字节**。成对位运算在那三行上会写到隔壁字节去。
         正确做法是只在"两像素字节下标相同"时才合并。
      2) 写进位里的是**帧缓冲位值本身**，位 0 才是黑（官方极性：位 1 = 白）。
         用旧极性（位 1 = 黑）写这段会整片反色。
      3) (字节下标, 位掩码) 必须来自唯一的坐标换算，不要另推公式。
    """
    if not (0 <= y < RLCD_H) or not (0 <= x < RLCD_W):
        return

    b0 = b1 = -1
    m0 = m1 = 0

    i = 0
    while i < count:
        xx = x + i
        if not (0 <= xx < RLCD_W):
            break

        if b0 < 0:
            u0, m0, _ = cell_lookup(xx, y)
            b0 = u0
            if i + 1 < count and 0 <= xx + 1 < RLCD_W:
                u1, m1, _ = cell_lookup(xx + 1, y)
                b1 = u1
            else:
                b1 = -1
            if b0 >= RLCD_FB_SIZE:
                break

        paper0 = 0 if px[i] < LUMA_INK_THRESHOLD else m0

        if b0 == b1 and b0 >= 0:
            paper1 = 0 if px[i + 1] < LUMA_INK_THRESHOLD else m1
            fb[b0] = ((fb[b0] & ~(m0 | m1)) | paper0 | paper1) & 0xFF
            i += 1                          # 下一个像素已处理
            b0 = -1                         # 迫使下轮重新取下标
        else:
            fb[b0] = ((fb[b0] & ~m0) | paper0) & 0xFF
            b0 = b1                         # 预取结果顶上
            m0 = m1
            b1 = -1
        i += 1


def check_pair_writer() -> int:
    """穷举比对两条写入路径。返回不一致的用例数。

    ⚠ 每个用例都必须从**全新的全白帧缓冲**开始：最开始写这个函数时复用了
      两个 bytearray，而映射是双射，前一个用例曾经写成墨的字节不会被后一个
      用例复位 —— 于是报出几千个假失败（而单独跑对同一个用例却是通过的）。
      回归测试自己出错比不写更糟，所以这里显式重建缓冲。
    """
    rng = __import__("random").Random(20260105)
    bad = 0
    total = 0
    # 覆盖：各种起点奇偶性、各种长度（含奇数长度与贴边）、随机图案与全黑/全白
    patterns = [
        ("全黑", lambda n: [0] * n),
        ("全白", lambda n: [255] * n),
        ("恰好阈值(白)", lambda n: [128] * n),
        ("阈值差一(黑)", lambda n: [127] * n),
        ("竖条纹", lambda n: [0 if k % 2 == 0 else 255 for k in range(n)]),
        ("随机", lambda n: [rng.choice([0, 127, 128, 255]) for _ in range(n)]),
    ]
    for y in (0, 1, 2, 3, 4, 149, 296, 297, 298, 299):
        for x in (0, 1, 2, 3, 100, 101, 399 - 5, 399 - 1, 399):
            for n in range(1, 41):
                if x + n > RLCD_W:
                    continue
                for tag, gen in patterns:
                    px = gen(n)
                    a = bytearray(b"\xFF" * RLCD_FB_SIZE)   # 每个用例重新开始
                    b = bytearray(b"\xFF" * RLCD_FB_SIZE)
                    ref_write_luma_row(a, x, y, px, n)
                    opt_write_luma_row(b, x, y, px, n)
                    total += 1
                    if a != b:
                        bad += 1
                        if bad <= 3:
                            diff = [i for i in range(RLCD_FB_SIZE) if a[i] != b[i]]
                            print(f"    <<< 不一致: y={y} x={x} n={n} 图案={tag} "
                                  f"字节 {diff[:4]} ref={a[diff[0]]:#04x} opt={b[diff[0]]:#04x}")
    if bad == 0:
        print(f"[ OK ] 预取写入 == 逐像素写入（{total} 个用例，逐字节相同）")
    else:
        print(f"[FAIL] {bad}/{total} 个用例两条路径结果不同")
    return bad


def fb_to_raw_bitmap(fb: bytes) -> Image.Image:
    """把帧缓冲当成朴素 1bpp 线性位图解读（每行 400/8 = 50 字节）。

    这是另一种可能的"面板解读方式"：如果面板其实是这么读的，
    而固件按别的公式写，就会出现方向/形状异常。
    """
    img = Image.new("L", (RLCD_W, RLCD_H), 255)
    px = img.load()
    for y in range(RLCD_H):
        base = y * 50
        for x in range(RLCD_W):
            b = base + (x >> 3)
            if b < RLCD_FB_SIZE and not ((fb[b] >> (7 - (x & 7))) & 1):
                px[x, y] = 0                  # 位 = 0 → 出墨
    return img


# ==========================================================================
#  测试图案
# ==========================================================================
def make_test_luma() -> list[list[int]]:
    """构造一张 8bpp 灰度测试图：含中文小字、英文、线条、灰阶块。

    重点是把字号做小（12~14px），因为涂抹问题在小字上最明显。
    """
    img = Image.new("L", (RLCD_W, RLCD_H), 255)
    d = ImageDraw.Draw(img)

    font_candidates = [
        r"C:\Windows\Fonts\msyh.ttc",
        r"C:\Windows\Fonts\simhei.ttf",
    ]
    fpath = next((p for p in font_candidates if os.path.exists(p)), None)

    # 每个字号只画一行，避免互相干扰
    y = 6
    for size in (12, 14, 16, 18):
        if fpath:
            from PIL import ImageFont
            f = ImageFont.truetype(fpath, size)
            d.text((8, y), f"{size}px 今日日程 天气 湿度", font=f, fill=0)
        y += size + 8

    # 英文与数字
    if fpath:
        from PIL import ImageFont
        f = ImageFont.truetype(fpath, 14)
        d.text((8, y), "08:42 ABCDEF 0123456789", font=f, fill=0)
        y += 24

    # 线条：横线、竖线、对角线
    d.line((8, y, RLCD_W - 8, y), fill=0)
    y += 6
    d.line((8, y, 8, y + 40), fill=0)
    d.line((10, y, 90, y + 40), fill=0)
    y += 50

    # 灰阶块（考验抖动）
    for i, g in enumerate((0, 64, 128, 192, 255)):
        d.rectangle((8 + i * 40, y, 8 + i * 40 + 34, y + 30), fill=g)
    y += 40

    # 1px 细线网格（考验映射是否会串行）
    for i in range(0, 120, 4):
        d.line((8 + i, y, 8 + i, y + 30), fill=0)
    for j in range(0, 31, 4):
        d.line((8, y + j, 128, y + j), fill=0)

    return [[img.getpixel((x, y)) for x in range(RLCD_W)] for y in range(RLCD_H)]


def main() -> int:
    ap = argparse.ArgumentParser(description="模拟固件显示管线")
    ap.add_argument("--image", help="用真实图片作为 8bpp 输入")
    ap.add_argument("--out", default=os.path.join(OUT_DIR, "sim_pipeline.png"))
    args = ap.parse_args()

    if args.image:
        src = Image.open(args.image).convert("L").resize((RLCD_W, RLCD_H))
        luma = [[src.getpixel((x, y)) for x in range(RLCD_W)] for y in range(RLCD_H)]
        print(f"输入图片: {args.image}")
    else:
        luma = make_test_luma()
        print("输入: 内置测试图案（含 12/14/16/18px 中文、线条、灰阶块）")

    os.makedirs(OUT_DIR, exist_ok=True)

    # ---- 先跑回归：成对写入路径必须与逐像素写入完全一致 -------------------
    print("回归：单遍预取写入路径 vs 逐像素写入路径")
    pair_bad = check_pair_writer()
    print()

    # 源图（LVGL 的 8bpp 输出）
    src_img = Image.new("L", (RLCD_W, RLCD_H))
    src_img.putdata([luma[y][x] for y in range(RLCD_H) for x in range(RLCD_W)])

    panels = [("A. 源图 (LVGL 8bpp/16bpp)", src_img)]

    # 二进制化后按驱动映射反解 —— 应当与源图**肉眼一致**
    fb = render_to_fb(luma, fb_index_landscape)
    panels.append(("B. 阈值 + 官方映射反解", fb_to_image(fb, fb_index_landscape)))

    # 把同一份帧缓冲按「朴素线性位图」解读，用来确认面板不是这么读的
    panels.append(("C. 同一帧缓冲→线性解读（应明显错乱）", fb_to_raw_bitmap(fb)))

    # 拼图输出（2 列）
    cols = 2
    rows = (len(panels) + cols - 1) // cols
    scale = 2
    pad = 8
    cw, ch = RLCD_W * scale, RLCD_H * scale
    W = cols * cw + (cols + 1) * pad
    H = rows * (ch + 24) + (rows + 1) * pad

    sheet = Image.new("RGB", (W, H), (200, 200, 200))
    d = ImageDraw.Draw(sheet)
    for i, (title, im) in enumerate(panels):
        cx = pad + (i % cols) * (cw + pad)
        cy = pad + (i // cols) * (ch + 24 + pad)
        d.text((cx + 2, cy), title, fill=(255, 255, 255))
        sheet.paste(im.convert("RGB").resize((cw, ch), Image.NEAREST), (cx, cy + 16))

    sheet.save(args.out)
    print(f"输出: {args.out}  ({sheet.size[0]}x{sheet.size[1]})")
    print()
    print("看法：")
    print("  A 是源图；B 是固件那条链路（阈值 + 官方映射）的结果。")
    print("  A 与 B 应当肉眼一致 —— 只有细笔画被阈值削掉的差别。")
    print("  若 B 出现条纹/错位，说明本脚本与 bsp_display.c 的公式不同步了。")
    print("  C 是把同一帧缓冲按朴素线性位图解读的结果，正常应当明显错乱；")
    print("  它存在的意义是证明『面板不是按每字节 8 个水平像素读的』。")
    return 1 if pair_bad else 0


if __name__ == "__main__":
    sys.exit(main())

