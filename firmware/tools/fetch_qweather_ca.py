#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
fetch_qweather_ca.py — 抓取和风天气 API Host 的证书链，生成可直接内嵌的 CA 证书头文件。

为什么需要这个脚本：
    和风的 API Host（*.re.qweatherapi.com）在 2026 年切到了
    **Let's Encrypt 新的 "Root YR" 体系**：

        叶证书  CN=*.re.qweatherapi.com
        中间    C=US, O=Let's Encrypt, CN=YR2
        根      C=US, O=ISRG, CN=Root YR        （由 ISRG Root X1 交叉签名）

    而 ESP-IDF 6.1 自带的 CA bundle（components/mbedtls/esp_crt_bundle/
    cacrt_all.pem，145 张根）**不包含 Root YR** —— 它只到 ISRG Root X1。
    于是在设备上表现为：

        esp-x509-crt-bundle: PSA signature verification failed (-141)
        esp-x509-crt-bundle: Certificate matched but signature verification failed
        weather: 请求失败 ... ESP_ERR_HTTP_CONNECT

    这个失败**看起来像网络问题**，实际是信任锚缺失。

    更麻烦的是：服务器**只发叶证书 + 中间证书**，不发 Root YR，
    所以没法指望链自己补全 —— 必须把它钉进固件。

本脚本做的事：
    1. 连到 API Host，把服务器发下来的整条链抓下来；
    2. 找出其中的根（subject == issuer 的自签根，或"由已知根交叉签名"的那张）；
    3. 生成 C 头文件，把这几张证书以 PEM 字符串形式内嵌，
       供 weather_client.c 用 esp_http_client 的 cert_pem 字段指定。

用法：
    python tools/fetch_qweather_ca.py                          # 默认 Host
    python tools/fetch_qweather_ca.py --host xxx.re.qweatherapi.com
    python tools/fetch_qweather_ca.py --print                  # 顺便打印证书主题
