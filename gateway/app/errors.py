"""统一错误码与人话文案（设计文档 §3.2）。

错误统一 `{"code":<非0>,"msg":"人话错误"}`，板子按 code/msg 显示；
完整错误码表维护在 gateway/README.md，改这里时同步 README。
HTTP 层只用 401（令牌无效）、413（请求体过大）、429（限流）和 5xx 兜底；
其余业务错误走 HTTP 200 + body 内非 0 code。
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
BAD_REQUEST = 400
BAD_TOKEN = 401
PAYLOAD_TOO_LARGE = 413
RATE_LIMITED = 429
INTERNAL = 500
CAP_NOT_READY = 503

# TTS
TTS_EMPTY_TEXT = 1
TTS_TEXT_TOO_LONG = 1
TTS_ENGINE_UNAVAILABLE = 2
TTS_SYNTH_FAILED = 3
TTS_TOO_LARGE = 4
TTS_TIMEOUT = 5

# ASR
ASR_BAD_WAV = 10
ASR_TOO_LARGE = 11
ASR_ENGINE_UNAVAILABLE = 12
ASR_EMPTY_AUDIO = 13
ASR_RECOG_FAILED = 14
ASR_TIMEOUT = 15
ASR_NOT_READY = 16  # 识别模型未加载成功/worker 未就绪（模型目录缺失或加载失败）
ASR_BUSY = 17  # 并发=1 且排队已满，立刻返回“忙”
ASR_TOO_LONG = 18  # 音频时长超过 20 秒（与大小上限 700KB 分开报，设备能区分）

# IME
IME_BAD_PY = 20
IME_PY_TOO_LONG = 21
IME_INTERNAL = 22
IME_TIMEOUT = 23

def err(code: int, msg: str) -> GwError:
    return GwError(code, msg)
