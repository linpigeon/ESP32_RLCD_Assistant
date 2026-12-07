# -*- coding: utf-8 -*-
"""验证和风 JWT 私钥，并生成一个可用于实测的 Ed25519 JWT。

和风 JWT 规格（dev.qweather.com/docs/configuration/authentication/）：
    header : {"alg":"EdDSA","kid":"<凭据ID>"}
    payload: {"sub":"<项目ID>","iat":<签发时间>,"exp":<过期时间>}
    签名   : Ed25519(header_b64 + "." + payload_b64)
    base64url 无填充
    有效期最长 24 小时
"""
import base64
import json
import sys
import time

PEM = r"D:\Project\ESP32_Assistant\HeFeng_JSON Web\ed25519-private.pem"


def b64url(b: bytes) -> str:
    return base64.urlsafe_b64encode(b).rstrip(b"=").decode()


def main() -> int:
    raw = open(PEM, "rb").read()
    lines = [l.strip() for l in raw.decode().splitlines()
             if l.strip() and not l.startswith("-----")]
    der = base64.b64decode("".join(lines))
    print("PKCS#8 DER 长度:", len(der))
    print("DER:", der.hex())
    print()

    # PKCS#8: SEQUENCE { INTEGER 0, SEQUENCE { OID 1.3.101.112 }, OCTET STRING { OCTET STRING seed(32) } }
    oid_ed25519 = bytes.fromhex("06032b6570")
    print("含 Ed25519 OID (1.3.101.112):", oid_ed25519 in der)

    # 提取 32 字节种子：末尾的 0x20 04 22 04 20 后面跟 32 字节
    marker = bytes.fromhex("04220420")
    i = der.find(marker)
    if i < 0:
        print("没找到私钥种子的固定前缀 04 22 04 20")
        return 1
    seed = der[i + len(marker): i + len(marker) + 32]
    print("私钥种子 (32B):", seed.hex())
    if len(seed) != 32:
        print("种子长度异常:", len(seed))
        return 1

    # 用 cryptography 库（如果有）或 nacl 做真实签名校验
    signer = None
    try:
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
        from cryptography.hazmat.primitives import serialization

        k = serialization.load_pem_private_key(raw, password=None)
        pub = k.public_key().public_bytes(
            encoding=serialization.Encoding.Raw,
            format=serialization.PublicFormat.Raw)
        signer = k.sign
        print("公钥 (32B)     :", pub.hex())
    except Exception as e:
        print("cryptography 库不可用:", e)

    if signer is None:
        print("\n无法签名（缺 cryptography 库）—— 但仍可打印密钥信息供核对。")
        print("请 pip install cryptography 后重跑，以便生成可实测的 JWT。")
        return 0

    # 生成一个 JWT 需要 kid / sub
    if len(sys.argv) < 3:
        print()
        print("要生成 JWT 请提供凭据 ID 与项目 ID：")
        print("  python tools/qweather_jwt.py <KID> <SUB> [有效期秒] [--test]")
        print()
        print("  KID  控制台 -> 设置 -> JSON Web Token 页面上的凭据 ID")
        print("  SUB  控制台 -> 项目管理 -> 项目 ID")
        print("  --test  生成后顺便打一次和风 API，验证密钥+kid+sub 是否匹配")
        return 0

    kid, sub = sys.argv[1], sys.argv[2]
    ttl = 900
    do_test = "--test" in sys.argv
    for a in sys.argv[3:]:
        if a.isdigit():
            ttl = int(a)
    now = int(time.time())
    header = {"alg": "EdDSA", "kid": kid}
    payload = {"sub": sub, "iat": now, "exp": now + ttl}
    signing_input = (b64url(json.dumps(header, separators=(",", ":")).encode())
                     + "." +
                     b64url(json.dumps(payload, separators=(",", ":")).encode()))
    sig = signer(signing_input.encode())
    token = signing_input + "." + b64url(sig)

    print()
    print("kid      :", kid)
    print("sub      :", sub)
    print("iat/exp  :", now, now + ttl)
    print()
    print("JWT:")
    print(token)

    if do_test:
        print()
        print("=== 用该 JWT 打和风 API 验证 ===")
        import gzip
        import io as _io
        import re as _re
        import ssl as _ssl
        import urllib.request

        raw_cfg = _io.open("sdkconfig", "rb").read()
        m = _re.search(rb'CONFIG_APP_QWEATHER_HOST="([^"]*)"', raw_cfg)
        host = m.group(1).decode().replace("https://", "").replace("http://", "").rstrip("/")
        m = _re.search(rb'CONFIG_APP_QWEATHER_LOCATION="([^"]*)"', raw_cfg)
        loc = m.group(1).decode()

        def call(path):
            url = "https://%s%s" % (host, path)
            req = urllib.request.Request(url)
            req.add_header("Authorization", "Bearer " + token)
            req.add_header("Accept-Encoding", "gzip")
            print("GET", url)
            try:
                with urllib.request.urlopen(req, timeout=20,
                                            context=_ssl.create_default_context()) as r:
                    body = r.read()
                    if r.headers.get("Content-Encoding") == "gzip":
                        body = gzip.decompress(body)
                    print("  HTTP", r.status, "->", body[:300].decode("utf-8", "replace"))
            except urllib.error.HTTPError as e:
                body = e.read()
                if e.headers.get("Content-Encoding") == "gzip":
                    try:
                        body = gzip.decompress(body)
                    except Exception:
                        pass
                print("  HTTP", e.code, "->", body[:300].decode("utf-8", "replace"))
            except Exception as e:
                print("  失败:", type(e).__name__, e)

        call("/geo/v2/city/lookup?location=%s&lang=zh" % loc)
        if "," in loc:
            lat, lon = loc.split(",", 1)
        else:
            lat, lon = "23.05", "113.75"
        call("/weather/v1/current/%s/%s?lang=zh" % (lat, lon))

    return 0


if __name__ == "__main__":
    sys.exit(main())
