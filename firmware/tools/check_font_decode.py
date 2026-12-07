#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
check_font_decode.py — 重放 LVGL 的位图解码器，确认每个字形的形状是对的。

为什么需要这个（这个项目在字体上栽过三次，都靠它才定位）：
    ".c 能编译""cmap 能查表""点阵字节数对得上"都不代表**画出来**是对的形状。
    LVGL 的 1bpp PLAIN 解码器对"行"的处理很容易被误解，历史教训：
      · 第一次：以为 LVGL 是"每字节 2 行 x 4 像素"，改错了打包顺序；
      · 第二次：以为 stride 是"每行字节数"，把 stride 从 0 改成 1，
                结果 stride_in = box_w（像素）被当成字节做行末跳转，更糟；
      · 第三次：写这个检查器时漏了 C 循环里的 `i++`，
                于是拿自己写错的模拟器去"证明"字体有问题。

    所以现在的做法是：
      a) 逐行照抄 lv_font_fmt_txt.c 的 PLAIN/bpp==1 循环（含 `i++` 的位置）；
      b) 用**真实字体文件**的数据跑；
      c) 把结果和 Pillow 按同一套栅格化参数生成的形状做**逐像素**比对。
    任何一个环节写错，形状立刻就看得出来 —— 不要只看退出码。

★ 当前正确配置（改了生成器务必回来核对这三条）：
      box_w 是 8 的倍数   +   stride = 0   +   每行 box_w/8 字节、MSB 在左
    这样每行恰好消费整数个字节、位指针行末回到 0，不需要任何行内填充。
    推导见 tools/build_fonts.py 文件头。

用法：
    python tools/check_font_decode.py                        # 全部字体，抽样字符
    python tools/check_font_decode.py --font lv_font_cn_11.c --chars "日A0"
    python tools/check_font_decode.py --all                   # 穷举所有字形（较慢）
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from typing import Dict, List, Tuple

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:  # pragma: no cover
    sys.exit("需要 Pillow： python -m pip install pillow")

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)
FONT_DIR = os.path.join(PROJECT_DIR, "components", "ui", "fonts")

SUPERSAMPLE = 3
BINARIZE_THRESHOLD = 64

SAMPLE_ASCII = "Aag08:.-%"
SAMPLE_CJK = "日今气失败已开电量温湿度年月份星期"

DSC_RE = re.compile(
    r"\{\s*\.bitmap_index\s*=\s*(\d+),\s*\.adv_w\s*=\s*(\d+),\s*\.box_w\s*=\s*(\d+),"
    r"\s*\.box_h\s*=\s*(\d+),\s*\.ofs_x\s*=\s*(-?\d+),\s*\.ofs_y\s*=\s*(-?\d+)\s*\}"
)


def extract_array(text: str, name: str) -> str:
    """取 `... name[] = { ... };` 的花括号内容（配对扫描；不能用 `.*?`）。"""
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
    raise SystemExit("%s 花括号不配对" % name)


def pick_source_font(size: int, bold: bool) -> str:
    """挑出生成器当时用的那个 TTF。

    ★ 必须与 build_fonts.pick_font_path 同一套规则：
      "粗体" 靠**独立字体文件**（msyhbd.ttc）实现，不是靠 Pillow 合成。
      这里如果选错文件，"应有形状"就整体偏粗/偏细 —— 会被误报成解码错误。
      （本项目 lv_font_cn_18b / cn_digits_56 就是这种误报的来源。）
    判据用"页面里声明的字号 + 用途"没法反推，所以直接按同一优先级顺序选。
    """
    order = ((r"C:\Windows\Fonts\msyhbd.ttc", r"C:\Windows\Fonts\msyh.ttc",
              r"C:\Windows\Fonts\simhei.ttf", r"C:\Windows\Fonts\simsun.ttc")
             if bold else
             (r"C:\Windows\Fonts\msyh.ttc", r"C:\Windows\Fonts\msyhbd.ttc",
              r"C:\Windows\Fonts\Deng.ttf", r"C:\Windows\Fonts\simhei.ttf",
              r"C:\Windows\Fonts\simsun.ttc"))
    for p in order:
        if os.path.exists(p):
            return p
    raise SystemExit("找不到任何中文字体")


