"""集中读取环境变量并提供默认值（均可用环境变量覆盖）。

为什么不在类定义时读 env：测试/部署脚本会在导入模块后再设环境变量，
类属性默认值在 import 时就固定了，monkeypatch 不生效。所有 env 读取
放到 load_settings() 里，每次调用得到当前环境配置。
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


def _env_float(key: str, default: float) -> float:
    val = os.environ.get(key)
    if val is None or val == "":
        return default
    try:
        return float(val)
    except ValueError:
        return default


def _env_list(key: str) -> tuple[str, ...]:
    raw = os.environ.get(key, "")
    return tuple(x.strip() for x in raw.split(",") if x.strip())


@dataclass(frozen=True)
class Settings:
    # 服务
    host: str = "0.0.0.0"
    port: int = 8443

    # 认证：不再有代码内默认 token；空值由 create_app() 拒绝启动
    token: str = ""

    # 可信反向代理（逗号分隔 IP/CIDR）；只有直接对端在这个列表里才采信 X-Forwarded-For
    trusted_proxies: tuple[str, ...] = ()

    # 限流：按端点每分钟上限（按客户端 IP/可信代理还原后的真实 IP 计数）
    rate_limit_ime: int = 600
    rate_limit_tts: int = 30
    rate_limit_asr: int = 20
    rate_limit_ping: int = 60
    rate_limit_chat: int = 60
    rate_limit_default: int = 60  # 未列出的路径；兼容旧 T5_GW_RATE_LIMIT
    rate_limit_per_min: int = 60  # 仅兼容旧属性访问，等同 rate_limit_default
    rate_max_keys: int = 4096  # 限流计数字典上限，超限清理过期/最旧项

    # 请求体上限（字节，按端点）
    max_body_ime: int = 8 * 1024
    max_body_tts: int = 8 * 1024
    max_body_asr: int = 800 * 1024  # 业务层另有 700KB 限制，这里留余量让它回业务码
    max_body_chat: int = 512 * 1024
    max_body_ping: int = 4 * 1024
    max_body_default: int = 64 * 1024

    # TTS
    tts_engine: str = "piper"  # piper | edge | none
    piper_model: str = "models/zh_CN-huayan-medium.onnx"
    piper_config: str = "models/zh_CN-huayan-medium.onnx.json"
    edge_voice: str = "zh-CN-XiaoxiaoNeural"
    tts_max_text: int = 200  # 设计文档：>200 拒绝
    tts_max_bytes: int = 700 * 1024  # >700KB 拒绝
    tts_sample_rate: int = 16000
    tts_target_sample_rate: int = 16000  # 板子只认 16k/16bit/mono
    tts_timeout: float = 15.0  # 推理超时（秒），超时返回业务错误码

    # ASR（sherpa-onnx + paraformer-zh-small int8；模型放在独立常驻子进程）
    asr_model_dir: str = "models/sherpa-onnx-paraformer-zh-small-2024-03-09"
    asr_engine_name: str = "paraformer"
    asr_punct: bool = True  # 是否启用中文标点模型（模型缺失时自动降级为无标点）
    asr_punct_dir: str = "models/punct-int8"
    asr_threads: int = 2  # onnxruntime 线程数（目标机 2 核）
    asr_max_bytes: int = 700 * 1024  # >700KB 拒绝
    asr_max_dur_ms: int = 20 * 1000  # >20 秒拒绝
    asr_sample_rate: int = 16000
    asr_timeout: float = 8.0  # 单次识别超时（秒），超时杀掉并重启 worker
    asr_start_timeout: float = 60.0  # worker 启动（加载模型+预热）超时（秒）
    asr_queue_max: int = 2  # 排队上限（并发=1 时最多再排 2 个，满了返回“忙”）

    # IME
    ime_lexicon_path: str = "data/ime_lexicon.bin"
    ime_dict_path: str = "data/ime_dict.json"  # 旧字段，保留兼容配置读取，不再使用
    ime_max_cands: int = 9  # 设计文档：最多 9 候选
    ime_timeout: float = 1.0

    # 并发=1：TTS/ASR 推理串行
    infer_concurrency: int = 1

    # AI 转发（OpenAI 兼容）
    upstream_base_url: str = ""
    upstream_api_key: str = ""
    upstream_model: str = ""
    upstream_system_prompt: str = ""
    upstream_connect_timeout: float = 5.0
    upstream_timeout: float = 60.0
    chat_usage_file: str = "data/chat_usage.json"

    # 日志
    log_level: str = "INFO"


def load_settings() -> Settings:
    rate_default = _env_int("T5_GW_RATE_LIMIT", 60)
    return Settings(
        host=_env("T5_GW_HOST", "0.0.0.0"),
        port=_env_int("T5_GW_PORT", 8443),
        token=_env("T5_GW_TOKEN", "").strip(),
        trusted_proxies=_env_list("T5_GW_TRUSTED_PROXIES"),

        rate_limit_ime=_env_int("T5_GW_RATE_LIMIT_IME", 600),
        rate_limit_tts=_env_int("T5_GW_RATE_LIMIT_TTS", 30),
        rate_limit_asr=_env_int("T5_GW_RATE_LIMIT_ASR", 20),
        rate_limit_ping=_env_int("T5_GW_RATE_LIMIT_PING", 60),
        rate_limit_chat=_env_int("T5_GW_RATE_LIMIT_CHAT", 60),
        rate_limit_default=rate_default,
        rate_limit_per_min=rate_default,
        rate_max_keys=_env_int("T5_GW_RATE_MAX_KEYS", 4096),

        max_body_ime=_env_int("T5_GW_MAX_BODY_IME", 8 * 1024),
        max_body_tts=_env_int("T5_GW_MAX_BODY_TTS", 8 * 1024),
        max_body_asr=_env_int("T5_GW_MAX_BODY_ASR", 800 * 1024),
        max_body_chat=_env_int("T5_GW_MAX_BODY_CHAT", 512 * 1024),
        max_body_ping=_env_int("T5_GW_MAX_BODY_PING", 4 * 1024),
        max_body_default=_env_int("T5_GW_MAX_BODY_DEFAULT", 64 * 1024),

        tts_engine=_env("T5_GW_TTS_ENGINE", "piper"),
        piper_model=_env("T5_GW_PIPER_MODEL", "models/zh_CN-huayan-medium.onnx"),
        piper_config=_env("T5_GW_PIPER_CONFIG", "models/zh_CN-huayan-medium.onnx.json"),
        edge_voice=_env("T5_GW_EDGE_VOICE", "zh-CN-XiaoxiaoNeural"),
        tts_max_text=_env_int("T5_GW_TTS_MAX_TEXT", 200),
        tts_max_bytes=_env_int("T5_GW_TTS_MAX_BYTES", 700 * 1024),
        tts_sample_rate=_env_int("T5_GW_TTS_SR", 16000),
        tts_target_sample_rate=16000,
        tts_timeout=_env_float("T5_GW_TTS_TIMEOUT", 15.0),

        asr_model_dir=_env(
            "T5_GW_ASR_MODEL_DIR", "models/sherpa-onnx-paraformer-zh-small-2024-03-09"
        ),
        asr_engine_name=_env("T5_GW_ASR_ENGINE", "paraformer"),
        asr_punct=_env_bool("T5_GW_ASR_PUNCT", True),
        asr_punct_dir=_env("T5_GW_ASR_PUNCT_DIR", "models/punct-int8"),
        asr_threads=_env_int("T5_GW_ASR_THREADS", 2),
        asr_max_bytes=_env_int("T5_GW_ASR_MAX_BYTES", 700 * 1024),
        asr_max_dur_ms=_env_int("T5_GW_ASR_MAX_DUR_MS", 20 * 1000),
        asr_sample_rate=16000,
        asr_timeout=_env_float("T5_GW_ASR_TIMEOUT", 8.0),
        asr_start_timeout=_env_float("T5_GW_ASR_START_TIMEOUT", 60.0),
        asr_queue_max=_env_int("T5_GW_ASR_QUEUE_MAX", 2),

        ime_lexicon_path=_env("T5_GW_IME_LEXICON", "data/ime_lexicon.bin"),
        ime_dict_path=_env("T5_GW_IME_DICT", "data/ime_dict.json"),
        ime_max_cands=9,
        ime_timeout=_env_float("T5_GW_IME_TIMEOUT", 1.0),

        infer_concurrency=_env_int("T5_GW_INFER_CONCURRENCY", 1),

        upstream_base_url=_env("UPSTREAM_BASE_URL", "").strip(),
        upstream_api_key=_env("UPSTREAM_API_KEY", "").strip(),
        upstream_model=_env("UPSTREAM_MODEL", "").strip(),
        upstream_system_prompt=_env("UPSTREAM_SYSTEM_PROMPT", ""),
        upstream_connect_timeout=_env_float("UPSTREAM_CONNECT_TIMEOUT", 5.0),
        upstream_timeout=_env_float("UPSTREAM_TIMEOUT", 60.0),
        chat_usage_file=_env("T5_GW_CHAT_USAGE_FILE", "data/chat_usage.json"),

        log_level=_env("T5_GW_LOG_LEVEL", "INFO").upper(),
    )
