#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
capture_boot_log.py — 抓一次设备串口启动日志，并高亮关键行。

为什么需要它：
    本项目排查显示问题时，最大的时间浪费是"不知道设备到底跑的是哪一版"。
    开机日志里有一行 BUILD STAMP（以及 ESP-IDF 的 Compile time），
    对着它就能确认版本；本脚本用 DTR/RTS 触发一次复位后抓取日志，
    并把和显示/版本/错误相关的行挑出来，避免在几百行启动日志里翻找。

用法：
    python tools/capture_boot_log.py                  # COM16, 抓 15 秒
    python tools/capture_boot_log.py -p COM7 -t 25
    python tools/capture_boot_log.py --raw            # 打印完整日志
"""

from __future__ import annotations

import argparse
import sys
import time

try:
    import serial
except ImportError:  # pragma: no cover
    sys.exit("需要 pyserial： python -m pip install pyserial")

KEYWORDS = (
    "BUILD STAMP", "Compile time", "App version",
    "RLCD 就绪", "位极性", "界面已构建", "自检", "图案",
    "I2C", "SHTC3", "PCF85063", "电池",
    "E (", "W (", "assert", "abort", "rst:",
)


def main() -> int:
    ap = argparse.ArgumentParser(description="抓设备启动日志")
    ap.add_argument("-p", "--port", default="COM16")
    ap.add_argument("-t", "--seconds", type=int, default=15)
    ap.add_argument("--raw", action="store_true", help="打印完整日志")
    ap.add_argument("-o", "--out", help="把完整日志写到文件")
    args = ap.parse_args()

    try:
        s = serial.Serial(args.port, 115200, timeout=0.3)
    except Exception as exc:                       # noqa: BLE001
        print("打开 %s 失败：%s" % (args.port, exc))
        print("（串口被别的程序占用是最常见原因：IDE 的串口终端）")
        return 1

    # DTR -> GPIO0, RTS -> EN；拉 RTS 一次即复位
    s.setDTR(False)
    s.setRTS(True)
    time.sleep(0.15)
    s.setRTS(False)
    time.sleep(0.05)
    s.reset_input_buffer()

    buf = b""
    deadline = time.time() + args.seconds
    while time.time() < deadline:
        chunk = s.read(4096)
        if chunk:
            buf += chunk
    s.close()

    text = buf.decode("utf-8", errors="replace")
    if args.out:
        open(args.out, "w", encoding="utf-8", newline="\n").write(text)
        print("完整日志已写入:", args.out)

    if args.raw:
        print(text)
    else:
        print("抓取 %d 字节；关键行：" % len(buf))
        for line in text.splitlines():
            if any(k in line for k in KEYWORDS):
                print("  " + line.strip())
        print("")
        print("（完整日志用 --raw，或 --out 存文件）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
