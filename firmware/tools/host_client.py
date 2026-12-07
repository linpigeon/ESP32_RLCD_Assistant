#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ESP32 Assistant 上位机状态推送客户端（仅使用 Python 标准库）。"""

from __future__ import annotations

import argparse
import json
import math
import os
import platform
import socket
import time
import uuid
import urllib.parse
from typing import Any, Mapping

try:
    from .host_packet import build_packet, parse_ack
except ImportError:
    from host_packet import build_packet, parse_ack


class HostClientError(RuntimeError):
    pass


def _finite_number(value: Any, name: str) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ValueError(f"{name} 必须是数字")
    number = float(value)
    if not math.isfinite(number):
        raise ValueError(f"{name} 必须是有限数字")
    return number


def validate_status(resources: Mapping[str, Any] | None,
                    providers: Mapping[str, Mapping[str, Any]] | None,
                    ai: Mapping[str, Any] | None,
                    view: str | None = None,
                    media: Mapping[str, Any] | None = None) -> None:
    if view is not None and view not in ("overview", "resources", "quotas", "ai", "media"):
        raise ValueError("view 必须是 overview/resources/quotas/ai/media")
    if resources is not None:
        for key in ("cpu_percent", "memory_percent", "gpu_percent"):
            value = resources.get(key)
            if value is not None:
                number = _finite_number(value, key)
                if not 0 <= number <= 100:
                    raise ValueError(f"{key} 必须在 0..100 之间")
    if providers is not None:
        for name, provider in providers.items():
            if name not in ("kimi", "kimi_5h", "deepseek"):
                raise ValueError(f"不支持的 provider: {name}")
            if not isinstance(provider, Mapping):
                raise ValueError(f"{name} 必须是对象")
            for key in ("remaining", "total"):
                value = provider.get(key)
                if value is not None and _finite_number(value, f"{name}.{key}") < 0:
                    raise ValueError(f"{name}.{key} 不能为负数")
            percent = provider.get("percent")
            if percent is not None:
                number = _finite_number(percent, f"{name}.percent")
                if not 0 <= number <= 100:
                    raise ValueError(f"{name}.percent 必须在 0..100 之间")
            unit = provider.get("unit")
            if unit is not None and (not isinstance(unit, str) or not 1 <= len(unit) <= 8):
                raise ValueError(f"{name}.unit 必须是 1..8 字符")
            reset_at = provider.get("reset_at")
            if reset_at is not None and (isinstance(reset_at, bool) or
                    not isinstance(reset_at, int) or reset_at < 0):
                raise ValueError(f"{name}.reset_at 必须是非负 Unix 秒整数")
    if ai is not None:
        state = ai.get("state")
        if state is not None and state not in ("idle", "listening", "thinking", "speaking", "error"):
            raise ValueError("ai.state 非法")
        message = ai.get("message")
        if message is not None and (not isinstance(message, str) or len(message.encode("utf-8")) > 96):
            raise ValueError("ai.message 最多 96 UTF-8 字节")
    if media is not None:
        state = media.get("state")
        if state is not None and state not in ("playing", "paused", "stopped"):
            raise ValueError("media.state 非法")
        for key, limit in (("title", 63), ("artist", 47), ("source", 15)):
            value = media.get(key)
            if value is not None and (not isinstance(value, str) or len(value.encode("utf-8")) > limit):
                raise ValueError(f"media.{key} 最多 {limit} UTF-8 字节")


