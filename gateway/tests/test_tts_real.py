"""真实 piper TTS 可选测试：模型缺失时自动跳过（不依赖网络）。"""
from __future__ import annotations

import io
import os
import wave

import pytest

from tests.conftest import GATEWAY_DIR

MODEL = os.path.join(GATEWAY_DIR, "models", "zh_CN-huayan-medium.onnx")
CONFIG = MODEL + ".json"


@pytest.mark.skipif(
    not (os.path.isfile(MODEL) and os.path.isfile(CONFIG)),
    reason="piper 模型不在 gateway/models/，跳过真实 TTS 测试",
)
def test_real_piper_synthesize_wav_16k_mono(monkeypatch):
    # 显式设置绝对路径，避免 cwd 影响
    monkeypatch.setenv("T5_GW_TTS_ENGINE", "piper")
    monkeypatch.setenv("T5_GW_PIPER_MODEL", MODEL)
    monkeypatch.setenv("T5_GW_PIPER_CONFIG", CONFIG)

    from app.config import load_settings
    from app.engines.tts_engine import build_tts_engine
    from app.engines.tts_service import TtsService

    s = load_settings()
    eng = build_tts_engine(s)
    svc = TtsService(eng, s)
    assert svc.ready, "piper 模型加载失败"
    result = svc.synthesize("你好世界", "", 1.0)
    assert len(result.wav) > 44
    w = wave.open(io.BytesIO(result.wav))
    assert w.getframerate() == 16000
    assert w.getsampwidth() == 2
    assert w.getnchannels() == 1
    assert w.getnframes() > 0
