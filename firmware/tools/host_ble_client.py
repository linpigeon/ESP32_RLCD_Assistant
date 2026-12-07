#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""可选的 BLE 上位机客户端；需要额外安装 bleak，UDP 客户端不需要它。"""

from __future__ import annotations

import argparse
import asyncio
import os
import platform
import time
import uuid
from typing import Any, Mapping

try:
    from .host_client import validate_status
    from .host_packet import build_packet, parse_ack
except ImportError:
    from host_client import validate_status
    from host_packet import build_packet, parse_ack

NUS_SERVICE = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
NUS_RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
NUS_TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"


class BleHostClient:
    def __init__(self, address: str, token: str, *, hostname: str | None = None,
                 session_id: str | None = None, timeout: float = 10.0) -> None:
        self.address = address
        self._token = token
        self.hostname = hostname or platform.node() or "PC"
        self.session_id = session_id or uuid.uuid4().hex
        self.timeout = timeout
        self._seq = 0
        self._client = None
        self._ack = None
        self._ack_seq = None
        self._notify_started = False

    async def connect(self) -> None:
        if self._client is not None and self._client.is_connected:
            return
        try:
            from bleak import BleakClient, BleakScanner
        except ImportError as exc:
            raise RuntimeError("BLE 客户端需要 bleak；请先运行 python -m pip install bleak") from exc
        wanted = self.address.lower()
        device = await BleakScanner.find_device_by_filter(
            lambda d, _ad: d.address.lower() == wanted, timeout=self.timeout)
        if device is None:
            raise RuntimeError(f"未扫描到 BLE 设备 {self.address}")
        self._client = BleakClient(device, timeout=self.timeout)
        await self._client.connect()
        await self._client.start_notify(NUS_TX, self._on_ack)
        self._notify_started = True

    def _on_ack(self, _sender, data: bytearray) -> None:
        if len(data) >= 8:
            self._ack_seq = int.from_bytes(data[4:8], "little")
            self._ack = bytes(data)

    async def close(self) -> None:
        if self._client is not None:
            try:
                if self._client.is_connected:
                    if self._notify_started:
                        await self._client.stop_notify(NUS_TX)
                    await self._client.disconnect()
            finally:
                self._notify_started = False
                self._client = None

    async def publish(self, *, resources: Mapping[str, Any] | None = None,
                      providers: Mapping[str, Mapping[str, Any]] | None = None,
                      ai: Mapping[str, Any] | None = None,
                      view: str | None = None) -> dict:
        validate_status(resources, providers, ai, view)
        await self.connect()
        self._seq += 1
        payload = {"sent_at": int(time.time()), "hostname": self.hostname}
        if resources is not None:
            payload["resources"] = dict(resources)
        if providers is not None:
            payload["providers"] = {name: dict(value) for name, value in providers.items()}
        if ai is not None:
            payload["ai"] = dict(ai)
        packet = build_packet(self._token, self.session_id, self._seq, payload, view)
        if len(packet) > self._client.mtu_size - 3:
            raise ValueError(f"BLE 包 {len(packet)} 字节超过当前 MTU 载荷 {self._client.mtu_size - 3}；"
                             "请减少单包字段或先增大 MTU")
        self._ack = None
        self._ack_seq = None
        await self._client.write_gatt_char(NUS_RX, packet, response=True)
        deadline = asyncio.get_running_loop().time() + self.timeout
        while self._ack is None or self._ack_seq != self._seq:
            if asyncio.get_running_loop().time() >= deadline:
                raise TimeoutError(f"等待 BLE ACK seq={self._seq} 超时")
            await asyncio.sleep(0.01)
        return parse_ack(self._ack, self._seq)


async def _demo(args) -> None:
    client = BleHostClient(args.address, os.environ[args.token_env])
    try:
        resources = {key: value for key, value in (
            ("cpu_percent", args.cpu), ("memory_percent", args.memory), ("gpu_percent", args.gpu)
        ) if value is not None}
        await client.publish(view=args.view, resources=resources or None,
                             ai={"state": "idle"} if args.view == "ai" else None)
    finally:
        await client.close()


def main() -> int:
    parser = argparse.ArgumentParser(description="通过 BLE GATT 推送 ESP32 Assistant 主机状态")
    parser.add_argument("--address", required=True, help="BLE MAC 地址或系统设备标识")
    parser.add_argument("--token-env", default="ESP32_ADMIN_TOKEN")
    parser.add_argument("--view", choices=("overview", "resources", "quotas", "ai"))
    parser.add_argument("--cpu", type=float)
    parser.add_argument("--memory", type=float)
    parser.add_argument("--gpu", type=float)
    args = parser.parse_args()
    if not os.environ.get(args.token_env):
        parser.error(f"请先设置环境变量 {args.token_env}")
    asyncio.run(_demo(args))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
