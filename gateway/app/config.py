"""集中读取环境变量并提供默认值（均可用环境变量覆盖）。

设计文档 §4：单容器单进程 FastAPI，环境变量化配置，便于 docker-compose 注入。
"""
from __future__ import annotations

import os
from dataclasses import dataclass


def _env(key: str, default: str) -> str:
    val = os.environ.get(key)
    return val if val is not None and val != "" else default


def _env_bool(key: str, default: bool) -> bool:
    val = os.environ.get(key)
    if val is None or val == "":
        return default
    return val.strip().lower() in ("1", "true", "yes", "on")


def _env_int(key: str, default: int) -> int:
    val = os.environ.get(key)
    if val is None or val == "":
        return default
    try:
        return int(val)
    except ValueError:
        return default


@dataclass(frozen=True)
class Settings:
    # 服务
    host: str = _env("T5_GW_HOST", "0.0.0.0")
    port: int = _env_int("T5_GW_PORT", 8443)

    # 认证
    token: str = _env("T5_GW_TOKEN", "t5-dev-token-change-me")

    # 限流：每 IP 每分钟
    rate_limit_per_min: int = _env_int("T5_GW_RATE_LIMIT", 30)

    # TTS
    tts_engine: str = _env("T5_GW_TTS_ENGINE", "piper")  # piper | edge | none
    piper_model: str = _env(
        "T5_GW_PIPER_MODEL",
        "models/zh_CN-huayan-medium.onnx",
    )
    piper_config: str = _env(
        "T5_GW_PIPER_CONFIG",
        "models/zh_CN-huayan-medium.onnx.json",
    )
    edge_voice: str = _env("T5_GW_EDGE_VOICE", "zh-CN-XiaoxiaoNeural")
    tts_max_text: int = _env_int("T5_GW_TTS_MAX_TEXT", 200)  # 设计文档：>200 拒绝
    tts_max_bytes: int = _env_int("T5_GW_TTS_MAX_BYTES", 700 * 1024)  # >700KB 拒绝
    tts_sample_rate: int = _env_int("T5_GW_TTS_SR", 16000)
    tts_target_sample_rate: int = 16000  # 板子只认 16k/16bit/mono

    # ASR
    asr_model_dir: str = _env("T5_GW_ASR_MODEL_DIR", "models/funasr")
    asr_engine_name: str = _env("T5_GW_ASR_ENGINE", "paraformer")
    asr_max_bytes: int = _env_int("T5_GW_ASR_MAX_BYTES", 360 * 1024)  # >360KB 拒绝
    asr_sample_rate: int = 16000

    # IME
    ime_dict_path: str = _env("T5_GW_IME_DICT", "data/ime_dict.json")
    ime_max_cands: int = 9  # 设计文档：最多 9 候选

    # 并发=1：TTS/ASR 推理串行
    infer_concurrency: int = _env_int("T5_GW_INFER_CONCURRENCY", 1)

    # 日志
    log_level: str = _env("T5_GW_LOG_LEVEL", "INFO").upper()


def load_settings() -> Settings:
    return Settings()
