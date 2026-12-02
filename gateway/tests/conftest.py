"""pytest 公共夹具：构造带 mock TTS/ASR 的 FastAPI app，不依赖真实模型。"""
from __future__ import annotations

import io
import os
import struct
import sys
import wave

import pytest

# 让 `import app` 可用（gateway/ 为根）
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def make_wav_16k_mono(pcm: bytes, sr: int = 16000, width: int = 2, ch: int = 1) -> bytes:
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(ch)
        w.setsampwidth(width)
        w.setframerate(sr)
        w.writeframes(pcm)
    return buf.getvalue()


@pytest.fixture
def state():
    """构造 app state：注入 mock 引擎，避免任何模型/网络。"""
    from app.config import Settings, load_settings
    from app.engines import build_app_state

    s = load_settings()
    st = build_app_state(s)

    # 强制 mock TTS/ASR，能力位可控
    from app.engines.tts_engine import TtsEngine as _T
    from app.errors import CAP_NOT_READY, TTS_ENGINE_UNAVAILABLE

    class MockTts:
        name = "piper"
        available = True

        def synthesize(self, text, voice, speed):
            # 返回一段合法 16k/16bit/mono WAV
            pcm = struct.pack("<" + "h" * 8000, *([1000] * 8000))
            return make_wav_16k_mono(pcm)

    st["tts"].engine = MockTts()
    st["tts"]._tts_engine = st["tts"].engine  # 兼容
    # 重新包一层 service 以让 ready 反映 mock
    from app.engines.tts_service import TtsService
    st["tts"] = TtsService(MockTts(), s)

    from app.engines.asr_service import AsrService
    st["asr"] = AsrService(st["asr"].engine, s)  # 已是 Funasr(available False)

    # 强制 ASR 用 mock 引擎且 available
    from app.engines.asr_engine import MockAsrEngine
    from app.engines.asr_service import AsrService as _AS
    st["asr"] = _AS(MockAsrEngine(s), s)
    return st


@pytest.fixture
def client(state):
    from fastapi.testclient import TestClient
    from app.main import create_app

    app = create_app(state)
    with TestClient(app) as c:
        c.headers["X-T5-Token"] = state["settings"].token
        yield c
