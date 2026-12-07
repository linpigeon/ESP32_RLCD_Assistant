#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build_fonts.py — 把 TTF/OTF 字体转换成 LVGL v9 可用的点阵字体 C 文件。

为什么不直接用 LVGL 官方 lv_font_conv：
    官方工具依赖 Node.js / freetype-py，本机没有 Node，而本项目要显示中文字形
    （天气状况、星期、"室内"、"日程"…），必须自己控制「收录哪些字符」，因此这里
    用 Pillow 直接栅格化，输出 LVGL 的 `lv_font_fmt_txt_dsc_t` 结构。

输出特性：
    · bpp = 1         —— RLCD 是纯黑白屏，1bit 点阵既省 Flash 又最锐利
    · bitmap_format   —— PLAIN(0)，不做 RLE 压缩，解码零开销
    · **stride = 0**  —— 不做行对齐；配合"box_w 为 8 的倍数"才是 LVGL 要的形状
    · cmap            —— 单张 SPARSE_FULL 稀疏表，二进制查找，Flash 占用小

★★ 重大坑：1bpp PLAIN 要求 **box_w 是 8 的倍数**，且 stride = 0 ★★

  这两条是一体的，都是为了让 LVGL 的解码器"每行恰好吃掉整数个字节"。
  搞错的唯一现象是**字形散成横条纹**（首行正常、往下逐行错位）。

  1) 先看 stride 字段的定义（lv_font_fmt_txt.h）：
         Bytes to which each line is padded.
           0: means no align and padding
           1: e.g. with bpp=4 lines are aligned to 1 byte
           4, 8, 16, 32, 64: each line is padded to the given byte boundaries
     以及它到解码器的传递（lv_font_fmt_txt.c）：
         if (fdsc->stride == 0) dsc_out->stride = 0;
         else dsc_out->stride = LV_ROUND_UP(dsc_out->box_w, fdsc->stride);
     ⚠ 注意 else 分支里 ROUND_UP 的**单位是 box_w，即像素**，不是字节。

  2) 解码循环（PLAIN / bpp==1）：
         const uint8_t *bitmap_in = &glyph_bitmap[g][bitmap_index];
         int32_t i = 0;
         for (y = 0; y < box_h; y++) {
             uint16_t line_rem = stride_in != 0 ? stride_in : box_w;
             for (x = 0; x < box_w; x++, i++) {
                 i &= 0x7;
                 out[x] = (*bitmap_in) & (0x80 >> i) ? 0xff : 0x00;
                 if (i == 7) { line_rem--; bitmap_in++; }
             }
             if (stride_in) { i = 0; bitmap_in += line_rem; }
         }

     两个关键事实：
       · **每行结束时位指针 i 一定被重置**（`i = 0` 在 `if(stride_in)` 里，
         stride_in==0 时靠 `i &= 0x7` 在下一行第一个像素上绕回 0）。
         1bpp 下 LVGL **没有**"行间连续位流"这种模式。
       · 行末"跳转"的量是 `line_rem`，它是**按字节递减**的，但初值
         **可能是 box_w（像素数）** —— 单位不一致，这正是坑的来源。

  3) 把两条合起来解，只有一种配置能让每行恰好消费整数个字节：

         box_w 是 8 的倍数，且 stride = 0
             → 每行消费 box_w 位 = box_w/8 字节，i 回到 0，指针正好在下一行首
             → line_rem 无关紧要（stride_in==0，不做跳转）
             → ✔ 正确

     ✗ 若 box_w 不是 8 的倍数（连续位流打包）：
          第 k 行从上一行遗留的 bit 偏移开始，每行漂移 box_w % 8 位 → 横条纹。
     ✗ 若改用 stride = 1：
          stride_in = box_w（像素），行末却按此值做**字节**跳转
          → 跳过 (box_w - box_w/8) 个字节，直接读到别的字形 → 更严重的乱码。
          （实测 box_w=6~11 都错，且会读出数据区外。）

     所以正确做法是**把 box_w 补齐到 8 的倍数**：右侧多出来的列是透明的，
     ofs_x 仍用真实 x0，因此字形位置与字距都不变，只是掩码右边多几个空白列。
     代价是点阵数据变大（本工程 6 个字号合计 126KB → 约 176KB），
     换到的是"完全走 LVGL 原生解码路径、不需要任何私有格式"。

  参考：lv_font_conv 产出的 1bpp 字体同样是 stride=0 + 逐行字节对齐；
        LVGL 内置的 Montserrat 用 bpp=4（半字节），其 box_w 为偶数时
        每行恰好 w/2 字节，也是同一个道理。

  定位手段：tools/check_font_decode.py 把上面那段循环原样编译成 host 程序，
  用真实字体数据把字形打成 ASCII —— 形状对不对一眼就能看出来。
  改完生成器务必跑它，别只看"能不能编译"。

