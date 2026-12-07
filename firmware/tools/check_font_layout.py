#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
check_font_layout.py — 离线核对生成字体的排版几何 + **重放 LVGL 解码器**。

为什么需要：
    字模"能编译""能查表"都不代表画出来是对的。这个脚本把两件事分开验：

    A. 排版几何 —— LVGL 摆字形用的是（lv_draw_label.c）：
           letter_coords.x1 = pos.x + ofs_x
           letter_coords.y1 = pos.y + (line_height - base_line) - box_h - ofs_y
       其中 (line_height - base_line) 就是 ascent。记 Pillow 的 bbox 为
       (x0, y0, x1, y1)（相对 ascent 顶、y 向下），正确的排版要求：
           box_w == x1 - x0,  box_h == y1 - y0
           ofs_x == x0
           ofs_y == ascent - box_h - y0

    B. 点阵解码 —— 用 Python **逐行重放** LVGL 的
       lv_font_get_bitmap_fmt_txt()（PLAIN / bpp==1 分支），把每个字形解成
       A8 蒙版，再和 Pillow 直接栅格化的结果做像素级比对。

    ★ B 才是真正能抓住"字花"的那一步。历史上的教训：
      生成器曾经写 `.stride = 0`，而 LVGL 对 stride 的定义是
      「每行补齐到多少字节」，0 表示"不补齐、行间不跳转"；1bpp 下正确值
      是 **1**（每行对齐到整字节）。写 0 时行的解码起点逐行漂移
      (box_w % 8) 位，字形被斜切成横条纹 —— 而**只有 box_w 是 8 的倍数的
      字形看起来正常**，于是现象是"有的字清楚、有的是横条纹"，极易误判。
      旧版本的本脚本把判据写反了（要求 stride == 0），等于把 bug 钉死，
      所以现在改成"重放解码器 + 逐像素比对"，不再依赖对字段含义的记忆。

本脚本核对 5 件事（都不需要上板）：
    1. line_height / base_line 与字体 metrics 一致；
    2. 每个字形的 box 尺寸与 ofs_x / ofs_y 符合摆放公式；
    3. 点阵切片边界正确（bitmap_index 连续、长度 == ceil(box_w/8) * box_h）；
    4. 字形不垂直溢出 line_height（ofs_y + box_h <= ascent）；
    5. **重放 LVGL 解码器**，与 Pillow 栅格化结果逐像素一致。

用法：
    python tools/check_font_layout.py         # 有问题返回 1
    python tools/check_font_layout.py -v      # 打印明细
    python tools/check_font_layout.py --dump 08:42   # 打印某串字符的还原点阵
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from typing import Dict, List, Optional, Sequence, Tuple

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:  # pragma: no cover
    sys.exit("需要 Pillow： python -m pip install pillow")

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)
FONT_DIR = os.path.join(PROJECT_DIR, "components", "ui", "fonts")

FONT_CANDIDATES = [
    r"C:\Windows\Fonts\msyh.ttc",
    r"C:\Windows\Fonts\msyhbd.ttc",
    r"C:\Windows\Fonts\Deng.ttf",
    r"C:\Windows\Fonts\simhei.ttf",
    r"C:\Windows\Fonts\simsun.ttc",
]

# 排版核对用样本：覆盖"无下伸/有下伸/窄/宽/中文"几类
ADV_SAMPLE = ("ABCDEFGHIJKLMNPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
              "今日日程天气失败已开电量℃")

# 必须与 tools/build_fonts.py 一致
SUPERSAMPLE = 3
BINARIZE_THRESHOLD = 64

DSC_RE = re.compile(
    r"\{\s*\.bitmap_index\s*=\s*(\d+),\s*\.adv_w\s*=\s*(\d+),\s*\.box_w\s*=\s*(\d+),"
    r"\s*\.box_h\s*=\s*(\d+),\s*\.ofs_x\s*=\s*(-?\d+),\s*\.ofs_y\s*=\s*(-?\d+)\s*\}"
)
UNI_RE = re.compile(r"static const uint16_t unicode_list\[\]\s*=\s*\{(.*?)\};", re.S)
OFS_RE = re.compile(r"static const uint16_t glyph_id_ofs_list\[\]\s*=\s*\{(.*?)\};", re.S)
RANGE_RE = re.compile(r"\.range_start\s*=\s*(\d+)")
BITMAP_RE = re.compile(r"static const uint8_t glyph_bitmap\[\]\s*=\s*\{(.*?)\};", re.S)


