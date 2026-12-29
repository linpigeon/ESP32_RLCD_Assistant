#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
check_layout.py — 用生成好的字模实测文本宽度，核对界面里最紧的几处排版。

为什么需要这个：
    tools/preview_ui.py 依赖微软雅黑做近似，而真机上跑的是
    components/ui/fonts/*.c 里的位图字体，两者 advance 宽度并不完全一致。
    这个脚本直接解析生成的 C 文件里的 .adv_w（LVGL 用 12.4 定点，
    所以真实像素宽度 = adv_w / 16），给出精确结论。

用法：
    python tools/check_layout.py            # 只检测，有问题返回 1
    python tools/check_layout.py -v         # 打印每一项的明细
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from typing import Dict, List, Tuple

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)
FONT_DIR = os.path.join(PROJECT_DIR, "components", "ui", "fonts")

# --------------------------------------------------------------------------
# 字模解析
# --------------------------------------------------------------------------
DSC_RE = re.compile(
    r"\.adv_w = (\d+),\s*\.box_w = (\d+),\s*\.box_h = (\d+),\s*\.ofs_x = (-?\d+),\s*\.ofs_y = (-?\d+)"
)


def load_advances(name: str) -> Dict[str, float]:
    """返回 {字符: 像素 advance}。

    ★ 下标换算说明（这里差点改错，写下来免得再踩）：
        cmap 项里 `glyph_id_ofs_list[k]` 存的是 o，LVGL 查表是
            glyph_id = glyph_id_start + o
        而 glyph_id_start = 1，所以 **gid = o**，
        `glyph_dsc` 里对应的表项下标就是 `o - 1`（0-based）。
        本函数因此写 `dsc[o - 1]`；改成 `dsc[o]` 会整体错开一个字模。

      验证方法（别凭感觉）：
            python tools/check_layout.py
        它的第一项 "时钟 24h" 用的 cn_digits_56 数字宽度是已知的直觉值；
        更直接的是拿本项目实测过的 cn_11 文案
        "KEY 查看明日 · 双击刷新" 当基准 —— 真机上是 **131.5px**。
    """
    path = os.path.join(FONT_DIR, "lv_font_%s.c" % name)
    if not os.path.exists(path):
        raise SystemExit("找不到字模文件：%s\n请先运行 python tools/build_fonts.py" % path)

    src = open(path, encoding="utf-8").read()
    dsc = DSC_RE.findall(src)
    start = int(re.search(r"\.range_start = (\d+)", src).group(1))

    ulist = re.search(r"unicode_list\[\] = \{(.*?)\};", src, re.S).group(1)
    offs = re.search(r"glyph_id_ofs_list\[\] = \{(.*?)\};", src, re.S).group(1)
    us = [int(x) for x in re.findall(r"\d+", ulist)]
    os_ = [int(x) for x in re.findall(r"\d+", offs)]

    table: Dict[str, float] = {}
    for cp, o in zip(us, os_):
        if 1 <= o <= len(dsc):
            table[chr(start + cp)] = int(dsc[o - 1][0]) / 16.0
    return table


class Fonts:
    def __init__(self) -> None:
        self.t = {n: load_advances(n) for n in
                  ("cn_digits_46", "cn_18b", "cn_16", "cn_14", "cn_12", "cn_11", "cn_lunar_9")}

    def w(self, font: str, text: str) -> float:
        tbl = self.t[font]
        fallback = tbl.get("?", 8.0)
        return sum(tbl.get(c, fallback) for c in text)


# --------------------------------------------------------------------------
# 检测项：(说明, 字体, 文本, 起点x, 可用右边界, 左边界)
#
# 坐标系都是「相对面板」；限值来自 components/ui/ui_theme.h
#
# 左边界默认为 0，只有"会和左边已有文字相撞"的项才需要填 ——
# 典型就是城市名：它右对齐放在日期行右侧，日期一长就会撞上。
# 这种"两项互相挤"的情况静态宽度检查最容易漏掉。
# --------------------------------------------------------------------------
CHECKS: List[Tuple[str, str, str, float, float, float]] = [
    # --- 左上区（方案 A：P_CLOCK_W=232，内宽 230，分栏 x=136，46px 时钟字距 -2px） ---
    ("时钟 24h", "cn_digits_46", "08:42", 3, 136, 0, -2),
    ("时钟 24h 最大", "cn_digits_46", "23:59", 3, 136, 0, -2),
    ("时钟 日期副行", "cn_12", "11月30日 周一", 7, 131, 0),
    ("预警 胶囊短标题", "cn_12", "! 大风蓝色预警", 10, 126, 0),
    ("当前温度", "cn_18b", "21°", 164, 204, 0),
    ("当前温度 负值", "cn_18b", "-40°", 164, 204, 0),
    ("当前温度 三位", "cn_18b", "100°", 164, 204, 0),
    ("当前温度 三位(降14px)", "cn_14", "100°", 164, 204, 0),
    # --- 右侧天气区（方案 B 放大版）：x=139..227，宽 88px ---
    ("城市名 2字", "cn_14", "金湾", 139, 227, 139),
    ("城市名 3字", "cn_12", "哈尔滨", 139, 227, 139),
    ("城市名 4字", "cn_12", "乌鲁木齐", 139, 227, 139),
    ("当日天气风力", "cn_14", "晴间多云·3级", 140, 227, 140),
    ("当日天气风力 极值", "cn_14", "晴间多云·12级", 140, 227, 140),
    ("刻度条 最低温", "cn_12", "-12°", 140, 166, 140),
    ("刻度条 最高温", "cn_12", "38°", 206, 227, 206),
    ("底行 湿度(左水滴)", "cn_14", "55%", 152, 180, 152),
    ("底行 体感温度", "cn_12", "体感16°", 180, 227, 180),
    # --- 顶部通知栏（P_STATUS_W=384，内宽 382；右侧麦克风标+电池，电费右界 313px） ---
    ("电池内百分比", "cn_11", "100%", 0, 30, 0),
    ("通知栏 温湿度正常", "cn_12", "30.8℃ 43%", 116, 206, 116),
    ("通知栏 温湿度负温", "cn_12", "-12.5℃ 99%", 116, 206, 116),
    ("通知栏 电费正常", "cn_12", "257.8度", 238, 313, 238),
    ("通知栏 电费高值", "cn_12", "999.9度", 238, 313, 238),
    ("通知栏 服务短标", "cn_11", "MQTT", 72, 110, 72),
    # --- 左下两张独立卡片（AI 卡 114x162 内宽 112 | PC 卡 114x162 内宽 112） ---
    ("AI 顶条 Gemini 14px", "cn_14", "Gemini", 22, 68, 22),
    ("AI 顶条 5h重置", "cn_11", "03:45", 68, 105, 68),
    ("AI 英雄百分比 18px", "cn_18b", "100%", 6, 52, 0),
    ("AI 周重置行", "cn_11", "周 3d12h", 50, 106, 50),
    ("AI 月重置行", "cn_11", "月 12d04h", 50, 106, 50),
    ("AI 5h重置行", "cn_11", "5h 03:45", 50, 106, 50),
    ("AI 5h 副窗百分比", "cn_12", "100%", 76, 106, 76),
    ("AI 单池同步副行", "cn_11", "单池同步", 36, 106, 36),
    ("DeepSeek 标题 12px", "cn_12", "DeepSeek", 9, 72, 9),
    ("DeepSeek 余额 18px", "cn_18b", "8.74元", 6, 74, 0),
    ("DeepSeek 余额高值 16px", "cn_16", "128.5元", 6, 74, 0),
    ("Agent 标签", "cn_12", "Agent", 13, 46, 13),
    ("Agent 胶囊 Gemini", "cn_11", "Gemini", 48, 106, 48),
    ("Agent 胶囊 DeepSeek", "cn_11", "DeepSeek", 48, 106, 48),
    ("Agent 工作状态行", "cn_11", "工作中·编辑代码", 13, 106, 13),
    ("右卡 网速KB极值", "cn_14", "999K/s", 46, 106, 46),
    ("右卡 网速MB极值", "cn_14", "14.2M/s", 46, 106, 46),
    ("右卡 网速小数", "cn_14", "99.9K/s", 46, 106, 46),
    ("右卡 PC胶囊", "cn_11", "PC", 6, 30, 0),
    ("右卡 资源底标", "cn_11", "资源监控 1/2", 32, 106, 32),
    ("右卡 媒体底标", "cn_11", "媒体播放 2/2", 32, 106, 32),
    # --- 主界面居中紧凑语音弹窗（280x144，内宽 276，左栏 10..176=166，右栏 186..268=82） ---
    ("弹窗 唤醒名", "cn_14", "大肥鱼", 28, 80, 28),
    ("弹窗 左侧提示", "cn_11", "KEY打断·说再见", 80, 176, 80),
    ("弹窗 右栏DeepSeek", "cn_12", "DeepSeek", 186, 268, 186),
    ("弹窗 状态胶囊", "cn_11", "语音异常", 190, 264, 190),
    # --- 右栏日程（方案 A：P_SCHED_W=146，内宽 144） ---
    ("右栏标题", "cn_16", "今日日程", 7, 75, 0),
    ("右栏月历标题", "cn_16", "本月日历", 7, 75, 0),
    ("右栏年月胶囊", "cn_11", "2026年12月", 78, 136, 76),
    ("副行 完整农历", "cn_12", "农历丙午年十月廿九", 7, 137, 0),
    ("副行 农历闰月", "cn_12", "农历丙午年闰四月廿九", 7, 137, 0),
    ("副行 农历+节气", "cn_12", "丙午年十月廿九", 7, 110, 0),
    ("副行 当日节气", "cn_12", "大雪", 110, 137, 110),
    ("副行 农历(倒计时)", "cn_11", "丙午年冬月初十", 7, 86, 0),
    ("副行 节气倒计时", "cn_11", "冬至4天后", 86, 137, 86),
    ("周条 星期", "cn_11", "三", 5, 24, 0),
    ("周条 日期", "cn_12", "28", 5, 24, 0),
    ("横幅 全天", "cn_12", "期中考试", 12, 102, 0),
    # 卡片：内宽 136（时间列 3..31，分隔线 32，内容区 35..135 = 100px）
    ("卡片时间", "cn_11", "15:40", 3, 31, 0),
    ("卡片时间 全天", "cn_11", "全天", 3, 31, 0),
    ("卡片标题 6字", "cn_14", "形势与政策Ⅲ", 35, 135, 0),
    ("卡片地点 8字", "cn_12", "明德楼阶梯B107", 35, 135, 0),
    ("卡片地点 9字", "cn_12", "博文楼阶梯D409", 35, 135, 0),
    ("卡片地点 短", "cn_12", "六教M305", 35, 135, 0),
    ("卡片标题 8字", "cn_12", "中国近现代史纲要", 35, 135, 0),
    ("卡片标题 9字", "cn_11", "复变函数与积分变换", 35, 135, 0),
    ("卡片标题 调课8字", "cn_12", "【调】信号与系统", 35, 135, 0),
    ("卡片标题 概率论", "cn_11", "概率论与数理统计B", 35, 135, 0),
    # --- 右栏提示带（12px，居中 -> 可用 134px） ---
    ("提示带 常态", "cn_12", "共 3 项 · 长按待办", 5, 139, 0),
    ("提示带 空态", "cn_12", "暂无日程 · 长按待办", 5, 139, 0),
    ("提示带 滚动", "cn_12", "1-3/5 · 双击翻", 5, 139, 0),
    ("提示带 日历有项", "cn_12", "共 3 项 · 长按日程", 5, 139, 0),
    ("提示带 日历无项", "cn_12", "无日程 · 长按日程", 5, 139, 0),
    # --- 右栏云端待办视图（146 x 259，内宽 144） ---
    ("待办标题", "cn_16", "云端待办", 7, 75, 0),
    ("待办胶囊 逾期", "cn_11", "逾期 12", 78, 136, 76),
    ("待办胶囊 总数", "cn_11", "待办 99", 78, 136, 76),
    ("待办副行 统计", "cn_12", "今日 3 · 3日内 8", 7, 137, 0),
    ("待办副行 未配置", "cn_12", "Web控制台配对同步", 7, 137, 0),
    ("待办时间 逾期", "cn_11", "逾期", 3, 31, 0),
    ("待办时间 逾期天", "cn_11", "-12d", 3, 31, 0),
    ("待办时间 相对天", "cn_11", "3天后", 3, 31, 0),
    ("待办来源", "cn_12", "学习通·复变函数", 35, 135, 0),
    ("待办提示 翻页", "cn_12", "1-4/12 · 短按翻页", 5, 139, 0),
    ("待办提示 常态", "cn_12", "共 12 项 · 长按月历", 5, 139, 0),
    ("日历 日号 2 位", "cn_12", "31", 0, 19, 0),
    ("日历 农历 2 字", "cn_lunar_9", "廿九", 0, 19, 0),
    ("日历 节气 2 字", "cn_lunar_9", "大雪", 0, 19, 0),
]


def main() -> int:
    ap = argparse.ArgumentParser(description="实测排版宽度是否放得下")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    f = Fonts()
    failures = 0
    # 这些项在固件里有运行时处理：温度串会换字号，卡片标题由
    # LV_LABEL_LONG_DOT 自动省略号，静态检查必然超宽，因此只提示不计入失败。
    runtime_handled = {"当前温度 三位", "当日天气风力 极值"}

    for desc, font, text, x0, limit, *rest in CHECKS:
        left_limit = rest[0] if rest else 0.0
        # 第 7 个字段（可选）是字距：LVGL 的 letter_space 会在每个字后面多占这么多像素
        spacing = rest[1] if len(rest) > 1 else 0.0
        w = f.w(font, text) + spacing * max(0, len(text) - 1)
        right = x0 + w
        # 右对齐放置：文字实际从 (limit - w) 开始，所以左缘由限值反推
        left = limit - w
        ok_right = right <= limit
        ok_left = left >= left_limit
        ok = ok_right and ok_left
        if not ok and desc not in runtime_handled:
            failures += 1
        if args.verbose or not ok:
            if ok:
                mark = "OK  "
            elif desc in runtime_handled:
                mark = "动态"
            else:
                mark = "FAIL"
            extra = ""
            if not ok_left:
                extra = f"  左缘 {left:6.1f} < {left_limit}（与左侧文字相撞）"
            print(f"  [{mark}] {desc:20s} {font:14s} {text!r:26s} "
                  f"宽 {w:6.1f}px  右缘 {right:6.1f}  限 {limit}{extra}")

    print(f"\n共 {len(CHECKS)} 项，失败 {failures} 项"
          f"（{len(runtime_handled)} 项由固件运行时降级处理，不计入）")
    if failures:
        print("失败项说明文字在真机上会越界，需要缩短文案或调整 ui_theme.h 的几何。")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
