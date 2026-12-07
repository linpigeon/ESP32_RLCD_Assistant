#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""用固件真实字模和 LVGL 坐标公式生成主界面预览（方案 A 深化版）。

直接读取 components/ui/fonts/*.c 1bpp 字模和 components/ui/icons.c A8 图标，
按 components/ui/ui_theme.h 的真实坐标渲染 400x300 8x8 Bayer 抖动单色屏效果。

用法：
    python tools/preview_lvgl.py --scale 3 --out docs/ui_preview_lvgl.png
    python tools/preview_lvgl.py --scale 3 --card media --voice asr --out docs/ui_preview_lvgl_media.png
    python tools/preview_lvgl.py --scale 3 --card offline --voice reply --out docs/ui_preview_lvgl_offline.png
"""
from __future__ import annotations

import argparse
import os
import re
from functools import lru_cache

from PIL import Image, ImageDraw

from check_font_decode import extract_array, lvgl_decode, parse_font
from preview_ui import bayer_dither

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)
FONT_DIR = os.path.join(PROJECT_DIR, "components", "ui", "fonts")
BLACK, WHITE = 0, 255
GRAY_MID, GRAY_SOFT = 153, 204


def load_macros() -> dict[str, int]:
    path = os.path.join(PROJECT_DIR, "components", "ui", "ui_theme.h")
    text = open(path, encoding="utf-8").read()
    values: dict[str, int] = {}
    for name, expr in re.findall(r"^#define\s+(\w+)\s+([^/\n]+)", text, re.M):
        expr = expr.strip()
        if not re.fullmatch(r"[A-Z0-9_+\-*/() ]+", expr):
            continue
        try:
            values[name] = int(eval(expr, {"__builtins__": {}}, values))
        except (NameError, SyntaxError, ValueError):
            pass
    return values


M = load_macros()
FONTS = {
    "tiny": "cn_11", "small": "cn_12", "body": "cn_14",
    "med": "cn_16", "large": "cn_18b", "clock": "cn_digits_40",
}
ICONS_C = open(os.path.join(PROJECT_DIR, "components", "ui", "icons.c"), encoding="utf-8").read()


@lru_cache(maxsize=None)
def font_info(kind: str):
    name = FONTS[kind]
    path = os.path.join(FONT_DIR, "lv_font_%s.c" % name)
    text = open(path, encoding="utf-8").read()
    info = parse_font(path)
    info["line_height"] = int(re.search(r"\.line_height\s*=\s*(\d+)", text).group(1))
    info["base_line"] = int(re.search(r"\.base_line\s*=\s*(\d+)", text).group(1))
    return info


@lru_cache(maxsize=None)
def glyph_rows(kind: str, gid: int):
    info = font_info(kind)
    bidx, _adv, bw, bh, _ox, _oy = info["dscs"][gid]
    if bw == 0 or bh == 0:
        return ()
    return lvgl_decode(info["bitmap"], bidx, bw, bh, info["stride"])


@lru_cache(maxsize=None)
def icon_bitmap(symbol: str) -> tuple[int, int, int, list[int]]:
    arr = extract_array(ICONS_C, f"static const uint8_t {symbol}_map[]")
    data = [int(v, 16) for v in re.findall(r"0[xX][0-9a-fA-F]+", arr)]
    m = re.search(
        rf"const\s+lv_image_dsc_t\s+{re.escape(symbol)}\s*=\s*\{{.*?\.w\s*=\s*(\d+).*?\.h\s*=\s*(\d+).*?\.stride\s*=\s*(\d+)",
        ICONS_C,
        re.S,
    )
    w, h, stride = (int(m.group(1)), int(m.group(2)), int(m.group(3))) if m else (16, 16, 16)
    return w, h, stride, data


def advance(kind: str, ch: str) -> int:
    info = font_info(kind)
    gid = info["cmap"].get(ord(ch), 0)
    return (info["dscs"][gid][1] + 8) >> 4


def text_width(kind: str, text: str) -> int:
    return sum(advance(kind, ch) for ch in text)


def ellipsize(kind: str, text: str, max_width: int) -> str:
    if text_width(kind, text) <= max_width:
        return text
    for n in range(len(text) - 1, 0, -1):
        candidate = text[:n] + "..."
        if text_width(kind, candidate) <= max_width:
            return candidate
    return ""