用法：
    python tools/build_fonts.py                  # 生成全部字体
    python tools/build_fonts.py --list           # 只打印清单
"""

from __future__ import annotations

import argparse
import os
import struct
import sys
from typing import Dict, List, Sequence, Set, Tuple

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:  # pragma: no cover
    sys.exit("需要 Pillow： python -m pip install pillow")

# --------------------------------------------------------------------------
# 路径
# --------------------------------------------------------------------------
TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)
FONT_OUT_DIR = os.path.join(PROJECT_DIR, "components", "ui", "fonts")

# --------------------------------------------------------------------------
# 字符集
# --------------------------------------------------------------------------

# ASCII 可见字符（时钟同时显示 12/24 小时制，需要 A/P/M 等）
ASCII = "".join(chr(c) for c in range(0x20, 0x7F))

# 界面里会用到的全部中文（新增文案时在这里补字，然后重跑脚本）
CJK_UI = (
    # 星期 / 日期
    "星期一星期二三四五六日天"
    "今天明天后天昨天"
    "年月日号"
    "上午下午凌晨中午晚上早"
    # 天气状况（和风天气 textDay/textNight 常见值）
    "晴多云阴小中大暴雨阵雷冰雹霰"
    "雪暴雪雨夹雪冻雨雾霾沙尘浮扬"
    "风台飓龙卷热浪寒潮降温"
    "无持续风向西北东南偏"
    # 单位 / 指标
    "温度湿度气压能见度风力级体感"
    "摄氏百分空气质量"
    # 预警
    "预警信号色橙黄红蓝白灰黑警报"
    "大风道路结冰干旱高温雷电霜冻"
    "重污染大雾洪地质灾害"
    # 状态栏
    "电量充电已连接未断开室内外"
    "网络时间同步失败正常低"
    "蓝牙无线设置"
    # ★ 拼装/包装类文案的漏网之鱼（由 tools/check_font_coverage.py 扫出）
    #   这些字不是"文案写错了"，而是**没有直接出现在控件调用里**：
    #     · "关闭 / 开启 / 就绪 / 广播中 / 电池" → 状态格的运行时分支
    #     · "数据 / 等待"                        → 页脚 snprintf + strncat
    #     · "第"                                 → view_clock 的序数
    #     · "查看/返回/明日/双击/刷新/切换"       → 经 set_cached() 包装后上屏
    #   旧版覆盖检查只看"直接传给控件的字面量"，上面这些完全没检查到，
    #   于是屏幕上出现一排方框而所有检查都是绿的（已修检查器，见其注释）。
    "关闭开启就绪数据等待第"
    "查看返回明日双击刷新切换"
    "广播电池全标题"
    # 时钟占位文案（view_clock.c 的 "正在校时 ..."）
    "正在校时"
    # 日程
    "日程安排事件会议待办提醒"
    "每天工作日周末重复持续至"
    "添加新增今天明天暂无"
    "点我按键切换页"
    "暂无日程今日无安排"
    # ★ 农历 / 节日（view_schedule.c 的副标题与节日横幅，lunar.c 的节日表）
    #   "廿" 不在 GB2312 一级字库里，而农历 21~29 日写作「廿一…廿九」，
    #   漏了它就会出现一排方框 —— 这行是必须的，别删。
    "农历正冬腊闰廿初"
    "春节元宵端午中秋重阳腊八除夕元旦劳动国庆节"
    # 其它
    "天气获取中请稍候更新时间"
    "北京市上海广州深圳"
    # ★ 下面这几个**只出现在日志/自检文案里**（main.c 的栈水位打印、
    #   自检图案说明），严格说不需要字形。之所以还是收录：
    #   覆盖检查器刻意"宁可多算"（它无法可靠区分"拼装后上屏"与"只进日志"
    #   的缓冲），多收 3 个字约 100 字节，而漏检一次就要多烧一轮固件。
    "余字栈"
)

# 全角标点 + 常用符号（LVGL 图标字形用 ASCII 区间，见 icons.py）
PUNCT = "°℃℉％·—…、。，！？：；（）【】《》“”‘’／"
SYMBOLS = "↑↓←→±×÷≈≤≥"


# --------------------------------------------------------------------------
# ★ 常用字字库（GB2312 一级字，3755 字）
#
# 为什么要它：原来只有 391 个字形，是"每加一处文案就补几个字"攒出来的。
# 结果是——**任何运行时才出现的中文都可能变成方框**：
# 新课表的课程名、新城市的名字、和风返回的天气现象与预警标题……
# 每次都要重跑字体生成，而且往往要等到屏幕上看见了才发现漏字。
#
# 换成 3755 常用字后，现代汉语文本覆盖率 99% 以上，这类问题基本消失。
#
# 为什么用 GB2312 一级字而不是别的表：
#   · 它可以用 Python 原生 gb2312 编解码**确定性生成**，
#     不需要联网下载字表文件，可重复、可审计、可进版本库；
#   · 3755 字按拼音排序，正好是"常用字"这个集合的经典定义；
#   · 覆盖面足够：实测抽查 198 个字，微软雅黑零缺字。
#
# 代价（实测每字形点阵字节）：11px 16B / 14px 22B / 16px 26B / 18px 42B，
# 3755 字 × 5 支 ≈ 515 KB。app 分区还剩 2.3 MB，放得下。
# ★ 56px 时钟字体**不参与**：它只画数字和冒号，见 CLOCK_CHARSET。
# --------------------------------------------------------------------------
def gb2312_level1() -> Set[str]:
    """GB2312 一级汉字（区 0xB0~0xD7，位 0xA1~0xFE），共 3755 字。"""
    out: Set[str] = set()
    for hi in range(0xB0, 0xD8):
        for lo in range(0xA1, 0xFF):
            try:
                out.add(bytes([hi, lo]).decode("gb2312"))
            except UnicodeDecodeError:
                continue        # 该区位没有定义字符
    return out


# 时钟字体（56px）真正会用到的字符。
# 时钟只显示 "08:42" 这种字符串，外加 12 小时制的 AM/PM 与温度降级时的 "°"。
# 原来它跟着走全字符集，白占了 274 个中文字形（约 116 KB）。
CLOCK_CHARSET = "0123456789:°APM"

# 月历单元格 9px 农历/节气微字专用集（仅 ~1 KB，直接内置固件不占 SD 卡）
LUNAR_CHARSET = (
    "初一二三四五六七八九十廿正冬腊闰月"
    "春节元宵端午中秋重阳腊八除夕元旦劳动国庆"
    "小寒大立雨水惊蛰分清明谷夏满芒种至暑处白露霜降雪"
)

# 各字体使用的字符集：'full' = 常用字字库，'clock' = 仅时钟用字，'lunar' = 月历农历微字
FONT_CHARSET_MODE = {
    "cn_digits_56": "clock",
    "cn_digits_46": "clock",
    "cn_digits_40": "clock",
    "cn_lunar_9": "lunar",
}


def ui_dynamic_chars() -> Set[str]:
    """抽出所有"运行时才知道内容"的中文字符，必须自动进字符集。

    两处来源：

    1. 课表（components/app_core/course_table.c）—— tools/ics_to_schedule.py
       从 .ics 生成，课程名与教室名完全由导出文件决定。
       实测第一次导入漏了 47 个字（近/纲/函/楼/梯/Ⅱ…），
       全部课程名与教室名都变方框，而当时所有代码检查都是绿的。

    2. 城市名 —— 来自两处运行时数据：
         · 配置 APP_QWEATHER_CITY_NAME（如"金湾"）
         · 和风 GeoAPI 返回的 location[0].name / adm2 / adm1
           （如 金湾 / 珠海 / 广东省）
       换城市就会换字。实测加入"金湾/珠海"时缺 湾、珠、省、莞 四个字。

    ★ 共同点：这些字符串**不在源码字面量里**，所以 check_font_coverage.py
      那种"扫源码里的中文字面量"的做法永远看不到它们。
      结论：凡是运行时才确定内容的中文，都必须在这里自动收录。

    ⚠ 换城市后请**重跑一次本脚本**（python tools/build_fonts.py）：
      城市名是从 sdkconfig / net_config.h 读出来的，换了配置就要重新生成字体，
      否则新城市名的字可能不在字形集里（会显示成方框）。
      例：改成东莞需要"莞"字，而"金湾"用不到它，所以只在改成东莞后
      重跑才会被收进来。
    """
    import re
    chars: Set[str] = set()

    # ---- 1. 课表 ----
    path = os.path.join(PROJECT_DIR, "components", "app_core", "course_table.c")
    if os.path.exists(path):
        text = open(path, encoding="utf-8", errors="replace").read()
        for field in ("title", "location"):
            for m in re.finditer(r'\.%s = "([^"]*)"' % field, text):
                chars |= {c for c in m.group(1) if ord(c) > 0x7F}

    # ---- 2. 城市名：配置值 + 常见城市/行政区用字 ----
    sdk = os.path.join(PROJECT_DIR, "sdkconfig")
    if os.path.exists(sdk):
        raw = open(sdk, "rb").read()
        for key in ("APP_QWEATHER_CITY_NAME", "APP_QWEATHER_LOCATION"):
            m = re.search((r'CONFIG_%s="([^"]*)"' % key).encode(), raw)
            if m:
                chars |= {c for c in m.group(1).decode("utf-8", "replace")
                          if ord(c) > 0x7F}
    # net_config.h 里的兜底城市名
    nch = os.path.join(PROJECT_DIR, "components", "app_core", "include", "net_config.h")
    if os.path.exists(nch):
        text = open(nch, encoding="utf-8", errors="replace").read()
        for m in re.finditer(r'APP_QWEATHER_(?:CITY|LOC)_DEFAULT\s+"([^"]*)"', text):
            chars |= {c for c in m.group(1) if ord(c) > 0x7F}

    return chars

# --------------------------------------------------------------------------
# 字体规格： (输出名, 字号px, 是否粗体, 用途)
# --------------------------------------------------------------------------
FONT_SPECS: List[Tuple[str, int, bool, str]] = [
    ("cn_digits_56", 56, True, "时钟主数字 88:88"),
    ("cn_digits_46", 46, True, "加大版时钟主数字"),
    ("cn_digits_40", 40, True, "缩小版时钟主数字"),
    ("cn_16", 16, False, "正文：天气状况、日程条目"),
    ("cn_14", 14, False, "次要正文：日期、单位"),
    ("cn_12", 12, False, "小字：标签、状态文字"),
    ("cn_11", 11, False, "极小字：日历数字"),
    ("cn_lunar_9", 9, False, "微字：月历单元格 9px 农历/节日"),
    ("cn_18b", 18, True, "强调：星期、关键数字"),
]

# Windows 常见中文字体，按优先级挑选
FONT_CANDIDATES = [
    r"C:\Windows\Fonts\msyh.ttc",       # 微软雅黑
    r"C:\Windows\Fonts\msyhbd.ttc",     # 微软雅黑 Bold
    r"C:\Windows\Fonts\Deng.ttf",       # 等线
    r"C:\Windows\Fonts\simhei.ttf",     # 黑体
    r"C:\Windows\Fonts\simsun.ttc",     # 宋体
]


def pick_font_path(bold: bool) -> str:
    if bold:
        order = [r"C:\Windows\Fonts\msyhbd.ttc", r"C:\Windows\Fonts\msyh.ttc",
                 r"C:\Windows\Fonts\simhei.ttf", r"C:\Windows\Fonts\simsun.ttc"]
    else:
        order = FONT_CANDIDATES
    for p in order:
        if os.path.exists(p):
            return p
    raise SystemExit("找不到任何中文字体，请修改 FONT_CANDIDATES")


# --------------------------------------------------------------------------
# 字形栅格化
# --------------------------------------------------------------------------
# 超采样倍率与二值化阈值。
#
# 1bpp 屏上"笔画在不在"比"灰度准不准"重要得多：直接从 TTF 灰度按
# >=128 二值化，会把 11~12px 汉字的细横画整条吃掉。实测
# （tools/measure_font_strokes.py，样例 20 个常用字）：
#
#     1x + thr128 : 11px 有 3 个字、12px 有 4 个字、14px 有 1 个字
#                   出现"字形中间整行空白" —— 即笔画被横切
#     3x + thr64  : 11/12/14/16px **全部 0 断笔**
#
# 原因：细横画的灰度峰值本来就低（常在 60~100 之间），单点采样很容易判没；
# 先按 3 倍渲染、再用 BOX（面积平均）降采样，等于"按覆盖率计数"，
# 就不会把它丢掉。代价是笔画更饱满，墨量约 +35% —— 在反射屏上反而更易读。
SUPERSAMPLE = 3
BINARIZE_THRESHOLD = 64

_FONT_PATH = ""      # 由 build_font() 在开始时设置


def rasterize(font_size: int, ch: str, ascent: int):
    """返回 (box_w, box_h, advance_px, ofs_x, ofs_y, 行字节数组)。1bpp 点阵。

    ★ 先超采样再降采样，最后二值化。理由见上面 SUPERSAMPLE 的说明。

    ★★ box_w 会被**补齐到 8 的倍数**（`box_w = ceil(真实宽/8)*8`），
       右侧补出来的列是透明的。这不是为了好看，而是 LVGL 解码器的硬要求，
       推导见下面"为什么 box_w 必须是 8 的倍数"。

    ★ ofs_y 的坐标系（这里踩过坑）：
        LVGL 摆放字形用的是（components/lvgl/lvgl/src/draw/lv_draw_label.c）
            letter_coords.y1 = pos.y + (line_height - base_line) - box_h - ofs_y
        而 (line_height - base_line) 就是 ascent。所以

            glyph_top = ascent - box_h - ofs_y

        要让字形顶边落在 Pillow bbox 给的 y0（相对 ascent 顶、y 向下），
        必须满足

            ofs_y = ascent - box_h - y0

        对"底边正好落在基线"的字形（绝大多数汉字、大写字母、数字）
        有 y0 + box_h == ascent，于是 ofs_y == 0；
        只有带下伸的 g/y/p/q/, 才为负值。

    ★ ofs_x 用**真实**的 x0（不含右侧补齐），这样补齐列只会往右溢出到
      透明区，字形的左边界和字距都不变。
    """
    ss = SUPERSAMPLE
    big_font = ImageFont.truetype(_FONT_PATH, font_size * ss, index=0)
    small_font = ImageFont.truetype(_FONT_PATH, font_size, index=0)

    advance = small_font.getlength(ch)
    bbox = big_font.getbbox(ch)          # 超采样尺度下的 bbox
    if bbox is None:
        return 0, 0, int(round(advance)), 0, 0, []

    x0, y0, x1, y1 = bbox
    real_w = (x1 - x0) // ss             # 真实字形宽度（目标尺度）
    h = (y1 - y0) // ss
    if real_w <= 0 or h <= 0:
        return 0, 0, int(round(advance)), 0, 0, []

    # ★ 补齐到 8 的倍数：见"为什么 box_w 必须是 8 的倍数"
    w = ((real_w + 7) // 8) * 8

    pad = 2
    big = Image.new("L", ((w + 2 * pad) * ss, (h + 2 * pad) * ss), 0)
    ImageDraw.Draw(big).text((pad * ss - x0, pad * ss - y0), ch,
                             font=big_font, fill=255)
    small = big.resize((w + 2 * pad, h + 2 * pad), Image.BOX)   # BOX = 面积平均

    # ★ 打包：**每行恰好 w/8 字节**，字节内 MSB 在左。
    #
    #   w 是 8 的倍数，所以每行正好 w/8 个字节、每行都把整数字节用满，
    #   位图里不存在"半个字节"的行间空隙 —— 这正是解码器要的形状。
    # 9px 微字在 3x BOX 降采样下用 78 阈值，兼顾笔画完整与小字镂空清晰
    thr = 78 if font_size <= 9 else BINARIZE_THRESHOLD
    rows: List[int] = []
    nbytes = w // 8
    for y in range(h):
        for byi in range(nbytes):
            byte = 0
            for bit in range(8):
                x = byi * 8 + bit
                v = small.getpixel((pad + x, pad + y)) if x < w else 0
                if v >= thr:
                    byte |= 0x80 >> bit
            rows.append(byte)

    # ofs_x 用真实 x0（不含右侧补齐），保证字形位置与字距不被补齐影响
    ofs_x = x0 // ss
    ofs_y = ascent - h - (y0 // ss)
    return w, h, int(round(advance)), ofs_x, ofs_y, rows


def build_font(name: str, size: int, bold: bool, charset: Sequence[int], out_dir: str) -> Dict[str, int]:
    global _FONT_PATH
    _FONT_PATH = pick_font_path(bold)
    font = ImageFont.truetype(_FONT_PATH, size, index=0)
    ascent, descent = font.getmetrics()

    glyph_bitmap: List[int] = []
    glyph_dsc: List[Tuple[int, int, int, int, int, int, int]] = []
    # glyph_dsc 表项: (bitmap_index, adv_w_x16, box_w, box_h, ofs_x, ofs_y, bytes_len)

    # glyph 0 = 占位（LVGL 用 index 0 表示「缺字」）
    glyph_dsc.append((0, int(round(size / 2 * 16)), 0, 0, 0, 0, 0))

    cmap_offsets: List[int] = []   # 与 unicodes 一一对应，0 表示缺失
    unicodes: List[int] = []

    for cp in charset:
        ch = chr(cp)
        w, h, adv, ox, oy, rows = rasterize(size, ch, ascent)
        if w == 0 or h == 0:
            # 空白字符（空格等）：有效字形，但没有点阵
            gid = len(glyph_dsc)
            glyph_dsc.append((0, int(round(adv * 16)), 0, 0, 0, 0, 0))
            unicodes.append(cp)
            cmap_offsets.append(gid - 1)   # ★ 见下方 cmap 偏移说明
            continue

        idx = len(glyph_bitmap)
        bitmap_format_nbytes = len(rows)
        glyph_bitmap.extend(rows)
        gid = len(glyph_dsc)
        glyph_dsc.append((idx, int(round(adv * 16)), w, h, ox, oy, bitmap_format_nbytes))
        unicodes.append(cp)
        # ★ cmap 偏移量必须是「相对 glyph_id_start 的偏移」，不是绝对 gid。
        #   LVGL 查表：glyph_id = glyph_id_start + glyph_id_ofs_list[k]
        #   而 glyph_id_start 固定为 1，所以这里要存 gid - 1。
        #   曾经存成绝对 gid，导致**每个字符都取到后一个字形的点阵**
        #   （'0' 画出 '1'、空格画出 '!'），表现为"字形全是垃圾/噪声"。
        cmap_offsets.append(gid - 1)

    if name not in ("cn_12", "cn_digits_56"):
        write_binfont(name, size, ascent, descent, glyph_bitmap, glyph_dsc,
                      unicodes, cmap_offsets)
    write_c(name, size, ascent, descent, glyph_bitmap, glyph_dsc,
            unicodes, cmap_offsets, out_dir)

    return {
        "glyphs": len(glyph_dsc),
        "bitmap_bytes": len(glyph_bitmap),
    }


# --------------------------------------------------------------------------
# LVGL binfont 输出（供 SD 卡上的 lv_binfont_create() 加载）
# --------------------------------------------------------------------------
def write_binfont(name: str, size: int, ascent: int, descent: int,
                  bitmap: Sequence[int],
                  glyph_dsc: Sequence[Tuple[int, int, int, int, int, int, int]],
                  unicodes: Sequence[int], cmap_offsets: Sequence[int]) -> None:
    out_dir = os.path.join(PROJECT_DIR, "assets", "fonts")
    os.makedirs(out_dir, exist_ok=True)
    path = os.path.join(out_dir, name + ".bin")

    header = struct.pack(
        "<I H H H h H h H h h H H B B B B B B B B B B h H",
        1, 3, size, ascent, -descent, ascent, -descent, 0, 0, 0,
        0, 0, 1, 0, 1, 1, 8, 10, 12, 0, 0, 0, -2, 1)
    assert len(header) == 40

    u_sorted = sorted(zip(unicodes, cmap_offsets), key=lambda t: t[0])
    range_start = u_sorted[0][0]
    unicode_list = [u - range_start for u, _ in u_sorted]
    offsets = [o for _, o in u_sorted]
    cmap_table = struct.pack("<I I H H H B B", 28, range_start,
                             unicode_list[-1] + 1, 1, len(unicode_list), 1, 0)
    cmap_data = struct.pack("<I 4s I", 28 + 4 * len(unicode_list),
                            b"cmap", 1) + cmap_table
    cmap_data += b"".join(struct.pack("<H", u) for u in unicode_list)
    cmap_data += b"".join(struct.pack("<H", o) for o in offsets)

    records = []
    for bidx, adv16, bw, bh, ox, oy, nbytes in glyph_dsc:
        bits = ((adv16 & 0xFFF) << 36) | ((ox & 0xFF) << 28) | \
               ((oy & 0xFF) << 20) | ((bw & 0x3FF) << 10) | (bh & 0x3FF)
        records.append(bits.to_bytes(6, "big") + bytes(bitmap[bidx:bidx + nbytes]))
    loca = [8]
    for record in records[:-1]:
        loca.append(loca[-1] + len(record))
    loca_data = struct.pack("<I 4s I", 12 + 4 * len(records), b"loca", len(records))
    loca_data += b"".join(struct.pack("<I", off) for off in loca)
    glyph_data = struct.pack("<I 4s", 8 + sum(len(r) for r in records), b"glyf")
    glyph_data += b"".join(records)

    with open(path, "wb") as f:
        f.write(struct.pack("<I 4s", 48, b"head") + header)
        f.write(cmap_data)
        f.write(loca_data)
        f.write(glyph_data)
    print(f"  [BIN] {name}.bin  {os.path.getsize(path)} B  -> {out_dir}")


# --------------------------------------------------------------------------
# C 代码输出
# --------------------------------------------------------------------------
def _fmt_bytes(data: Sequence[int], per_line: int = 16) -> str:
    out = []
    for i in range(0, len(data), per_line):
        chunk = ", ".join("0x%02x" % b for b in data[i:i + per_line])
        out.append("    " + chunk + ",")
    return "\n".join(out)


def write_c(name: str, size: int, ascent: int, descent: int,
            bitmap: Sequence[int],
            glyph_dsc: Sequence[Tuple[int, int, int, int, int, int, int]],
            unicodes: Sequence[int],
            cmap_offsets: Sequence[int],
            out_dir: str) -> None:
    safe = "lv_font_" + name
    path = os.path.join(out_dir, safe + ".c")

    # 稀疏 cmap：unicode_list 存 rcp（相对 range_start），按升序
    u_sorted = sorted(zip(unicodes, cmap_offsets), key=lambda t: t[0])
    range_start = u_sorted[0][0]
    rcp = [u - range_start for u, _ in u_sorted]
    offs = [o for _, o in u_sorted]

    dsc_lines = []
    for (bidx, adv16, bw, bh, ox, oy, _n) in glyph_dsc:
        dsc_lines.append(
            "    { .bitmap_index = %d, .adv_w = %d, .box_w = %d, .box_h = %d, .ofs_x = %d, .ofs_y = %d },"
            % (bidx, adv16, bw, bh, ox, oy)
        )

    src = f"""/**
 * @file {safe}.c
 * @brief LVGL v9 点阵字体 —— 自动生成，请勿手工编辑。
 *
 * 生成工具 : tools/build_fonts.py
 * 字号     : {size} px      基线: ascent={ascent} descent={descent}
 * 字形数   : {len(glyph_dsc)}      点阵字节: {len(bitmap)}
 * 格式     : 1bpp / PLAIN / SPARSE_FULL cmap
 *
 * 修改字符集或字号后，重新执行： python tools/build_fonts.py
 */

