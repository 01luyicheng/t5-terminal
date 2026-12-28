"""WAV 头校验（44B RIFF，16k/16bit/mono）+ ASR 业务封装。

业务层先做格式/大小/时长校验（不占用推理名额），再交给引擎（独立 worker 进程）。
"""
from __future__ import annotations

import struct
import threading
import wave
from dataclasses import dataclass
from io import BytesIO

from ..config import Settings
from ..errors import (
    ASR_BAD_WAV,
    ASR_EMPTY_AUDIO,
    ASR_NOT_READY,
    ASR_RECOG_FAILED,
    ASR_TOO_LARGE,
    ASR_TOO_LONG,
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
        # 在途请求计数：并发=1（推理串行）+ 排队上限（多了立刻返回“忙”）
        self._pending = 0
        self._pending_lock = threading.Lock()

    @property
    def ready(self) -> bool:
        return bool(getattr(self.engine, "available", False))

    def try_enter(self) -> bool:
        """占一个在途名额：名额满（1 个在跑 + asr_queue_max 个排队）返回 False。

        为什么在业务层先卡住而不是只靠信号量：/v1/asr 外层还要等共享推理信号量
        （和 TTS 串行），在 asyncio 里无限排队会让请求一直挂着直到超时；这里
        非阻塞计数，满了立刻回业务码“忙”。
        """
        with self._pending_lock:
            if self._pending >= 1 + max(0, self.settings.asr_queue_max):
                return False
            self._pending += 1
            return True

    def leave(self) -> None:
        with self._pending_lock:
            self._pending = max(0, self._pending - 1)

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

        dur_ms = int(len(pcm) / 2 / 16000 * 1000)
        # 时长上限单独报错：设备能区分“录太长”和“文件太大”两种提示
        if dur_ms > self.settings.asr_max_dur_ms:
            raise err(
                ASR_TOO_LONG,
                f"录音过长（最长 {self.settings.asr_max_dur_ms // 1000} 秒）",
            )
        if not self.ready:
            raise err(ASR_NOT_READY, "语音识别未就绪")

        try:
            text = self.engine.recognize(pcm, sample_rate, dur_ms)
        except GwError:
            raise
        except Exception:  # noqa: BLE001
            raise err(ASR_RECOG_FAILED, "语音转写失败")
        # 返回文本最长 500 字符；Python str 切片天然按完整字符截断，不会切出半个字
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
