"""pytest 公共夹具：构造带 mock TTS/ASR 的 FastAPI app，IME 用真实引擎。

TTS/ASR 仍用 mock（不依赖 63MB 模型/900MB funasr），IME 不再 mock：
data/ime_lexicon.bin 是仓库内文件，加载约 0.2s、常驻约 30MB。
"""
from __future__ import annotations

import io
import os
import struct
import sys
import wave

import pytest

# 让 `import app` 可用（gateway/ 为根）
GATEWAY_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, GATEWAY_DIR)

# 测试默认环境：固定占位 token（避免依赖外部环境），TTS/ASR 不加载真实模型。
# 需要在单个用例里改配置时用 monkeypatch.setenv/deleteenv，load_settings() 会重新读取。
os.environ["T5_GW_TOKEN"] = "placeholder-token-for-tests"
os.environ["T5_GW_TTS_ENGINE"] = "none"
os.environ["T5_GW_ASR_ENGINE"] = "mock"
os.environ["T5_GW_ASR_FORCE_MOCK"] = "1"
# 避免误写仓库中的记账文件
os.environ["T5_GW_CHAT_USAGE_FILE"] = "/tmp/t5_gw_test_usage.json"
# 词库路径用绝对路径，允许从仓库根或 gateway/ 下运行 pytest
os.environ["T5_GW_IME_LEXICON"] = os.path.join(GATEWAY_DIR, "data", "ime_lexicon.bin")


def make_wav_16k_mono(pcm: bytes, sr: int = 16000, width: int = 2, ch: int = 1) -> bytes:
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(ch)
        w.setsampwidth(width)
        w.setframerate(sr)
        w.writeframes(pcm)
    return buf.getvalue()


class MockTts:
    name = "piper"
    available = True

    def __init__(self, delay: float = 0.0) -> None:
        self.delay = delay

    def synthesize(self, text, voice, speed):
        if self.delay:
            import time

            time.sleep(self.delay)
        pcm = struct.pack("<" + "h" * 8000, *([1000] * 8000))
        return make_wav_16k_mono(pcm)


class SlowTts(MockTts):
    def __init__(self, delay: float = 0.5) -> None:
        super().__init__(delay=delay)


class SlowAsr:
    name = "mock"
    available = True

    def __init__(self, delay: float = 0.5) -> None:
        self.delay = delay

    def recognize(self, pcm16k_mono, sample_rate, dur_ms):
        import time

        time.sleep(self.delay)
        return "慢"


@pytest.fixture
def make_state(monkeypatch):
    """按当前（可被 monkeypatch 改过的）环境构造 app state，并注入 mock TTS/ASR。"""

    def _make(env: dict | None = None, tts=None, asr=None) -> dict:
        for k, v in (env or {}).items():
            if v is None:
                monkeypatch.delenv(k, raising=False)
            else:
                monkeypatch.setenv(k, str(v))
        from app.config import load_settings
        from app.engines import build_app_state
        from app.engines.asr_engine import MockAsrEngine
        from app.engines.asr_service import AsrService
        from app.engines.tts_service import TtsService

        s = load_settings()
        st = build_app_state(s)
        st["tts"] = TtsService(tts or MockTts(), s)
        st["asr"] = AsrService(asr or MockAsrEngine(s), s)
        return st

    return _make


@pytest.fixture
def state(make_state):
    return make_state()


@pytest.fixture
def make_client(make_state):
    """返回一个工厂：make_client(env=..., tts=..., asr=...) -> TestClient。"""
    from fastapi.testclient import TestClient
    from app.main import create_app

    clients = []

    def _make(env: dict | None = None, tts=None, asr=None):
        st = make_state(env=env, tts=tts, asr=asr)
        app = create_app(st)
        c = TestClient(app)
        c.__enter__()
        c.headers["X-T5-Token"] = st["settings"].token
        clients.append(c)
        return c

    yield _make
    for c in clients:
        try:
            c.__exit__(None, None, None)
        except Exception:  # noqa: BLE001
            pass


@pytest.fixture
def client(state):
    from fastapi.testclient import TestClient
    from app.main import create_app

    app = create_app(state)
    with TestClient(app) as c:
        c.headers["X-T5-Token"] = state["settings"].token
        yield c