def bold_of(font_basename: str, text: str) -> bool:
    """判断这支字体生成时用的是不是粗体文件。

    ★ 最可靠的做法是**直接问生成器**（它自己声明了每个字号的 bold 标志），
      而不是从产物文本里猜 —— 生成器写进 .c 的注释里并没有"粗体"字样，
      猜错的后果是"应有形状"整体偏粗，于是把好字体报成 FAIL。
    """
    name = font_basename[len("lv_font_"):-len(".c")] if font_basename.endswith(".c") \
        else font_basename
    try:
        sys.path.insert(0, TOOLS_DIR)
        import build_fonts  # type: ignore
        for n, _size, bold, _use in build_fonts.FONT_SPECS:
            if n == name:
                return bool(bold)
    except Exception:  # noqa: BLE001 - 拿不到就退回文本启发
        pass
    return bool(re.search(r"粗体|Bold|msyhbd", text))


def parse_font(path: str):
    text = open(path, encoding="utf-8").read()
    bitmap = [int(t, 16) for t in
              re.findall(r"0[xX][0-9a-fA-F]+", extract_array(text, "glyph_bitmap[]"))]
    dscs = [tuple(int(x) for x in m) for m in DSC_RE.findall(text)]
    range_start = int(re.search(r"\.range_start\s*=\s*(\d+)", text).group(1))
    gid_start = int(re.search(r"\.glyph_id_start\s*=\s*(\d+)", text).group(1))
    ul = [int(t) for t in re.findall(r"\d+", extract_array(text, "unicode_list[]"))]
    ol = [int(t) for t in re.findall(r"\d+", extract_array(text, "glyph_id_ofs_list[]"))]
    cmap = {range_start + r: gid_start + o for r, o in zip(ul, ol)}
    stride = int(re.search(r"\.stride\s*=\s*(\d+)", text).group(1))
    m = re.search(r"字号\s*:\s*(\d+)\s*px", text)
    return dict(bitmap=bitmap, dscs=dscs, cmap=cmap, stride=stride,
                size=int(m.group(1)) if m else 0,
                bold=bold_of(os.path.basename(path), text))