def wrap_lines(kind: str, text: str, max_w: int, max_lines: int) -> list[str]:
    lines: list[str] = []
    i, n = 0, len(text)
    while i < n and len(lines) < max_lines:
        if len(lines) == max_lines - 1:
            lines.append(ellipsize(kind, text[i:].replace("\n", " "), max_w))
            break
        ln = ""
        while i < n and text[i] != "\n":
            if text_width(kind, ln + text[i]) <= max_w:
                ln += text[i]
                i += 1
            else:
                break
        if i < n and text[i] == "\n":
            i += 1
        lines.append(ln)
    return lines


def label(img: Image.Image, kind: str, text: str, x: int, y: int,
          width: int | None = None, align: str = "left", color: int = BLACK) -> None:
    if width is not None:
        text = ellipsize(kind, text, width)
        w = text_width(kind, text)
        if align == "right":
            x += width - w
        elif align == "center":
            x += (width - w) // 2
    info = font_info(kind)
    for ch in text:
        gid = info["cmap"].get(ord(ch), 0)
        bidx, adv, bw, bh, ox, oy = info["dscs"][gid]
        top = y + info["line_height"] - info["base_line"] - bh - oy
        left = x + ox
        for yy, row in enumerate(glyph_rows(kind, gid)):
            for xx, bit in enumerate(row):
                if bit == "#" and 0 <= left + xx < img.width and 0 <= top + yy < img.height:
                    img.putpixel((left + xx, top + yy), color)
        x += (adv + 8) >> 4