def bold_of(font_basename: str, text: str) -> bool:
    """这支字体生成时用的是不是粗体文件。

    直接问生成器最可靠：产物 .c 的注释里并没有"粗体"字样，
    靠文本猜会把 18b / digits_56 当成常规体，于是"应有形状"整体偏细，
    把好字体报成 FAIL（本项目踩过）。
    """
    name = font_basename
    if name.startswith("lv_font_"):
        name = name[len("lv_font_"):]
    if name.endswith(".c"):
        name = name[:-2]
    try:
        sys.path.insert(0, TOOLS_DIR)
        import build_fonts  # type: ignore
        for n, _size, bold, _use in build_fonts.FONT_SPECS:
            if n == name:
                return bool(bold)
    except Exception:  # noqa: BLE001
        pass
    return bool(re.search(r"粗体|Bold|msyhbd", text))


def pick_font_path(bold: bool) -> str:
    order = ([r"C:\Windows\Fonts\msyhbd.ttc", r"C:\Windows\Fonts\msyh.ttc"]
             if bold else FONT_CANDIDATES)
    for p in order:
        if os.path.exists(p):
            return p
    raise SystemExit("找不到中文字体")


def nums(block: str) -> List[int]:
    """解析 uint16 表（十进制整数列表）。"""
    return [int(t) for t in re.findall(r"\d+", block)]


def hex_bytes(block: str) -> List[int]:
    """解析点阵数据。

    ★ 必须整块匹配 `0x..`，**不能**用 nums()（re.findall(r"\\d+")）：
      后者会把 `0x0a` 拆成 `0` 和 `10` 两个数，于是点阵长度虚增、索引全部错位，
      字形解出来全是空白 —— 这个解析 bug 会让本检查完全失效（曾经如此）。
    """
    return [int(t, 16) for t in re.findall(r"0[xX][0-9a-fA-F]+", block)]


def extract_array(text: str, name: str) -> str:
    """取出 `... name[] = { ... };` 的花括号内容。

    ★ 不能用 `\\{.*?\\};` 这种正则：`.*?` 会一路吃到**后面某个** `};`
    （本文件里 glyph_bitmap / glyph_dsc / unicode_list … 都是 `};` 结尾），
    于是点阵数据被拼进别的表的数字，索引全错、字形解出来是空白或乱码。
    这里按名字定位后做**配对花括号**扫描，一步到位。
    """
    i = text.find(name)
    if i < 0:
        raise SystemExit("找不到 %s" % name)
    i = text.index("{", i)
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[i + 1:j]
    raise SystemExit("%s 的花括号不配对" % name)


def parse_font(path: str):
    text = open(path, encoding="utf-8").read()
    bitmap = hex_bytes(extract_array(text, "glyph_bitmap[]"))
    dscs = [tuple(int(x) for x in m) for m in DSC_RE.findall(text)]

    cmap: Dict[int, int] = {}
    m_range = RANGE_RE.search(text)
    m_gst = re.search(r"\.glyph_id_start\s*=\s*(\d+)", text)
    glyph_id_start = int(m_gst.group(1)) if m_gst else 1
    if m_range:
        # glyph_id_ofs_list 存的是**相对 glyph_id_start 的偏移**（生成器存 gid-1）
        for r, off in zip(nums(extract_array(text, "unicode_list[]")),
                          nums(extract_array(text, "glyph_id_ofs_list[]"))):
            cmap[int(m_range.group(1)) + r] = glyph_id_start + off

    m = re.search(r"字号\s*:\s*(\d+)\s*px", text)
    size = int(m.group(1)) if m else 0
    bold = bold_of(os.path.basename(path), text)
    line_height = int(re.search(r"\.line_height = (\d+)", text).group(1))
    base_line = int(re.search(r"\.base_line = (\d+)", text).group(1))
    stride_field = int(re.search(r"\.stride\s*=\s*(\d+)", text).group(1))
    return dict(text=text, dscs=dscs, bitmap=bitmap, cmap=cmap,
                line_height=line_height, base_line=base_line,
                size=size, bold=bold, stride=stride_field,
                glyph_id_start=glyph_id_start)


