#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""长期运行的 Edge-TTS 神经语音合成 worker，通过 JSON Lines 接收合成请求。"""

import asyncio
import json
import sys


def emit(payload):
    sys.stdout.write(json.dumps(payload, ensure_ascii=False) + "\n")
    sys.stdout.flush()


async def synthesize(text: str, voice: str, rate: str, pitch: str, out_path: str):
    import edge_tts

    communicator = edge_tts.Communicate(text=text, voice=voice, rate=rate, pitch=pitch)
    await communicator.save(out_path)


def main():
    try:
        import edge_tts  # noqa: F401
    except ImportError:
        emit({"ok": False, "error": "未安装 edge-tts"})
        return 1

    emit({"ok": True, "ready": True})
    loop = asyncio.new_event_loop()
    asyncio.set_event_loop(loop)
    try:
        for raw_line in sys.stdin:
            line = raw_line.lstrip("\ufeff").strip()
            if not line:
                continue
            try:
                req = json.loads(line)
                text = str(req["text"])
                voice = str(req.get("voice") or "zh-CN-XiaoxiaoNeural")
                rate = str(req.get("rate") or "-3%")
                pitch = str(req.get("pitch") or "+0Hz")
                out_path = str(req["out"])
                loop.run_until_complete(synthesize(text, voice, rate, pitch, out_path))
                emit({"ok": True, "out": out_path})
            except Exception as exc:
                emit({"ok": False, "error": str(exc)})
    finally:
        loop.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
