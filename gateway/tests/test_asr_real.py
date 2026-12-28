"""真实 ASR 引擎测试：走 /v1/asr 全链路（含独立 worker 子进程 + 标点模型）。

模型/音频来自环境变量，缺失时自动 skip（不依赖网络、不依赖本机 /tmp）：
- T5_GW_ASR_MODEL_DIR：paraformer 模型目录（含 model.int8.onnx/tokens.txt）
- T5_GW_ASR_PUNCT_DIR：标点模型目录（可选，T5_GW_ASR_PUNCT=0 关闭）
- T5_GW_ASR_AUDIO：16k/16bit/mono WAV（可选；给了才跑端到端断言）
"""
from __future__ import annotations

import os
import tempfile

import pytest

from tests.conftest import GATEWAY_DIR

_MODEL_DIR = os.environ.get("T5_GW_ASR_MODEL_DIR", "")
_PUNC_DIR = os.environ.get("T5_GW_ASR_PUNCT_DIR", "")
_AUDIO = os.environ.get("T5_GW_ASR_AUDIO", "")
_MODEL_OK = bool(_MODEL_DIR) and os.path.isfile(
    os.path.join(_MODEL_DIR, "model.int8.onnx")
)


@pytest.fixture
def real_asr_state(monkeypatch):
    """构造使用真实模型的 app state（TTS 用 none，ASR 用真实 worker）。"""
    if not _MODEL_OK:
        pytest.skip("未设置 T5_GW_ASR_MODEL_DIR 或模型文件缺失，跳过真实 ASR 测试")
    monkeypatch.setenv("T5_GW_TOKEN", "placeholder-token-for-tests")
    monkeypatch.setenv("T5_GW_TTS_ENGINE", "none")
    # conftest 顶层默认设了 mock；真实模型测试必须覆盖掉
    monkeypatch.setenv("T5_GW_ASR_ENGINE", "paraformer")
    monkeypatch.delenv("T5_GW_ASR_FORCE_MOCK", raising=False)
    monkeypatch.setenv("T5_GW_ASR_MODEL_DIR", _MODEL_DIR)
    monkeypatch.setenv("T5_GW_ASR_PUNCT", "0" if os.environ.get("T5_GW_ASR_PUNCT") == "0" else "1")
    if _PUNC_DIR:
        monkeypatch.setenv("T5_GW_ASR_PUNCT_DIR", _PUNC_DIR)
    # 20 秒上限用例需要：21s 音频按 dur_ms 拒，与大小上限（700KB）分开
    monkeypatch.setenv("T5_GW_ASR_MAX_DUR_MS", "20000")

    from app.config import load_settings
    from app.engines import build_app_state

    s = load_settings()
    return build_app_state(s)


@pytest.fixture
def real_asr_client(real_asr_state):
    from fastapi.testclient import TestClient
    from app.main import create_app

    app = create_app(real_asr_state)
    with TestClient(app) as c:
        c.headers["X-T5-Token"] = real_asr_state["settings"].token
        yield c
    # lifespan 退出时 worker 会被显式 stop
    try:
        real_asr_state["asr"].engine.stop()
    except Exception:  # noqa: BLE001
        pass


def test_real_asr_ping_capability(real_asr_client):
    body = real_asr_client.get("/v1/ping").json()
    assert body["code"] == 0
    assert body["data"]["asr"] is True


@pytest.mark.skipif(not _AUDIO or not os.path.isfile(_AUDIO), reason="未设置 T5_GW_ASR_AUDIO，跳过真实识别")
def test_real_asr_recognizes_keyword(real_asr_client):
    audio = open(_AUDIO, "rb").read()
    r = real_asr_client.post("/v1/asr", content=audio, headers={"Content-Type": "audio/wav"})
    assert r.status_code == 200
    body = r.json()
    assert body["code"] == 0, body
    text = body["data"]["text"]
    dur = body["data"]["dur_ms"]
    assert dur > 0
    # 本机 10s 测试音频的识别结果（含/不含标点都包含这些关键字）
    for kw in ("金融", "问题", "三个"):
        assert kw in text, f"识别结果缺少关键字 {kw}：{text}"
    # 启用标点时应带中文标点
    if os.environ.get("T5_GW_ASR_PUNCT", "1") != "0" and _PUNC_DIR:
        assert any(ch in text for ch in "，。！？、；："), f"开启标点后应含中文标点：{text}"


@pytest.mark.skipif(not _AUDIO or not os.path.isfile(_AUDIO), reason="未设置 T5_GW_ASR_AUDIO，跳过真实识别")
def test_real_asr_engine_field(real_asr_client):
    audio = open(_AUDIO, "rb").read()
    r = real_asr_client.post("/v1/asr", content=audio, headers={"Content-Type": "audio/wav"})
    assert r.json()["code"] == 0
    assert r.json()["data"]["engine"] == "paraformer"