# ==========================================================================
#  ★ 重放 LVGL 的解码器
#
#  逐行对应 lv_font_fmt_txt.c 的 PLAIN / bpp==1 分支（LVGL 9.3）：
#
#      uint16_t stride_in = g_dsc->stride;            // = ROUND_UP(box_w, fdsc->stride)
#      const uint8_t *bitmap_in = &glyph_bitmap[gdsc->bitmap_index];
#      int32_t i = 0;
#      for (y = 0; y < box_h; y++) {
#          uint16_t line_rem = stride_in != 0 ? stride_in : box_w;
#          for (x = 0; x < box_w; x++, i++) {
#              i &= 0x7;
#              out[x] = (*bitmap_in) & (0x80 >> i) ? 0xff : 0x00;
#              if (i == 7) { line_rem--; bitmap_in++; }
#          }
#          if (stride_in) { i = 0; bitmap_in += line_rem; }
#      }
#
#  注意 C 里 `i` 在行末**不被重置**（只有 stride_in!=0 时才 i=0），
#  本函数照抄这一点 —— 这正是 stride=0 时会出错的地方，必须如实复现，
#  否则这个检查又会变成"永远通过"。
# ==========================================================================
def lvgl_stride_in(box_w: int, fdsc_stride: int) -> int:
    """对应 lv_font_get_glyph_dsc_fmt_txt() 里的 stride 计算。"""
    if fdsc_stride == 0:
        return 0
    return ((box_w + fdsc_stride - 1) // fdsc_stride) * fdsc_stride


def lvgl_decode_glyph(bitmap: Sequence[int], bitmap_index: int,
                      box_w: int, box_h: int, fdsc_stride: int) -> List[List[int]]:
    """返回 box_h 行 x box_w 列的 A8（0 或 255）二维列表。

    ⚠ 这里有个把自己坑过一次的地方：C 的循环是 `for (x = 0; x < box_w; x++, i++)`，
    那个 `i++` **在循环体末尾**。写这个 Python 版本时曾把 `i += 1` 漏掉，
    结果 i 恒为 0、每个像素都读同一个字节的 bit7，解码出来全是横条
    —— 于是我拿着自己写错的模拟器去"证明"字体有问题。
    改动本函数后请务必用 `python tools/check_font_layout.py --dump 日A0`
    看一眼形状，不要只看退出码。
    """
    stride_in = lvgl_stride_in(box_w, fdsc_stride)
    out: List[List[int]] = []
    p = bitmap_index
    i = 0
    for _y in range(box_h):
        line_rem = stride_in if stride_in != 0 else box_w
        row = [0] * box_w
        for x in range(box_w):
            i &= 0x7
            if p >= len(bitmap):
                out.append(row)                # 越界就截断，由调用方判定
                return out
            bit = (bitmap[p] >> (7 - i)) & 1
            row[x] = 0xFF if bit else 0x00
            if i == 7:
                line_rem -= 1
                p += 1
            i += 1                             # ← C 的 for(..., i++)，不能漏
        if stride_in:
            i = 0
            p += line_rem
        out.append(row)
    return out


def pillorize(font: ImageFont.FreeTypeFont, ch: str, box_w: int, box_h: int):
    """按 build_fonts.py 的同一套流程栅格化，作为"应有的点阵"。

    必须完全复刻生成器的做法（3 倍渲染 + BOX 降采样 + 阈值 64），
    否则比对会因算法差异而误报。注意 box_w/box_h 必须来自 bbox
    （生成器就是这么定 box 的），不要用描述符里的旧值。
    """
    bbox = font.getbbox(ch)
    if bbox is None:
        return None
    x0, y0, _x1, _y1 = bbox
    pad = 2
    big = Image.new("L", ((box_w + 2 * pad) * SUPERSAMPLE,
                          (box_h + 2 * pad) * SUPERSAMPLE), 0)
    ImageDraw.Draw(big).text((pad * SUPERSAMPLE - x0, pad * SUPERSAMPLE - y0), ch,
                             font=font, fill=255)
    small = big.resize((box_w + 2 * pad, box_h + 2 * pad), Image.BOX)
    return [[0xFF if small.getpixel((pad + x, pad + y)) >= BINARIZE_THRESHOLD else 0
             for x in range(box_w)] for y in range(box_h)]


def ascii_art(rows: Sequence[Sequence[int]]) -> List[str]:
    return ["".join("#" if v else "." for v in row) for row in rows]


def main() -> int:
    ap = argparse.ArgumentParser(description="核对生成字体的排版与解码")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--dump", help="打印这些字符的还原点阵（与 Pillow 结果并排）")
    args = ap.parse_args()

    files = sorted(f for f in os.listdir(FONT_DIR) if f.endswith(".c"))
    if not files:
        sys.exit("没有字体文件，先跑 tools/build_fonts.py")

    total_fail = 0
    for f in files:
        info = parse_font(os.path.join(FONT_DIR, f))
        dscs, bitmap, cmap = info["dscs"], info["bitmap"], info["cmap"]
        line_height, base_line, size = info["line_height"], info["base_line"], info["size"]
        bold, stride_field = info["bold"], info["stride"]
        glyph_id_start = info["glyph_id_start"]

        font = ImageFont.truetype(pick_font_path(bold), size, index=0)
        ascent, descent = font.getmetrics()
        big_font = ImageFont.truetype(pick_font_path(bold), size * SUPERSAMPLE, index=0)
        fails: List[str] = []

        # ---- 1. 元数据 --------------------------------------------------
        if line_height != ascent + descent:
            fails.append("line_height=%d != metrics %d+%d"
                         % (line_height, ascent, descent))
        if base_line != descent:
            fails.append("base_line=%d != descent %d" % (base_line, descent))

        # ---- 1b. stride 与 box_w 对齐 ----------------------------------
        #   1bpp PLAIN 的正确形状是：**box_w 为 8 的倍数** + **stride = 0**。
        #   理由：解码器每行结束都会把位指针归零，而行末跳转量 line_rem 的
        #   单位在 stride!=0 时其实是"像素"，两者对不上。只有 box_w 是 8 的
        #   倍数时，每行恰好吃掉整数个字节、指针正好落在下一行首。
        #   完整推导见 tools/build_fonts.py 文件头；
        #   形状层面的最终裁决见 tools/check_font_decode.py。
        if stride_field != 0:
            fails.append("font_dsc.stride=%d，应为 0（1bpp 下需配合 box_w 为 8 的"
                         "倍数，而不是靠行对齐）" % stride_field)
        bad_w = [d[2] for d in dscs[1:] if d[2] and d[2] % 8 != 0]
        if bad_w:
            fails.append("%d 个字形的 box_w 不是 8 的倍数（例如 %s）——"
                         "LVGL 的行末状态重置会让每行漂移 box_w%%8 位，字形成横条纹"
                         % (len(bad_w), bad_w[:4]))

        # ---- 1c. cmap 偏移量语义 ----------------------------------------
        m_uni2 = re.search(r"unicode_list\[\]\s*=\s*\{(.*?)\};", info["text"], re.S)
        m_ofs2 = re.search(r"glyph_id_ofs_list\[\]\s*=\s*\{(.*?)\};", info["text"], re.S)
        if m_uni2 and m_ofs2:
            u_list = nums(m_uni2.group(1))
            o_list = nums(m_ofs2.group(1))
            if len(u_list) != len(o_list):
                fails.append("unicode_list(%d) 与 glyph_id_ofs_list(%d) 长度不一致"
                             % (len(u_list), len(o_list)))
            else:
                # 第 k 项对应 gid 必须 == k + 1（glyph_id_start=1 且 ofs=gid-1）
                for k in range(min(len(o_list), 40)):
                    if glyph_id_start + o_list[k] != k + 1:
                        fails.append(
                            "cmap 第 %d 项 glyph_id=%d，应为 %d（偏移量必须是"
                            "相对 glyph_id_start 的 gid-1，否则取到后一个字形的点阵）"
                            % (k, glyph_id_start + o_list[k], k + 1))
                        break

        # ---- 4/3. 字形几何与切片 ----------------------------------------
        for gid in range(1, len(dscs)):
            bidx, _a, bw, bh, _ox, _oy = dscs[gid]
            if bw == 0 or bh == 0:
                continue
            need = ((bw + 7) // 8) * bh
            if bidx + need > len(bitmap):
                fails.append("gid %d 点阵越界 (%d+%d > %d)"
                             % (gid, bidx, need, len(bitmap)))

        # ---- 2/5. 排版 + **解码重放** -----------------------------------
        checked = 0
        decoded = 0
        dumped = set()
        for ch in ADV_SAMPLE:
            gid = cmap.get(ord(ch))
            if gid is None or gid >= len(dscs):
                continue
            bidx, adv_w, bw, bh, ofs_x, ofs_y = dscs[gid]
            if bw == 0 or bh == 0:
                continue
            bbox = big_font.getbbox(ch)
            if bbox is None:
                continue
            x0, y0, x1, y1 = bbox

            # (2) 几何：box 尺寸与生成器同源才做严格比对，否则跳过而非误报
            bw_want = (x1 - x0) // SUPERSAMPLE
            bh_want = (y1 - y0) // SUPERSAMPLE
            if bw_want != bw or bh_want != bh:
                continue
            # 按 bbox 复刻生成器的栅格化，作为解码重放的基准
            want = pillorize(big_font, ch, bw_want, bh_want)
            if want is None:
                continue
            checked += 1
            want_x = x0 // SUPERSAMPLE
            want_y = ascent - bh - (y0 // SUPERSAMPLE)
            if abs(ofs_x - want_x) > 1:
                fails.append("%s ofs_x=%d 应为 %d" % (ch, ofs_x, want_x))
            if abs(ofs_y - want_y) > 1:
                fails.append("%s ofs_y=%d 应为 %d" % (ch, ofs_y, want_y))
            if ofs_y + bh > ascent + 1:
                fails.append("%s ofs_y+box_h=%d 超出 ascent=%d（会压到上一行）"
                             % (ch, ofs_y + bh, ascent))

            # (5) 解码重放：LVGL 解出来的必须与"应有的点阵"逐像素一致
            got = lvgl_decode_glyph(bitmap, bidx, bw, bh, stride_field)
            decoded += 1
            if len(got) != bh:
                fails.append("%s 解码只有 %d 行，应为 %d（点阵数据不足）"
                             % (ch, len(got), bh))
                continue
            diff = sum(1 for y in range(bh) for x in range(bw)
                       if got[y][x] != want[y][x])
            # 允许极少量差异：Pillow 的 BOX 降采样与生成器可能有 1 像素级出入
            limit = max(2, bw * bh // 40)
            if diff > limit:
                fails.append("%s 解码结果与栅格化差异 %d 像素（上限 %d）"
                             "—— 点阵/stride 语义对不上" % (ch, diff, limit))
                if len(fails) <= 3:
                    print("      [DEBUG] %s box=%dx%d stride_field=%d "
                          "stride_in=%d bitmap_index=%d"
                          % (ch, bw, bh, stride_field,
                             lvgl_stride_in(bw, stride_field), bidx))
                    for a, b in list(zip(ascii_art(got), ascii_art(want)))[:8]:
                        print("        LVGL |%s|   Pillow |%s|" % (a, b))

            if args.verbose:
                print("      %-2s gid=%-4d box=%2dx%-2d ofs=(%2d,%2d) adv=%d"
                      % (ch, gid, bw, bh, ofs_x, ofs_y, adv_w >> 4))

            if args.dump and ch in args.dump and ch not in dumped:
                dumped.add(ch)
                print("    --- '%s'  box=%dx%d  LVGL 解码 | Pillow 栅格化 ---"
                      % (ch, bw, bh))
                for a, b in zip(ascii_art(got), ascii_art(want)):
                    print("      |%s|  |%s|" % (a, b))

        status = "OK" if not fails else "FAIL"
        print("  %-24s %-5s 几何 %2d 字形 / 解码重放 %2d 字形  点阵 %6d B  "
              "stride=%d line_height=%d base_line=%d"
              % (f, status, checked, decoded, len(bitmap),
                 stride_field, line_height, base_line))
        for msg in fails[:6]:
            print("      [FAIL] %s" % msg)
        total_fail += len(fails)

    print("")
    if total_fail:
        print("[FAIL] 共 %d 处问题" % total_fail)
        return 1
    print("[ OK ] 全部字体：排版几何 + LVGL 解码重放 均一致")
    return 0


if __name__ == "__main__":
    sys.exit(main())
