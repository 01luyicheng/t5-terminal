"""WAV 头校验（44B RIFF，16k/16bit/mono）+ ASR 业务封装。"""
from __future__ import annotations

import struct
import wave
from dataclasses import dataclass
from io import BytesIO

from ..config import Settings
from ..errors import (
    ASR_BAD_WAV,
    ASR_EMPTY_AUDIO,
    ASR_RECOG_FAILED,
    ASR_TOO_LARGE,
    CAP_NOT_READY,
    GwError,
    err,
)
from .asr_engine import AsrEngine


@dataclass
class AsrResult:
    text: str
    dur_ms: int
    engine: str


class AsrService:
    def __init__(self, engine: AsrEngine, settings: Settings) -> None:
        self.engine = engine
        self.settings = settings

    @property
    def ready(self) -> bool:
        return bool(getattr(self.engine, "available", False))

    def recognize(self, body: bytes) -> AsrResult:
        if not body:
            raise err(ASR_BAD_WAV, "不支持的音频格式")
        if len(body) > self.settings.asr_max_bytes:
            raise err(ASR_TOO_LARGE, "音频文件过大")

        info = parse_wav(body)
        if info is None:
            raise err(ASR_BAD_WAV, "不支持的音频格式（需要 16k/16bit/mono WAV）")
        sample_rate, sample_width, channels, pcm = info

        if sample_rate != 16000:
            raise err(ASR_BAD_WAV, "采样率必须是 16kHz")
        if sample_width != 2:
            raise err(ASR_BAD_WAV, "位深必须是 16bit")
        if channels != 1:
            raise err(ASR_BAD_WAV, "必须是单声道")
        if not pcm:
            raise err(ASR_EMPTY_AUDIO, "音频内容为空")
        if not self.ready:
            raise err(CAP_NOT_READY, "语音转写服务暂不可用")

        dur_ms = int(len(pcm) / 2 / 16000 * 1000)
        try:
            text = self.engine.recognize(pcm, sample_rate, dur_ms)
        except GwError:
            raise
        except Exception:  # noqa: BLE001
            raise err(ASR_RECOG_FAILED, "语音转写失败")
        if len(text) > 500:
            text = text[:500]
        return AsrResult(text=text, dur_ms=dur_ms, engine=self.engine.name)


def parse_wav(body: bytes):
    """校验标准 44 字节 WAV 头，返回 (sr, width, channels, pcm)。"""
    if len(body) < 12:
        return None
    if body[0:4] != b"RIFF" or body[8:12] != b"WAVE":
        return None
    try:
        with wave.open(BytesIO(body), "rb") as wf:
            sr = wf.getframerate()
            width = wf.getsampwidth()
            channels = wf.getnchannels()
            nframes = wf.getnframes()
            pcm = wf.readframes(nframes)
        return sr, width, channels, pcm
    except (wave.Error, struct.error, EOFError):
        return None
