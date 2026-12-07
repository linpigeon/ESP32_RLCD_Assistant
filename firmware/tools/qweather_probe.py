# -*- coding: utf-8 -*-
"""从电脑直接打和风 API，确认账号/接口/Host 链路是否正常。

只做诊断，不改工程。用旧式 X-QW-Api-Key 认证（key 从 sdkconfig 读）。
"""
import gzip
import io
import json
import re
import ssl
import sys
import urllib.request

SDK = "sdkconfig"


def read_cfg(name: str) -> str:
    raw = io.open(SDK, "rb").read()
    m = re.search((r'CONFIG_%s="([^"]*)"' % name).encode(), raw)
    return m.group(1).decode("utf-8") if m else ""


host = read_cfg("APP_QWEATHER_HOST").replace("https://", "").replace("http://", "").rstrip("/")
key = read_cfg("APP_QWEATHER_KEY")
loc = read_cfg("APP_QWEATHER_LOCATION")
print("host =", host)
print("key  =", key[:6] + "..." + key[-4:] if len(key) > 10 else "(空)")
print("loc  =", loc)
print()


def get(path: str, auth: str = "key") -> None:
    url = "https://%s%s" % (host, path)
    req = urllib.request.Request(url)
    if auth == "key":
        req.add_header("X-QW-Api-Key", key)
    req.add_header("Accept-Encoding", "gzip")
    print("GET", url)
    try:
        with urllib.request.urlopen(req, timeout=20,
                                    context=ssl.create_default_context()) as r:
            body = r.read()
            if r.headers.get("Content-Encoding") == "gzip":
                body = gzip.decompress(body)
            print("  HTTP", r.status, "->", body[:400].decode("utf-8", "replace"))
    except urllib.error.HTTPError as e:
        body = e.read()
        if e.headers.get("Content-Encoding") == "gzip":
            try:
                body = gzip.decompress(body)
            except Exception:
                pass
        print("  HTTP", e.code, "->", body[:400].decode("utf-8", "replace"))
    except Exception as e:
        print("  失败:", type(e).__name__, e)
    print()


# 1) 城市查询（旧的 v7 路径 + 我们的 loc）
get("/geo/v2/city/lookup?location=%s&lang=zh" % loc)
# 2) 实时天气：先按我们代码里的 v1 路径
if "," in loc:
    lat, lon = loc.split(",", 1)
else:
    lat, lon = "23.05", "113.75"   # 珠三角，仅用于探路
get("/weather/v1/current/%s/%s?lang=zh" % (lat, lon))