#include "lvgl.h"

#if LV_FONT_FMT_TXT_LARGE == 0
#  define FONT_BITMAP_INDEX_T uint32_t
#else
#  define FONT_BITMAP_INDEX_T uint32_t
#endif

/*-----------------------------
 * 点阵数据（每行按字节对齐，MSB 在左）
 *----------------------------*/
static const uint8_t glyph_bitmap[] = {{
{_fmt_bytes(bitmap)}
}};

/*-----------------------------
 * 字形描述表
 *----------------------------*/
static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {{
{chr(10).join(dsc_lines)}
}};

/*-----------------------------
 * 稀疏字符映射表
 *----------------------------*/
static const uint16_t unicode_list[] = {{
{_fmt_bytes_u16(rcp)}
}};

static const uint16_t glyph_id_ofs_list[] = {{
{_fmt_bytes_u16(offs)}
}};

static const lv_font_fmt_txt_cmap_t cmaps[] = {{
    {{
        .range_start = {range_start},
        .range_length = {rcp[-1] + 1 if rcp else 0},
        .glyph_id_start = 1,
        .unicode_list = unicode_list,
        .glyph_id_ofs_list = glyph_id_ofs_list,
        .list_length = {len(rcp)},
        .type = LV_FONT_FMT_TXT_CMAP_SPARSE_FULL,
    }},
}};

