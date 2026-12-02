"""统一错误码与人话文案（设计文档 §3.2）。

错误统一 `{"code":<非0>,"msg":"人话错误"}`，板子按 code/msg 显示。
"""
from __future__ import annotations


class GwError(Exception):
    """网关业务错误：携带非 0 code 与中文人话文案。"""

    def __init__(self, code: int, msg: str) -> None:
        super().__init__(msg)
        self.code = code
        self.msg = msg


# 通用码
OK = 0
BAD_TOKEN = 401
RATE_LIMITED = 429
BAD_REQUEST = 400
INTERNAL = 500

# 能力未就绪
CAP_NOT_READY = 503

# TTS
TTS_EMPTY_TEXT = 1
TTS_TEXT_TOO_LONG = 1
TTS_ENGINE_UNAVAILABLE = 2
TTS_SYNTH_FAILED = 3
TTS_TOO_LARGE = 4

# ASR
ASR_BAD_WAV = 10
ASR_TOO_LARGE = 11
ASR_ENGINE_UNAVAILABLE = 12
ASR_EMPTY_AUDIO = 13
ASR_RECOG_FAILED = 14

# IME
IME_BAD_PY = 20
IME_PY_TOO_LONG = 21
IME_INTERNAL = 22


def err(code: int, msg: str) -> GwError:
    return GwError(code, msg)