def centered_label(img: Image.Image, kind: str, text: str, x: int, y: int,
                   w: int, h: int, color: int = BLACK) -> None:
    info = font_info(kind)
    label(img, kind, text, x, y + (h - info["line_height"]) // 2, w, "center", color)


def panel(draw: ImageDraw.ImageDraw, x: int, y: int, w: int, h: int,
          radius: int = 6, fill: int = WHITE, outline: int = BLACK) -> None:
    draw.rounded_rectangle((x, y, x + w - 1, y + h - 1), radius=radius,
                           fill=fill, outline=outline, width=1)


def hline(draw: ImageDraw.ImageDraw, x: int, y: int, w: int, gray: int = GRAY_MID) -> None:
    draw.line((x, y, x + w - 1, y), fill=gray)


def vline(draw: ImageDraw.ImageDraw, x: int, y0: int, y1: int, gray: int = GRAY_MID) -> None:
    draw.line((x, y0, x, y1), fill=gray)


def draw_icon(img: Image.Image, symbol: str, x: int, y: int, color: int = BLACK) -> None:
    w, h, stride, data = icon_bitmap(symbol)
    for yy in range(h):
        off = yy * stride
        for xx in range(w):
            if data[off + xx] >= 128:
                px, py = x + xx, y + yy
                if 0 <= px < img.width and 0 <= py < img.height:
                    img.putpixel((px, py), color)


def progress_bar(draw: ImageDraw.ImageDraw, x: int, y: int, w: int, h: int, pct: float) -> None:
    draw.rounded_rectangle((x, y, x + w - 1, y + h - 1), radius=2, fill=WHITE, outline=BLACK)
    fill_w = int(round((w - 4) * max(0.0, min(100.0, pct)) / 100.0))
    if fill_w > 0:
        draw.rectangle((x + 2, y + 2, x + 2 + fill_w - 1, y + h - 3), fill=BLACK)


def page_dots(draw: ImageDraw.ImageDraw, x: int, y: int, active_idx: int) -> None:
    for i in range(2):
        dx = x + i * 8
        draw.ellipse((dx, y, dx + 4, y + 4),
                     fill=BLACK if i == active_idx else WHITE, outline=BLACK)


SHOW_ALERT = False
CARD_MODE = "pc"      # pc | media | offline
VOICE_MODE = "idle"   # idle | asr | reply
QUOTA_PAGE = "kimi"   # kimi | gemini | gemini2
ELEC_LOW = False
SVC_BAD = ""


def draw_status(img: Image.Image) -> None:
    x, y = M["P_STATUS_X"] + 1, M["P_STATUS_Y"] + 1
    inner_w = M["P_STATUS_W"] - 2
    draw = ImageDraw.Draw(img)

    ix = x + 7
    draw_icon(img, "icon_wifi", ix, y + M["STAT_ICON_Y"])
    ix += M["STAT_ICON_GAP"]
    draw_icon(img, "icon_ble", ix, y + M["STAT_ICON_Y"])
    ix += M["STAT_ICON_GAP"]
    if SVC_BAD:
        draw.ellipse((ix + 2, y + M["STAT_DOT_Y"],
                      ix + 2 + M["STAT_DOT_SIZE"] - 1,
                      y + M["STAT_DOT_Y"] + M["STAT_DOT_SIZE"] - 1),
                     fill=WHITE, outline=BLACK)
        ix += M["STAT_DOT_SIZE"] + 5
        sw = text_width("tiny", SVC_BAD)
        label(img, "tiny", SVC_BAD, ix, y + M["STAT_TEXT_Y"])
        ix += sw + 6
    else:
        draw.ellipse((ix + 2, y + M["STAT_DOT_Y"],
                      ix + 2 + M["STAT_DOT_SIZE"] - 1,
                      y + M["STAT_DOT_Y"] + M["STAT_DOT_SIZE"] - 1), fill=BLACK)
        ix += M["STAT_DOT_SIZE"] + 5

    div1_x = max(x + 64, ix + 2)
    vline(draw, div1_x, y + 4, y + 17, GRAY_MID)

    cx = div1_x + 7
    draw_icon(img, "icon_temp", cx, y + M["STAT_ICON_Y"])
    cx += 17
    indoor = "30.9℃ 35%"
    label(img, "small", indoor, cx, y + M["STAT_TEXT_Y"] - 2)
    cx += text_width("small", indoor) + 10
    vline(draw, cx, y + 4, y + 17, GRAY_MID)
    cx += 7
    elec_txt = "218.2度"
    ew = 17 + text_width("small", elec_txt) + (6 if ELEC_LOW else 3)
    if ELEC_LOW:
        draw.rounded_rectangle((cx, y + 3, cx + ew - 1, y + 18), radius=3, fill=BLACK)
        draw_icon(img, "icon_bolt", cx + 1, y + 3, WHITE)
        label(img, "small", elec_txt, cx + 17, y + M["STAT_TEXT_Y"] - 2, color=WHITE)
    else:
        draw_icon(img, "icon_bolt", cx + 1, y + 3)
        label(img, "small", elec_txt, cx + 17, y + M["STAT_TEXT_Y"] - 2)

    batt_x = x + inner_w - M["STAT_BATT_W"] - 9
    panel(draw, batt_x, y + M["STAT_BATT_Y"], M["STAT_BATT_W"], M["STAT_BATT_H"], radius=2)
    draw.rectangle((batt_x + M["STAT_BATT_W"], y + M["STAT_BATT_Y"] + 4,
                    batt_x + M["STAT_BATT_W"] + 1, y + M["STAT_BATT_Y"] + 9), fill=BLACK)
    centered_label(img, "tiny", "100%", batt_x, y + M["STAT_BATT_Y"],
                   M["STAT_BATT_W"], M["STAT_BATT_H"])


def draw_clock(img: Image.Image) -> None:
    x, y = M["P_CLOCK_X"] + 1, M["P_CLOCK_Y"] + 1
    draw = ImageDraw.Draw(img)

    label(img, "clock", "20:51", x + M["CLOCK_TIME_X"], y + M["CLOCK_TIME_Y"])
    if SHOW_ALERT:
        draw.rounded_rectangle((x + M["CLOCK_ALERT_X"], y + M["CLOCK_ALERT_Y"],
                                x + M["CLOCK_ALERT_X"] + M["CLOCK_ALERT_W"] - 1,
                                y + M["CLOCK_ALERT_Y"] + M["CLOCK_ALERT_H"] - 1),
                               radius=3, fill=BLACK)
        centered_label(img, "small", "! 大风蓝色预警", x + M["CLOCK_ALERT_X"],
                       y + M["CLOCK_ALERT_Y"], M["CLOCK_ALERT_W"], M["CLOCK_ALERT_H"], WHITE)
    else:
        label(img, "small", "11月30日 周一", x + M["CLOCK_DATE_X"], y + M["CLOCK_DATE_Y"] - 1,
              M["CLOCK_DATE_W"])

    vline(draw, x + M["CLOCK_SPLIT_X"], y + 9, y + M["P_CLOCK_H"] - 12, GRAY_MID)

    wx_icon = "w_rain" if CARD_MODE == "media" else ("w_sun" if CARD_MODE == "offline" else "w_cloudy")
    draw_icon(img, wx_icon, x + M["CLOCK_WX_ICON_X"], y + M["CLOCK_WX_ICON_Y"])
    label(img, "large", "21°", x + M["CLOCK_TEMP_X"], y + M["CLOCK_TEMP_Y"] - 5)
    label(img, "small", "金湾", x + M["CLOCK_CITY_X"], y + M["CLOCK_CITY_Y"] - 3,
          M["CLOCK_CITY_W"], "right")
    label(img, "small", "晴间多云 3级", x + M["CLOCK_WX_X"], y + M["CLOCK_WX_TXT_Y"] - 3,
          M["CLOCK_WX_W"], "right")

    # 温差 + [水滴图标]湿度%
    right_edge = x + M["CLOCK_WX_X"] + M["CLOCK_WX_W"]
    hum_txt, range_txt = "70%", "15~24°"
    hum_w = text_width("small", hum_txt)
    range_w = text_width("small", range_txt)
    hum_x = right_edge - hum_w
    drop_x = hum_x - 13
    range_x = max(x + M["CLOCK_WX_X"], (drop_x + 3) - 3 - range_w)
    label(img, "small", range_txt, range_x, y + M["CLOCK_WX_SUB_Y"] - 3)
    draw_icon(img, "icon_humid", drop_x, y + M["CLOCK_WX_SUB_Y"] - 1)
    label(img, "small", hum_txt, hum_x, y + M["CLOCK_WX_SUB_Y"] - 3)


def draw_reserve(img: Image.Image) -> None:
    x, y = M["P_RESERVE_X"] + 1, M["P_RESERVE_Y"] + 1
    inner_w = M["P_RESERVE_W"] - 2
    inner_h = M["P_RESERVE_H"] - 2
    sx = M["P_RESERVE_SPLIT_X"]
    lw, rw = sx, inner_w - sx - 1
    pad = 6
    lcw, rcw = lw - pad * 2, rw - pad * 2
    draw = ImageDraw.Draw(img)

    vline(draw, x + sx, y + 7, y + inner_h - 8, GRAY_MID)

    # --- 左栏：AI 额度 + 语音唤醒/识别 或 长回复展开 ---
    if VOICE_MODE == "reply":
        draw_icon(img, "icon_mic", x + pad - 1, y + 6)
        draw.rounded_rectangle((x + pad + 18, y + 6, x + pad + 73, y + 21), radius=3, fill=BLACK)
        centered_label(img, "small", "播报中", x + pad + 18, y + 6, 56, 16, WHITE)
        hline(draw, x + pad, y + 27, lcw, GRAY_MID)
        msg = "今天14:00在明德楼阶梯B107有形势与政策Ⅲ，记得提前出门。"
        for i, ln in enumerate(wrap_lines("small", msg, lcw, 6)):
            label(img, "small", ln, x + pad, y + 32 + i * 16)
        hline(draw, x + pad, y + 134, lcw, GRAY_SOFT)
        label(img, "tiny", "K 12% · D 1.13元", x + pad, y + 141, lcw, "center")
    else:
        if QUOTA_PAGE == "kimi":
            label(img, "body", "Kimi", x + pad, y + 1)
            for i in range(2):
                dx = x + 36 + i * 5
                draw.ellipse((dx, y + 7, dx + 3, y + 10),
                             fill=BLACK if i == 0 else WHITE, outline=BLACK)
            label(img, "tiny", "6d11h/02:33", x + pad + 39, y + 5, lcw - 39, "right")
            label(img, "tiny", "月", x + pad, y + 19)
            progress_bar(draw, x + pad + 15, y + 20, 54, 8, 11.8)
            label(img, "tiny", "12%", x + pad + 71, y + 19, lcw - 71, "right")
            label(img, "tiny", "5h", x + pad, y + 35)
            progress_bar(draw, x + pad + 15, y + 36, 54, 8, 100.0)
            label(img, "tiny", "100%", x + pad + 71, y + 35, lcw - 71, "right")
        else:
            label(img, "body", "Gemini", x + pad, y + 1)
            for i in range(2):
                dx = x + 55 + i * 6
                draw.ellipse((dx, y + 7, dx + 3, y + 10),
                             fill=BLACK if i == 1 else WHITE, outline=BLACK)
            label(img, "tiny", "03:45", x + pad + 39, y + 5, lcw - 39, "right")
            if QUOTA_PAGE == "gemini2":
                label(img, "tiny", "周", x + pad, y + 19)
                progress_bar(draw, x + pad + 15, y + 20, 54, 8, 82.0)
                label(img, "tiny", "82%", x + pad + 71, y + 19, lcw - 71, "right")
                label(img, "tiny", "5h", x + pad, y + 35)
                progress_bar(draw, x + pad + 15, y + 36, 54, 8, 64.0)
                label(img, "tiny", "64%", x + pad + 71, y + 35, lcw - 71, "right")
            else:
                label(img, "tiny", "余", x + pad, y + 19)
                progress_bar(draw, x + pad + 15, y + 20, 54, 8, 82.0)
                label(img, "tiny", "82%", x + pad + 71, y + 19, lcw - 71, "right")
                label(img, "tiny", "AGY 官方同步", x + pad, y + 35, lcw)
        hline(draw, x + pad, y + 51, lcw, GRAY_SOFT)

        label(img, "small", "DeepSeek", x + pad, y + 56)
        label(img, "body", "1.13元", x + pad, y + 54, lcw, "right")
        hline(draw, x + pad, y + 75, lcw, GRAY_MID)

        draw_icon(img, "icon_mic", x + pad - 1, y + 80)
        if VOICE_MODE == "asr":
            draw.rounded_rectangle((x + pad + 17, y + 80, x + pad + 68, y + 95), radius=3, fill=BLACK)
            centered_label(img, "tiny", "收音中", x + pad + 17, y + 80, 52, 16, WHITE)
            vtxt = "未识别到唤醒词：请不吝点赞，订阅，转发，打赏支持"
        else:
            label(img, "small", "待唤醒" if CARD_MODE != "offline" else "离线",
                  x + pad + 18, y + 80, lcw - 18)
            vtxt = "说“牢大”语音唤醒" if CARD_MODE != "offline" else "等待上位机语音服务"
        for i, ln in enumerate(wrap_lines("small", vtxt, lcw, 3)):
            label(img, "small", ln, x + pad, y + 100 + i * 16)

    # --- 右栏：可切换视图卡片（PC 资源 1/2 | 音乐播放 2/2 | 离线本机态） ---
    rx = x + sx + 1
    if CARD_MODE == "pc":
        label(img, "small", "DESKTOP-LIN", rx + pad, y + 4, rcw - 18)
        page_dots(draw, rx + rw - pad - 13, y + 9, 0)
        hline(draw, rx + pad, y + 23, rcw, GRAY_SOFT)
        for i, (nm, val) in enumerate([("CPU", 28.0), ("MEM", 64.0), ("GPU", 12.0)]):
            by = y + 30 + i * 35
            label(img, "small", nm, rx + pad, by)
            label(img, "body", f"{int(val)}%", rx + pad, by - 1, rcw, "right")
            progress_bar(draw, rx + pad, by + 17, rcw, 10, val)
        hline(draw, rx + pad, y + 135, rcw, GRAY_MID)
        draw.rounded_rectangle((rx + pad, y + 140, rx + pad + 23, y + 153), radius=3, fill=BLACK)
        centered_label(img, "tiny", "PC", rx + pad, y + 140, 24, 14, WHITE)
        label(img, "tiny", "资源监控 1/2", rx + pad + 26, y + 141, rcw - 26, "right")
    elif CARD_MODE == "media":
        draw_icon(img, "icon_music", rx + pad - 1, y + 4)
        draw.rounded_rectangle((rx + pad + 18, y + 4, rx + pad + 63, y + 19), radius=3, fill=BLACK)
        centered_label(img, "small", "播放中", rx + pad + 18, y + 4, 46, 16, WHITE)
        page_dots(draw, rx + rw - pad - 13, y + 10, 1)
        hline(draw, rx + pad, y + 25, rcw, GRAY_SOFT)
        for i, ln in enumerate(wrap_lines("med", "晴天 (Live版)", rcw, 2)):
            label(img, "med", ln, rx + pad, y + 34 + i * 21)
        label(img, "body", "周杰伦", rx + pad, y + 86, rcw)
        label(img, "small", "网易云音乐", rx + pad, y + 111, rcw)
        hline(draw, rx + pad, y + 135, rcw, GRAY_MID)
        draw.rounded_rectangle((rx + pad, y + 140, rx + pad + 23, y + 153), radius=3, fill=BLACK)
        centered_label(img, "tiny", "PC", rx + pad, y + 140, 24, 14, WHITE)
        label(img, "tiny", "媒体播放 2/2", rx + pad + 26, y + 141, rcw - 26, "right")
    else:
        panel(draw, rx + pad, y + 6, 48, 16, radius=3)
        centered_label(img, "tiny", "PC 离线", rx + pad, y + 6, 48, 16)
        label(img, "tiny", "待机", rx + pad + 50, y + 8, rcw - 50, "right")
        label(img, "small", "等待上位机连接", rx + pad, y + 34, rcw)
        label(img, "tiny", "UDP 5005 / BLE", rx + pad, y + 52, rcw)
        hline(draw, rx + pad, y + 79, rcw, GRAY_SOFT)
        label(img, "small", "本机状态", rx + pad, y + 86)
        for dy, k, v in [(106, "Wi-Fi", "-34 dBm"), (123, "电池", "4.12V USB"), (140, "运行", "3h 25m")]:
            label(img, "tiny", k, rx + pad, y + dy)
            label(img, "tiny", v, rx + pad, y + dy, rcw, "right")


def draw_schedule(img: Image.Image) -> None:
    x, y = M["P_SCHED_X"] + 1, M["P_SCHED_Y"] + 1
    inner_w = M["P_SCHED_W"] - 2
    inner_h = M["P_SCHED_H"] - 2
    draw = ImageDraw.Draw(img)

    label(img, "med", "今日日程", x + 7, y + 3)
    label(img, "tiny", "2026/11", x + 7, y + 7, inner_w - 14, "right")
    label(img, "small", "十月二十", x + 7, y + 22, 66)
    label(img, "small", "大雪 7天后", x + 7, y + 22, inner_w - 14, "right")
    hline(draw, x + 5, y + M["SCHED_HEAD_LINE_Y"], inner_w - 10, BLACK)

    letters = "一二三四五六日"
    for i, letter in enumerate(letters):
        cx = x + M["SCHED_STRIP_X"] + i * M["SCHED_STRIP_CELL_W"]
        label(img, "tiny", letter, cx, y + M["SCHED_STRIP_LETTER_Y"] - 2,
              M["SCHED_STRIP_CELL_W"], "center")
        if i == 0:
            panel(draw, cx + 1, y + M["SCHED_STRIP_BOX_Y"], M["SCHED_STRIP_BOX_W"],
                  M["SCHED_STRIP_BOX_H"], radius=3, fill=BLACK)
        centered_label(img, "small", str(24 + i), cx + 1, y + M["SCHED_STRIP_BOX_Y"],
                       M["SCHED_STRIP_BOX_W"], M["SCHED_STRIP_BOX_H"],
                       WHITE if i == 0 else BLACK)
        if i in (0, 1, 2, 4):
            draw.rectangle((cx + M["SCHED_STRIP_CELL_W"] // 2 - 1,
                            y + M["SCHED_STRIP_DOT_Y"],
                            cx + M["SCHED_STRIP_CELL_W"] // 2,
                            y + M["SCHED_STRIP_DOT_Y"] + 1), fill=BLACK)
    hline(draw, x + 5, y + M["SCHED_STRIP_LINE_Y"], inner_w - 10, GRAY_SOFT)

    cards = [
        ("08:00", "09:40", "电子工艺", "敏学楼425", True),
        ("14:00", "15:40", "形势与政策Ⅲ", "明德楼阶梯B107", False),
        ("16:00", "17:40", "模拟电子技术", "六教M210", False),
    ]
    for idx, (t0, t1, title, loc, active) in enumerate(cards):
        cy = y + M["SCHED_LIST_Y"] + idx * (M["SCHED_CARD_H"] + M["SCHED_CARD_GAP"])
        cx = x + M["SCHED_CARD_X"]
        panel(draw, cx, cy, M["SCHED_CARD_W"], M["SCHED_CARD_H"], radius=M["SCHED_CARD_RADIUS"])
        if active:
            draw.rectangle((cx + 1, cy + 4, cx + 3, cy + M["SCHED_CARD_H"] - 5), fill=BLACK)
        label(img, "tiny", t0, cx + 1 + M["SCHED_CARD_TIME_X"],
              cy + 1 + M["SCHED_CARD_T0_Y"] - 2, M["SCHED_CARD_TIME_W"], "center")
        hline(draw, cx + 1 + M["SCHED_CARD_TIME_X"] + 9, cy + 22, 10, GRAY_MID)
        label(img, "tiny", t1, cx + 1 + M["SCHED_CARD_TIME_X"],
              cy + 1 + M["SCHED_CARD_T1_Y"] - 2, M["SCHED_CARD_TIME_W"], "center")
        vline(draw, cx + 1 + M["SCHED_CARD_SPLIT_X"], cy + 7, cy + M["SCHED_CARD_H"] - 8, GRAY_SOFT)
        label(img, "body", title, cx + 1 + M["SCHED_CARD_TITLE_X"],
              cy + 1 + M["SCHED_CARD_TITLE_Y"] - 3, M["SCHED_CARD_TITLE_W"])
        label(img, "small", loc, cx + 1 + M["SCHED_CARD_TITLE_X"],
              cy + 1 + M["SCHED_CARD_LOC_Y"] - 3, M["SCHED_CARD_LOC_W"])

    hline(draw, x + 5, y + inner_h - M["SCHED_FOOT_H"], inner_w - 10, GRAY_SOFT)
    label(img, "small", "共 3 项 · 长按月历", x + 5,
          y + inner_h - M["SCHED_FOOT_H"] + 1, inner_w - 10, "center")


def render() -> Image.Image:
    img = Image.new("L", (M["UI_W"], M["UI_H"]), WHITE)
    draw = ImageDraw.Draw(img)
    panel(draw, M["P_STATUS_X"], M["P_STATUS_Y"], M["P_STATUS_W"], M["P_STATUS_H"])
    panel(draw, M["P_CLOCK_X"], M["P_CLOCK_Y"], M["P_CLOCK_W"], M["P_CLOCK_H"])
    panel(draw, M["P_RESERVE_X"], M["P_RESERVE_Y"], M["P_RESERVE_W"], M["P_RESERVE_H"])
    panel(draw, M["P_SCHED_X"], M["P_SCHED_Y"], M["P_SCHED_W"], M["P_SCHED_H"])
    draw_status(img)
    draw_clock(img)
    draw_reserve(img)
    draw_schedule(img)
    return bayer_dither(img).convert("L")


def main() -> None:
    global SHOW_ALERT, CARD_MODE, VOICE_MODE, QUOTA_PAGE, ELEC_LOW, SVC_BAD
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scale", type=int, default=3)
    parser.add_argument("--alert", action="store_true", help="显示气象预警反色胶囊")
    parser.add_argument("--elec-low", action="store_true", help="电费低电量黑色反色胶囊")
    parser.add_argument("--svc-bad", default="", help="未就绪服务名（如 天气/NTP/MQTT）")
    parser.add_argument("--card", choices=("pc", "media", "offline"), default="pc",
                        help="右栏卡片模式：pc / media / offline")
    parser.add_argument("--voice", choices=("idle", "asr", "reply"), default="idle",
                        help="左栏语音模式：idle / asr / reply")
    parser.add_argument("--provider", choices=("kimi", "gemini", "gemini2"), default="kimi",
                        help="左栏顶部额度页：kimi / gemini(单池) / gemini2(双池)")
    parser.add_argument("--out", default=os.path.join(PROJECT_DIR, "docs", "ui_preview_lvgl.png"))
    args = parser.parse_args()
    SHOW_ALERT = args.alert
    CARD_MODE = args.card
    VOICE_MODE = args.voice
    QUOTA_PAGE = args.provider
    ELEC_LOW = args.elec_low
    SVC_BAD = args.svc_bad
    img = render()
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    img.resize((img.width * args.scale, img.height * args.scale), Image.Resampling.NEAREST).save(args.out)
    print("输出: %s (%dx%d，方案 A 真实 LVGL 字模)" %
          (args.out, img.width * args.scale, img.height * args.scale))


if __name__ == "__main__":
    main()
