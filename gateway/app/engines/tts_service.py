"""TTS 业务封装：参数校验 + 长度/字节限制 + 能力位。"""
from __future__ import annotations

from dataclasses import dataclass

from ..config import Settings
from ..errors import CAP_NOT_READY, TTS_EMPTY_TEXT, TTS_TEXT_TOO_LONG, TTS_TOO_LARGE, err
from .tts_engine import TtsEngine


@dataclass
class TtsResult:
    wav: bytes
    engine: str


class TtsService:
    def __init__(self, engine: TtsEngine, settings: Settings) -> None:
        self.engine = engine
        self.settings = settings

    @property
    def ready(self) -> bool:
        return bool(getattr(self.engine, "available", False))

    @property
    def engine_name(self) -> str:
        return self.engine.name if self.ready else self.engine.name + "(off)"

    def synthesize(self, text: str, voice: str, speed: float) -> TtsResult:
        text = (text or "").strip()
        if not text:
            raise err(TTS_EMPTY_TEXT, "文本不能为空")
        # 以“字”计：中英文都按 Unicode 字符数
        if len(text) > self.settings.tts_max_text:
            raise err(TTS_TEXT_TOO_LONG, f"文本过长（超过 {self.settings.tts_max_text} 字）")
        if not self.ready:
            raise err(CAP_NOT_READY, "TTS 服务暂不可用")

        wav = self.engine.synthesize(text, voice or "", float(speed or 1.0))

        if len(wav) > self.settings.tts_max_bytes:
            raise err(TTS_TOO_LARGE, "合成音频过大，文本过长")
        return TtsResult(wav=wav, engine=self.engine.name)
