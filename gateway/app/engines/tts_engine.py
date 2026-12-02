"""TTS 后端抽象。设计文档 §4.1：piper 为主，edge-tts 可选（默认关闭）。

- piper：本地离线合成，原生 22.05kHz，由 ffmpeg 重采样到 16k/16bit/mono。
- edge-tts：微软在线服务，音质更好但依赖外网，默认关闭（T5_GW_TTS_ENGINE=edge 启用）。
所有返回：bytes(WAV, 16k/16bit/mono) 或抛 GwError。
能力位由探测后端可用性决定（模型文件存在 + 可执行加载）。
"""
from __future__ import annotations

import logging
import os
import shutil
import subprocess
import tempfile
from typing import Protocol

from ..config import Settings
from ..errors import GwError, err
from ..errors import TTS_ENGINE_UNAVAILABLE, TTS_SYNTH_FAILED, TTS_TOO_LARGE

logger = logging.getLogger("t5gw.tts")

TARGET_SR = 16000


class TtsEngine(Protocol):
    name: str
    available: bool

    def synthesize(self, text: str, voice: str, speed: float) -> bytes:  # 返回 wav bytes
        ...


def _ffmpeg_resample_to_16k_wav(raw_pcm_or_wav: bytes, src_sr: int) -> bytes:
    """用 ffmpeg 把任意 PCM/WAV 重采样为 16k/16bit/mono 的 WAV。"""
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise err(TTS_SYNTH_FAILED, "服务器缺少 ffmpeg，无法重采样音频")
    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as fin:
        fin.write(raw_pcm_or_wav)
        in_path = fin.name
    out_path = in_path + ".16k.wav"
    try:
        proc = subprocess.run(
            [
                ffmpeg, "-y", "-i", in_path,
                "-ar", str(TARGET_SR), "-ac", "1", "-sample_fmt", "s16",
                "-f", "wav", out_path,
            ],
            capture_output=True,
        )
        if proc.returncode != 0:
            logger.error("ffmpeg failed: %s", proc.stderr.decode("utf-8", "ignore"))
            raise err(TTS_SYNTH_FAILED, "音频重采样失败")
        with open(out_path, "rb") as f:
            return f.read()
    finally:
        for p in (in_path, out_path):
            try:
                os.unlink(p)
            except OSError:
                pass


class PiperEngine:
    name = "piper"

    def __init__(self, settings: Settings) -> None:
        self.settings = settings
        self.available = False
        self._voice = None
        self._probed = False

    def _probe(self) -> bool:
        if self._probed:
            return self.available
        self._probed = True
        model = self.settings.piper_model
        if not os.path.isfile(model):
            logger.warning("piper 模型缺失: %s", model)
            self.available = False
            return False
        try:
            from piper import PiperVoice  # type: ignore

            self._voice = PiperVoice.load(model)
            self.available = True
            logger.info("piper 已就绪: %s", model)
        except Exception as e:  # noqa: BLE001
            logger.warning("piper 加载失败: %s", e)
            self.available = False
        return self.available

    def synthesize(self, text: str, voice: str, speed: float) -> bytes:
        if not self._probe():
            raise err(TTS_ENGINE_UNAVAILABLE, "TTS 服务暂不可用")
        try:
            import io
            import wave

            import numpy as np

            buf = io.BytesIO()
            with wave.open(buf, "wb") as wf:
                wf.setnchannels(1)
                wf.setsampwidth(2)
                wf.setframerate(self._voice.config.sample_rate)
                for chunk in self._voice.synthesize(text):
                    pcm = np.clip(chunk.audio_float_array, -1.0, 1.0) * 32767.0
                    wf.writeframes(pcm.astype("<i2").tobytes())
            wav_bytes = buf.getvalue()
        except Exception:  # noqa: BLE001
            logger.exception("piper 合成失败")
            raise err(TTS_SYNTH_FAILED, "语音合成失败")
        return _ffmpeg_resample_to_16k_wav(wav_bytes, src_sr=22050)


class EdgeEngine:
    name = "edge-tts"

    def __init__(self, settings: Settings) -> None:
        self.settings = settings
        self.available = False
        try:
            import edge_tts  # noqa: F401
            self.available = True
        except Exception:  # noqa: BLE001
            self.available = False

    def synthesize(self, text: str, voice: str, speed: float) -> bytes:
        if not self.available:
            raise err(TTS_ENGINE_UNAVAILABLE, "TTS 服务暂不可用")
        import asyncio

        async def _run() -> bytes:
            import edge_tts

            chosen = voice or self.settings.edge_voice
            communicate = edge_tts.Communicate(
                text, chosen, rate=f"+{int((speed - 1.0) * 100)}%"
            )
            with tempfile.NamedTemporaryFile(suffix=".mp3", delete=False) as tmp:
                tmp_path = tmp.name
            try:
                with open(tmp_path, "wb") as f:
                    async for chunk in communicate.stream():
                        if chunk["type"] == "audio":
                            f.write(chunk["data"])
                with open(tmp_path, "rb") as f:
                    mp3 = f.read()
            finally:
                os.unlink(tmp_path)
            # edge 输出 mp3，需转 wav 再重采样 16k
            wav = _ffmpeg_decode_to_wav_16k(mp3)
            return wav

        try:
            return asyncio.run(_run())
        except GwError:
            raise
        except Exception as e:  # noqa: BLE001
            logger.exception("edge-tts 合成失败")
            raise err(TTS_SYNTH_FAILED, "语音合成失败")


def _ffmpeg_decode_to_wav_16k(mp3_bytes: bytes) -> bytes:
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise err(TTS_SYNTH_FAILED, "服务器缺少 ffmpeg，无法处理音频")
    with tempfile.NamedTemporaryFile(suffix=".mp3", delete=False) as fin:
        fin.write(mp3_bytes)
        in_path = fin.name
    out_path = in_path + ".wav"
    try:
        proc = subprocess.run(
            [ffmpeg, "-y", "-i", in_path, "-ar", str(TARGET_SR),
                 "-ac", "1", "-sample_fmt", "s16", "-f", "wav", out_path],
            capture_output=True,
        )
        if proc.returncode != 0:
            raise err(TTS_SYNTH_FAILED, "音频转码失败")
        with open(out_path, "rb") as f:
            return f.read()
    finally:
        for p in (in_path, out_path):
            try:
                os.unlink(p)
            except OSError:
                pass


class NullEngine:
    name = "none"
    available = False

    def synthesize(self, text: str, voice: str, speed: float) -> bytes:
        raise err(TTS_ENGINE_UNAVAILABLE, "TTS 服务暂不可用")


def build_tts_engine(settings: Settings) -> TtsEngine:
    engine_choice = settings.tts_engine.lower()
    if engine_choice == "piper":
        eng: TtsEngine = PiperEngine(settings)
    elif engine_choice == "edge":
        eng = EdgeEngine(settings)
    elif engine_choice == "none":
        eng = NullEngine()
    else:
        logger.warning("未知 TTS 引擎 %s，回退 none", engine_choice)
        eng = NullEngine()
    # 探测一次以设置能力位（不抛异常）
    try:
        if hasattr(eng, "_probe"):
            eng._probe()  # type: ignore[attr-defined]
    except Exception:  # noqa: BLE001
        pass
    return eng