class HostClient:
    def __init__(self, base_url: str, token: str, *, hostname: str | None = None,
                 timeout: float = 3.0, session_id: str | None = None) -> None:
        if not token:
            raise ValueError("管理令牌不能为空")
        parsed = urllib.parse.urlsplit(base_url)
        if parsed.scheme != "udp" or not parsed.hostname:
            raise ValueError("base_url 必须使用 udp://主机:端口，例如 udp://192.168.3.19:5005")
        if parsed.path not in ("", "/") or parsed.query or parsed.fragment:
            raise ValueError("base_url 不能包含路径、查询或片段")
        self._host = parsed.hostname
        self._port = parsed.port or 5005
        self._token = token
        self.hostname = hostname or platform.node() or "PC"
        self.timeout = timeout
        self.session_id = session_id or uuid.uuid4().hex
        if len(self.session_id) != 32 or any(c not in "0123456789abcdef" for c in self.session_id):
            raise ValueError("session_id 必须是 32 位小写十六进制")
        self._seq = 0
        self._socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._socket.settimeout(timeout)

    def close(self) -> None:
        if self._socket is not None:
            self._socket.close()
            self._socket = None

    def publish(self, *, resources: Mapping[str, Any] | None = None,
                providers: Mapping[str, Mapping[str, Any]] | None = None,
                ai: Mapping[str, Any] | None = None,
                media: Mapping[str, Any] | None = None,
                view: str | None = None) -> dict[str, Any]:
        validate_status(resources, providers, ai, view, media)
        self._seq += 1
        payload: dict[str, Any] = {
            "sent_at": int(time.time()),
            "hostname": self.hostname,
        }
        if resources is not None:
            payload["resources"] = dict(resources)
        if providers is not None:
            payload["providers"] = {name: dict(value) for name, value in providers.items()}
        if ai is not None:
            payload["ai"] = dict(ai)
        if media is not None:
            payload["media"] = dict(media)

        data = build_packet(self._token, self.session_id, self._seq, payload, view)
        if self._socket is None:
            raise HostClientError("客户端已关闭")
        last_timeout = None
        for attempt in range(2):
            try:
                self._socket.sendto(data, (self._host, self._port))
                while True:
                    ack, _peer = self._socket.recvfrom(2048)
                    try:
                        return parse_ack(ack, self._seq)
                    except RuntimeError as exc:
                        if attempt > 0 and "重复或乱序" in str(exc):
                            return {"ok": True, "seq": self._seq, "stale_after_ms": 30000,
                                    "duplicate": True}
                        raise HostClientError(str(exc)) from exc
            except socket.timeout as exc:
                last_timeout = exc
            except OSError as exc:
                raise HostClientError(f"UDP 发送失败: {exc}") from exc
        raise HostClientError(f"UDP ACK 超时（已重传）: {last_timeout}")


def main() -> int:
    parser = argparse.ArgumentParser(description="向 ESP32 Assistant 推送一次电脑/AI 状态")
    parser.add_argument("--url", required=True, help="例如 udp://192.168.3.19:5005")
    parser.add_argument("--token-env", default="ESP32_ADMIN_TOKEN",
                        help="管理令牌所在环境变量（默认 ESP32_ADMIN_TOKEN）")
    parser.add_argument("--hostname", default=None)
    parser.add_argument("--cpu", type=float, default=None, help="CPU 占用百分比")
    parser.add_argument("--memory", type=float, default=None, help="内存占用百分比")
    parser.add_argument("--gpu", type=float, default=None, help="GPU 占用百分比")
    parser.add_argument("--kimi", type=float, default=None, help="Kimi 剩余额度")
    parser.add_argument("--deepseek", type=float, default=None, help="DeepSeek 剩余额度")
    parser.add_argument("--kimi-total", type=float, default=None, help="Kimi 总额度")
    parser.add_argument("--deepseek-total", type=float, default=None, help="DeepSeek 总额度")
    parser.add_argument("--kimi-percent", type=float, default=None, help="Kimi 剩余百分比")
    parser.add_argument("--deepseek-percent", type=float, default=None, help="DeepSeek 剩余百分比")
    parser.add_argument("--unit", default="CNY", help="额度单位，默认 CNY")
    parser.add_argument("--view", choices=("overview", "resources", "quotas", "ai"),
                        help="切换 ESP32 预留区视图")
    parser.add_argument("--ai-state", choices=("idle", "listening", "thinking", "speaking", "error"))
    parser.add_argument("--ai-message", default=None)
    args = parser.parse_args()

    token = os.environ.get(args.token_env, "")
    if not token:
        parser.error(f"请先设置环境变量 {args.token_env}")
    resources = {key: value for key, value in (
        ("cpu_percent", args.cpu), ("memory_percent", args.memory), ("gpu_percent", args.gpu)
    ) if value is not None}
    providers = {}
    for name, remaining, total, percent in (
        ("kimi", args.kimi, args.kimi_total, args.kimi_percent),
        ("deepseek", args.deepseek, args.deepseek_total, args.deepseek_percent),
    ):
        provider = {key: value for key, value in (
            ("remaining", remaining), ("total", total), ("percent", percent)
        ) if value is not None}
        if provider:
            provider["unit"] = args.unit
            providers[name] = provider
    ai = {key: value for key, value in (
        ("state", args.ai_state), ("message", args.ai_message)
    ) if value is not None}
    try:
        client = HostClient(args.url, token, hostname=args.hostname)
        result = client.publish(
            resources=resources or None,
            providers=providers or None,
            ai=ai or None,
            view=args.view,
        )
    except (ValueError, HostClientError) as exc:
        parser.exit(1, f"推送失败: {exc}\n")
    print(json.dumps(result, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