def lvgl_decode(bitmap: List[int], bitmap_index: int, box_w: int, box_h: int,
                fdsc_stride: int) -> List[str]:
    """逐行照抄 lv_font_fmt_txt.c 的 PLAIN / bpp==1 分支。

    ⚠ `i += 1` 的位置（对应 C 的 `for (x = 0; x < box_w; x++, i++)`）
      绝不能漏；漏了会让 i 恒为 0、每行都读同一个字节的 bit7，
      解出来是整齐的横条纹 —— 正好和要排查的故障长得一样，极易自欺。
    """
    if fdsc_stride == 0:
        stride_in = 0
    else:
        stride_in = ((box_w + fdsc_stride - 1) // fdsc_stride) * fdsc_stride

    rows: List[str] = []
    p = bitmap_index
    i = 0
    for _y in range(box_h):
        line_rem = stride_in if stride_in != 0 else box_w
        row = []
        for _x in range(box_w):
            i &= 0x7
            if p >= len(bitmap):
                row.append("?")            # 越界，由调用方判失败
            else:
                row.append("#" if (bitmap[p] >> (7 - i)) & 1 else ".")
            if i == 7:
                line_rem -= 1
                p += 1
            i += 1
        if stride_in:
            i = 0
            p += line_rem
        rows.append("".join(row))
    return rows


def pillow_glyph(font_path: str, size: int, ch: str, box_w: int, box_h: int):
    """按生成器同一套流程栅格化（3x 渲染 + BOX 降采样 + 阈值）。

    box_w/box_h 由描述符给出（box_w 已含右侧补齐），所以右侧补齐列天然是空的。
    """
    big = ImageFont.truetype(font_path, size * SUPERSAMPLE, index=0)
    bbox = big.getbbox(ch)
    if bbox is None:
        return None
    x0, y0, _x1, _y1 = bbox
    pad = 2
    im = Image.new("L", ((box_w + 2 * pad) * SUPERSAMPLE,
                         (box_h + 2 * pad) * SUPERSAMPLE), 0)
    ImageDraw.Draw(im).text((pad * SUPERSAMPLE - x0, pad * SUPERSAMPLE - y0), ch,
                            font=big, fill=255)
    sm = im.resize((box_w + 2 * pad, box_h + 2 * pad), Image.BOX)
    return ["".join("#" if sm.getpixel((pad + x, pad + y)) >= BINARIZE_THRESHOLD
                    else "." for x in range(box_w)) for y in range(box_h)]


def main() -> int:
    ap = argparse.ArgumentParser(description="重放 LVGL 解码器核对字形")
    ap.add_argument("--font", help="只查这一支（默认全部）")
    ap.add_argument("--chars", help="指定字符（默认抽样）")
    ap.add_argument("--all", action="store_true", help="穷举所有字形")
    ap.add_argument("--show", type=int, default=0, help="打印前 N 个不一致字形的并排点阵")
    args = ap.parse_args()

    files = sorted(f for f in os.listdir(FONT_DIR) if f.endswith(".c"))
    if args.font:
        files = [args.font]

    total_bad = 0
    total_checked = 0
    shape_fails: List[str] = []

    for f in files:
        info = parse_font(os.path.join(FONT_DIR, f))
        path = (r"C:\Windows\Fonts\msyhbd.ttc" if info["bold"]
                else r"C:\Windows\Fonts\msyh.ttc")
        if not os.path.exists(path):
            print("[SKIP] 找不到 %s" % path)
            continue

        # 1) 结构检查：box_w 必须是 8 的倍数，stride 必须是 0
        fails: List[str] = []
        if info["stride"] != 0:
            fails.append("stride=%d，应为 0（配合 box_w 为 8 的倍数）" % info["stride"])
        notmul = [(g, d[2]) for g, d in enumerate(info["dscs"])
                  if d[2] and d[2] % 8 != 0]
        if notmul:
            fails.append("%d 个字形的 box_w 不是 8 的倍数，例如 %s"
                         % (len(notmul), notmul[:4]))

        # 2) 形状核对
        if args.all:
            targets = [chr(cp) for cp in sorted(info["cmap"])]
        elif args.chars:
            targets = list(args.chars)
        else:
            targets = list(SAMPLE_ASCII + SAMPLE_CJK)

        checked = bad = 0
        shown = 0
        for ch in targets:
            gid = info["cmap"].get(ord(ch))
            if gid is None or gid >= len(info["dscs"]):
                continue
            bidx, adv, bw, bh, ox, oy = info["dscs"][gid]
            if bw == 0 or bh == 0:
                continue
            got = lvgl_decode(info["bitmap"], bidx, bw, bh, info["stride"])
            want = pillow_glyph(path, info["size"], ch, bw, bh)
            if want is None:
                continue
            checked += 1
            diff = sum(1 for y in range(bh) for x in range(bw)
                       if got[y][x] != want[y][x])
            # 允许阈值/取整造成的极少量差异（同一算法下通常为 0）
            if diff > max(2, bw * bh // 50):
                bad += 1
                shape_fails.append("%s '%s' box=%dx%d 差异 %d" % (f, ch, bw, bh, diff))
                if shown < args.show:
                    shown += 1
                    print("\n  [不一致] %s '%s' box=%dx%d bitmap_index=%d 差异=%d"
                          % (f, ch, bw, bh, bidx, diff))
                    print("      LVGL 解码            Pillow 栅格化")
                    for a, b in zip(got, want):
                        print("      |%s|      |%s|" % (a, b))

        total_checked += checked
        total_bad += bad
        status = "OK" if not (fails or bad) else "FAIL"
        print("  %-26s %-5s 形状核对 %3d 字形（%d 个不一致）  stride=%d  字号 %dpx"
              % (f, status, checked, bad, info["stride"], info["size"]))
        for msg in fails:
            print("      [FAIL] %s" % msg)

    print("")
    print("共核对 %d 个字形" % total_checked)
    if total_bad or shape_fails:
        print("[FAIL] %d 个字形形状不对（前几个见上）" % total_bad)
        return 1
    print("[ OK ] 所有抽样字形在 LVGL 真解码路径下形状正确")
    return 0


if __name__ == "__main__":
    sys.exit(main())
