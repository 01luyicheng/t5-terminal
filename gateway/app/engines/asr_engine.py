"""ASR 后端抽象。设计文档 §4.1：funasr Paraformer（可选依赖组）。

模型缺失时 available=False，接口返回清晰错误（不下载 900MB 模型）。
单测用 MockAsrEngine 注入（见 tests/conftest.py）。
"""
from __future__ import annotations

import logging
import os
from typing import Protocol

from ..config import Settings
from ..errors import err
from ..errors import ASR_ENGINE_UNAVAILABLE

logger = logging.getLogger("t5gw.asr")


class AsrEngine(Protocol):
    name: str
    available: bool

    def recognize(self, pcm16k_mono: bytes, sample_rate: int, dur_ms: int) -> str:
        ...


class FunasrEngine:
    name = "paraformer"

    def __init__(self, settings: Settings) -> None:
        self.settings = settings
        self.available = False
        self._model = None
        self._punc = None
        self._probed = False

    def _probe(self) -> bool:
        if self._probed:
            return self.available
        self._probed = True
        model_dir = self.settings.asr_model_dir
        # 约定模型目录存在且含模型文件即视为就绪（不强制下载）
        if not os.path.isdir(model_dir):
            logger.warning("funasr 模型目录缺失: %s", model_dir)
            self.available = False
            return False
        try:
            from funasr import AutoModel  # type: ignore

            self._model = AutoModel(model=model_dir, disable_update=True)
            self.available = True
            logger.info("funasr 已就绪: %s", model_dir)
        except Exception as e:  # noqa: BLE001
            logger.warning("funasr 加载失败: %s", e)
            self.available = False
        return self.available

    def recognize(self, pcm16k_mono: bytes, sample_rate: int, dur_ms: int) -> str:
        if not self._probe():
            raise err(ASR_ENGINE_UNAVAILABLE, "语音转写服务暂不可用")
        try:
            res = self._model.generate(input=pcm16k_mono, sample_rate=sample_rate)
            if res and isinstance(res, list):
                text = res[0].get("text", "")
            else:
                text = ""
            return str(text).strip()
        except Exception as e:  # noqa: BLE001
            logger.exception("funasr 识别失败")
            raise err(ASR_ENGINE_UNAVAILABLE, "语音转写失败")


class MockAsrEngine:
    """测试用假引擎：把 PCM 字节长度换算成一句占位文字。"""

    name = "mock"

    def __init__(self, settings: Settings | None = None) -> None:
        self.settings = settings
        self.available = True

    def recognize(self, pcm16k_mono: bytes, sample_rate: int, dur_ms: int) -> str:
        n = len(pcm16k_mono)
        return f"[mock] {dur_ms}ms/{n}bytes"


class NullAsrEngine:
    name = "none"
    available = False

    def recognize(self, pcm16k_mono: bytes, sample_rate: int, dur_ms: int) -> str:
        raise err(ASR_ENGINE_UNAVAILABLE, "语音转写服务暂不可用")


def build_asr_engine(settings: Settings, force_mock: bool = False) -> AsrEngine:
    if force_mock:
        return MockAsrEngine(settings)
    return FunasrEngine(settings)
