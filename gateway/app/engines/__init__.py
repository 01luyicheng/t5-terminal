"""后端引擎装配：读取 settings，构造 TTS/ASR/IME 实例。

ASR 支持用环境变量 T5_GW_ASR_FORCE_MOCK=1 注入 mock 引擎（不依赖模型）。
"""
from __future__ import annotations

from typing import Any

from ..config import Settings, load_settings
from .asr_engine import build_asr_engine
from .asr_service import AsrService
from .ime_engine import ImeEngine, ImeService
from .tts_engine import build_tts_engine
from .tts_service import TtsService


def build_app_state(settings: Settings | None = None) -> dict[str, Any]:
    s = settings or load_settings()

    tts_engine = build_tts_engine(s)
    tts = TtsService(tts_engine, s)

    force_mock = s.asr_engine_name.lower() in ("mock", "none") or _env_flag("T5_GW_ASR_FORCE_MOCK")
    asr_engine = build_asr_engine(s, force_mock=force_mock)
    asr = AsrService(asr_engine, s)

    ime_engine = ImeEngine(s)
    ime_engine.load()
    ime = ImeService(ime_engine, s)

    return {
        "settings": s,
        "tts": tts,
        "asr": asr,
        "ime": ime,
    }


def _env_flag(key: str) -> bool:
    import os

    return os.environ.get(key, "").strip().lower() in ("1", "true", "yes", "on")