static const lv_font_fmt_txt_dsc_t font_dsc = {{
    .glyph_bitmap = glyph_bitmap,
    .glyph_dsc = glyph_dsc,
    .cmaps = cmaps,
    .kern_dsc = NULL,
    .kern_scale = 0,
    .cmap_num = 1,
    .bpp = 1,
    .kern_classes = 0,
    .bitmap_format = 0,   /* PLAIN */
    .stride = 0,          /* ★ 0 = 不做行对齐；配合"box_w 为 8 的倍数"才正确 */
}};

const lv_font_t {safe} = {{
    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,
    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,
    .line_height = {ascent + descent},
    .base_line = {descent},
    .subpx = LV_FONT_SUBPX_NONE,
    .underline_position = -2,
    .underline_thickness = 1,
    .dsc = &font_dsc,
    .fallback = NULL,
}};
"""
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(src)


def _fmt_bytes_u16(data: Sequence[int], per_line: int = 12) -> str:
    out = []
    for i in range(0, len(data), per_line):
        chunk = ", ".join("%d" % b for b in data[i:i + per_line])
        out.append("    " + chunk + ",")
    return "\n".join(out)


# --------------------------------------------------------------------------
def main() -> int:
    ap = argparse.ArgumentParser(description="生成 LVGL v9 点阵字体")
    ap.add_argument("--list", action="store_true", help="只打印字体清单")
    ap.add_argument("--only", help="只生成名字匹配的字体（逗号分隔）")
    args = ap.parse_args()

    only = set(args.only.split(",")) if args.only else None

    dyn = ui_dynamic_chars()
    gb1 = gb2312_level1()

    # 常用字字库 = GB2312 一级字 ∪ 现有子集 ∪ 运行时动态字
    #
    # 为什么要"并集"而不是直接换成 GB2312 一级字：一级字只有汉字，
    # **不含标点、符号和少量非一级汉字**，直接替换会丢字。实测会丢：
    #   PUNCT   °℃℉％·—…、。，！？：；（）【】《》""''／
    #   SYMBOLS ↑↓←→±×÷≈≤≥
    #   CJK_UI  圳 霰 霾 飓
    #   课表    Ⅱ Ⅲ（罗马数字）
    # 取并集则只增不减，零回归风险，多出来的开销可以忽略。
    base = gb1 | set(CJK_UI) | set(PUNCT) | set(SYMBOLS) | dyn
    charset = sorted({ord(c) for c in (ASCII + "".join(base))})
    clock_charset = sorted({ord(c) for c in CLOCK_CHARSET})
    lunar_charset = sorted({ord(c) for c in LUNAR_CHARSET})

    print(f"常用字字库 : {len(gb1)} 字（GB2312 一级）")
    print(f"并入子集后 : {len(charset)} 个码点"
          f"（其中运行时动态文案 {len(dyn)} 个）")
    print(f"时钟专用集 : {len(clock_charset)} 个码点（{CLOCK_CHARSET!r}）")
    print(f"农历微字集 : {len(lunar_charset)} 个码点")
    print(f"字体来源   : {pick_font_path(False)}")

    if args.list:
        for name, size, bold, use in FONT_SPECS:
            mode = FONT_CHARSET_MODE.get(name, "full")
            n = len(clock_charset) if mode == "clock" else (
                len(lunar_charset) if mode == "lunar" else len(charset)
            )
            print(f"  {name:16s} {size:>3}px  {'Bold' if bold else '    '}  "
                  f"{n:>5} 字形  [{mode}]  {use}")
        return 0

    os.makedirs(FONT_OUT_DIR, exist_ok=True)
    total = 0
    for name, size, bold, use in FONT_SPECS:
        if only and name not in only:
            continue
        mode = FONT_CHARSET_MODE.get(name, "full")
        cs = clock_charset if mode == "clock" else (
            lunar_charset if mode == "lunar" else charset
        )
        st = build_font(name, size, bold, cs, FONT_OUT_DIR)
        total += st["bitmap_bytes"]
        print(f"  [OK] lv_font_{name:14s} {size:>3}px  字形 {st['glyphs']:>5}  "
              f"点阵 {st['bitmap_bytes']:>8} B   ({use})")

    print(f"合计点阵数据 ≈ {total / 1024:.1f} KB")
    print(f"输出目录: {os.path.relpath(FONT_OUT_DIR, PROJECT_DIR)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
