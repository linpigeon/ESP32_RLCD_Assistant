# -*- coding: utf-8 -*-
"""ESP32 Assistant UDP/BLE 共享数据包编解码。"""

import hashlib
import hmac
import json
import struct

HEADER_SIZE = 64
MAX_PACKET_SIZE = 1024
ACK_SIZE = 12
VIEWS = {None: 0, "overview": 1, "resources": 2, "quotas": 3, "ai": 4, "media": 5}
STATUS_TEXT = {
    1: "请求格式或字段非法",
    2: "HMAC 鉴权失败",
    3: "重复或乱序序号",
    4: "设备正忙",
    5: "设备内部错误",
}


def build_packet(token: str, session_id: str, seq: int, payload: dict, view: str | None = None) -> bytes:
    if len(token) != 64 or any(c not in "0123456789abcdef" for c in token):
        raise ValueError("管理令牌必须是 64 位小写十六进制")
    if len(session_id) != 32 or any(c not in "0123456789abcdef" for c in session_id):
        raise ValueError("session_id 必须是 32 位小写十六进制")
    if not 1 <= seq <= 0xFFFFFFFF:
        raise ValueError("seq 超出 uint32 范围")
    if view not in VIEWS:
        raise ValueError("view 非法")
    body = json.dumps(payload, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    if not body or HEADER_SIZE + len(body) > MAX_PACKET_SIZE:
        raise ValueError("UDP/BLE 数据包超过 1024 字节")
    session_raw = bytes.fromhex(session_id)
    header = struct.pack("<4sBBH16sIHBB", b"EAH1", 1, 0, HEADER_SIZE,
                         session_raw, seq, len(body), VIEWS[view], 0)
    tag = hmac.new(token.encode("ascii"), header + body, hashlib.sha256).digest()
    return header + tag + body


def make_ack(seq: int, status: int = 0) -> bytes:
    return struct.pack("<4sIB3x", b"EAK1", seq, status)


def parse_ack(packet: bytes, expected_seq: int) -> dict:
    if len(packet) != ACK_SIZE:
        raise ValueError("ACK 长度错误")
    magic, seq, status = struct.unpack("<4sIB3x", packet)
    if magic != b"EAK1" or seq != expected_seq:
        raise ValueError("ACK 序号不匹配")
    if status != 0:
        raise RuntimeError(STATUS_TEXT.get(status, f"设备错误 {status}"))
    return {"ok": True, "seq": seq, "stale_after_ms": 30000}
