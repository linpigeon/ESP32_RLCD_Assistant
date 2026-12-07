#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""长期运行的 faster-whisper 中文识别 worker，通过 JSON Lines 接收 WAV 路径。"""

import json
import os
import sys


def emit(payload):
    sys.stdout.write(json.dumps(payload, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def main():
    try:
        from faster_whisper import WhisperModel
    except ImportError:
        emit({"ok": False, "error": "未安装 faster-whisper，请先安装隔离依赖"})
        return 1

    model_name = os.environ.get("WHISPER_MODEL", "small")
    try:
        model = WhisperModel(model_name, device="cpu", compute_type="int8")
    except Exception as exc:
        emit({"ok": False, "error": f"加载 Whisper 模型失败：{exc}"})
        return 1
    emit({"ok": True, "ready": True, "model": model_name})

    for line in sys.stdin:
        line = line.lstrip("\ufeff").strip()
        if not line:
            continue
        try:
            request = json.loads(line)
            path = request["path"]
            segments, info = model.transcribe(
                path,
                language="zh",
                beam_size=3,
                temperature=0.0,
                vad_filter=False,
                condition_on_previous_text=False,
                initial_prompt="牢大。以下是中文普通话语音指令，涉及唤醒词牢大、天气、时间、日程、电脑状态和 AI 助手。",
            )
            text = "".join(segment.text for segment in segments).strip()
            emit({"ok": True, "text": text, "language": info.language,
                  "probability": round(info.language_probability, 4)})
        except Exception as exc:
            emit({"ok": False, "error": str(exc)})
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