"""

from __future__ import annotations

import argparse
import io
import os
import socket
import ssl
import subprocess
import sys
import tempfile

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.dirname(TOOLS_DIR)
OUT_PATH = os.path.join(PROJECT_DIR, "components", "app_core", "include",
                        "qweather_ca.h")

DEFAULT_HOST = "n92k5qhnmh.re.qweatherapi.com"


def grab_chain(host: str, port: int = 443) -> list[str]:
    """用 openssl s_client 抓整条链（比 Python 的 ssl 更容易拿到全部证书）。"""
    cmd = ["openssl", "s_client", "-connect", "%s:%d" % (host, port),
           "-servername", host, "-showcerts"]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=30,
                           stdin=subprocess.DEVNULL)
    except FileNotFoundError:
        sys.exit("找不到 openssl（PATH 里没有）。装一个或用 --pem 传入已有的 PEM 链。")
    out = r.stdout + r.stderr
    import re
    certs = re.findall(r"-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----",
                       out, re.S)
    if not certs:
        sys.exit("没能从 %s 抓到证书；openssl 输出：\n%s" % (host, out[:800]))
    return certs


def cert_info(pem: str) -> tuple[str, str]:
    """返回 (subject, issuer)。"""
    with tempfile.NamedTemporaryFile("w", suffix=".pem", delete=False,
                                     encoding="ascii") as f:
        f.write(pem)
        path = f.name
    try:
        r = subprocess.run(["openssl", "x509", "-in", path, "-noout",
                            "-subject", "-issuer"],
                           capture_output=True, text=True, timeout=20)
        subj = issuer = ""
        for line in (r.stdout + r.stderr).splitlines():
            if line.startswith("subject="):
                subj = line[len("subject="):].strip()
            elif line.startswith("issuer="):
                issuer = line[len("issuer="):].strip()
        return subj, issuer
    finally:
        os.unlink(path)


def main() -> int:
    ap = argparse.ArgumentParser(description="生成和风 API Host 的 CA 头文件")
    ap.add_argument("--host", default=DEFAULT_HOST)
    ap.add_argument("--out", default=OUT_PATH)
    ap.add_argument("--print", dest="do_print", action="store_true")
    args = ap.parse_args()

    print("抓取 %s 的证书链 ..." % args.host)
    chain = grab_chain(args.host)
    print("抓到 %d 张证书" % len(chain))

    keep = []
    for i, pem in enumerate(chain):
        subj, issuer = cert_info(pem)
        self_signed = (subj == issuer)
        # 服务器发下来的顺序是 叶 -> 中间 -> 根。
        # 第 0 张是叶证书（CN=主机名），**不能**当 CA 用，必须排除；
        # 其余全部保留（中间证书 + 根）：服务器不一定每次都发全，
        # 而且 IDF 的 bundle 里正好缺 Root YR 这一环。
        is_leaf = (i == 0)
        tag = "叶子(排除)" if is_leaf else ("自签根" if self_signed else "中间/交叉签名")
        print("  [%d] %-12s subject=%s" % (i, tag, subj))
        if args.do_print:
            print("        issuer =%s" % issuer)
        if not is_leaf:
            keep.append((pem, subj, issuer))

    if not keep:
        sys.exit("除了叶子证书没有别的证书可用 —— 服务器没发链，"
                 "请用 --pem 手工提供 Root YR")

    lines = []
    lines.append("/**")
    lines.append(" * @file qweather_ca.h")
    lines.append(" * @brief 和风天气 API Host 的 CA 证书（**由 tools/fetch_qweather_ca.py 生成，勿手改**）。")
    lines.append(" *")
    lines.append(" * 源 Host : %s" % args.host)
    lines.append(" * 证书数  : %d" % len(keep))
    lines.append(" *")
    lines.append(" * ★ 为什么必须内嵌：")
    lines.append(" *   和风在 2026 年切到了 Let's Encrypt 新的 \"Root YR\" 体系，")
    lines.append(" *   而 ESP-IDF 6.1 自带的 CA bundle（cacrt_all.pem，145 张根）")
    lines.append(" *   **不含 Root YR**，只到 ISRG Root X1。设备端表现为：")
    lines.append(" *       esp-x509-crt-bundle: PSA signature verification failed (-141)")
    lines.append(" *       weather: 请求失败 ... ESP_ERR_HTTP_CONNECT")
    lines.append(" *   看起来像网络问题，实际是信任锚缺失；而且服务器只发叶证书与中间证书，")
    lines.append(" *   链不会自己补全，所以只能把这几张钉进固件。")
    lines.append(" *")
    lines.append(" * 重新生成： python tools/fetch_qweather_ca.py")
    lines.append(" */")
    lines.append("")
    lines.append("#pragma once")
    lines.append("")
    for idx, (pem, subj, issuer) in enumerate(keep):
        # ★ 符号名不能用 subject 直接拼：里面有单引号（Let's Encrypt）
        #   和等号，会生成非法的 C 标识符。用序号 + 清洗后的字符。
        import re as _re
        safe = _re.sub(r"[^A-Za-z0-9]+", "_", subj).strip("_")
        lines.append("/* subject: %s" % subj)
        lines.append("   issuer : %s */" % issuer)
        lines.append('static const char QWEATHER_CA_%d_%s[] =' % (idx, safe))
        for ln in pem.strip().splitlines():
            lines.append('    "%s\\n"' % ln.strip())
        lines.append("    ;")
        lines.append("")
    # 汇总成一个可直接给 esp_http_client.cert_pem 的字符串
    lines.append("/* 传给 esp_http_client 的 cert_pem（多张证书直接拼接即可） */")
    lines.append("static const char QWEATHER_CA_PEM[] =")
    for pem, _s, _i in keep:
        for ln in pem.strip().splitlines():
            lines.append('    "%s\\n"' % ln.strip())
    lines.append("    ;")
    lines.append("")

    io.open(args.out, "w", encoding="utf-8", newline="\n").write("\n".join(lines))
    print("\n已写入: %s（%d 张证书，%d 字节）"
          % (os.path.relpath(args.out, PROJECT_DIR), len(keep),
             os.path.getsize(args.out)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
