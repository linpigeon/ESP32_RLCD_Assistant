#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""UDP host_client 与共享数据包的本机测试，不连接真实设备。"""

import hashlib
import hmac
import json
import socketserver
import threading
import unittest

from host_client import HostClient, HostClientError, validate_status
from host_packet import HEADER_SIZE, build_packet, make_ack, parse_ack


class Handler(socketserver.BaseRequestHandler):
    requests = []
    expected_token = "a" * 64

    def handle(self):
        packet, sock = self.request
        seq = int.from_bytes(packet[24:28], "little") if len(packet) >= 64 else 0
        body = json.loads(packet[HEADER_SIZE:].decode("utf-8")) if len(packet) > 64 else {}
        type(self).requests.append((packet, body))
        signed = packet[:32] + packet[64:]
        expected = hmac.new(self.expected_token.encode(), signed, hashlib.sha256).digest()
        status = 0 if hmac.compare_digest(expected, packet[32:64]) else 2
        sock.sendto(make_ack(seq, status), self.client_address)


class Server(socketserver.ThreadingUDPServer):
    pass


class HostClientTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = Server(("127.0.0.1", 0), Handler)
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()
        cls.url = f"udp://127.0.0.1:{cls.server.server_address[1]}"

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()
        cls.thread.join(timeout=2)

    def setUp(self):
        Handler.requests.clear()

    def test_publish_and_sequence(self):
        client = HostClient(self.url, "a" * 64, hostname="TEST-PC", session_id="a" * 32)
        first = client.publish(
            resources={"cpu_percent": 12.5, "memory_percent": 60, "gpu_percent": None},
            providers={"kimi": {"remaining": 8.25, "total": 25, "unit": "CNY"}},
            ai={"state": "idle"},
            view="quotas",
        )
        second = client.publish(resources={"cpu_percent": 13})
        client.close()
        self.assertEqual(first["seq"], 1)
        self.assertEqual(second["seq"], 2)
        packet, first_body = Handler.requests[0]
        self.assertEqual(packet[:4], b"EAH1")
        self.assertEqual(packet[30], 3)
        self.assertEqual(first_body["providers"]["kimi"]["total"], 25)
        second_body = Handler.requests[-1][1]
        self.assertEqual(second_body["hostname"], "TEST-PC")
        self.assertNotIn("providers", second_body)
        self.assertNotIn("session_id", second_body)

    def test_validation(self):
        with self.assertRaises(ValueError):
            validate_status({"cpu_percent": 101}, None, None)
        with self.assertRaises(ValueError):
            validate_status(None, {"other": {"remaining": 1}}, None)
        with self.assertRaises(ValueError):
            validate_status(None, {"kimi": {"percent": 101}}, None)
        with self.assertRaises(ValueError):
            validate_status(None, None, None, view="unknown")
        with self.assertRaises(ValueError):
            validate_status(None, None, {"state": "unknown"})
        with self.assertRaises(ValueError):
            HostClient(self.url, "a" * 64, session_id="not-a-session")
        with self.assertRaises(ValueError):
            HostClient("http://127.0.0.1", "a" * 64)

    def test_media_publish_and_validation(self):
        client = HostClient(self.url, "a" * 64, session_id="c" * 32)
        client.publish(media={"title": "测试歌曲", "artist": "歌手", "source": "网易云音乐", "state": "playing"},
                       view="media")
        client.close()
        packet, body = Handler.requests[-1]
        self.assertEqual(packet[30], 5)
        self.assertEqual(body["media"]["title"], "测试歌曲")
        self.assertEqual(body["media"]["state"], "playing")
        with self.assertRaises(ValueError):
            validate_status(None, None, None, media={"state": "unknown"})

    def test_auth_and_ack(self):
        client = HostClient(self.url, "b" * 64, session_id="b" * 32)
        with self.assertRaises(HostClientError) as caught:
            client.publish()
        client.close()
        self.assertIn("HMAC", str(caught.exception))
        self.assertNotIn("b" * 64, str(caught.exception))
        result = parse_ack(make_ack(7), 7)
        self.assertTrue(result["ok"])


if __name__ == "__main__":
    unittest.main()
