"""ASR worker 进程模型单测：排队上限、超时后重启、未就绪码、ping 能力位、WAV 校验。

用假 worker 脚本（tests/fake_asr_worker.py）替代真实 sherpa-onnx，不依赖模型/依赖包。
"""
from __future__ import annotations

import os
import struct
import threading
import time

import pytest

from tests.conftest import GATEWAY_DIR, make_wav_16k_mono

FAKE_WORKER = os.path.join(GATEWAY_DIR, "tests", "fake_asr_worker.py")


def _wav(seconds: float = 1.0, sr: int = 16000, width: int = 2, ch: int = 1) -> bytes:
    frames = int(sr * seconds)
    pcm = struct.pack("<" + "h" * frames, *([1000] * frames))
    return make_wav_16k_mono(pcm, sr=sr, width=width, ch=ch)


def _engine(monkeypatch, **env):
    """构造注入假 worker 的 WorkerAsrEngine（需要模型目录存在才走到 spawn）。"""
    import tempfile

    model_dir = tempfile.mkdtemp(prefix="fake-asr-model-")
    open(os.path.join(model_dir, "model.int8.onnx"), "wb").close()
    open(os.path.join(model_dir, "tokens.txt"), "wb").close()
    monkeypatch.setenv("T5_GW_ASR_MODEL_DIR", model_dir)
    monkeypatch.setenv("T5_GW_ASR_PUNCT", "0")
    for k, v in env.items():
        monkeypatch.setenv(k, str(v))

    from app.config import load_settings
    from app.engines.asr_engine import WorkerAsrEngine

    s = load_settings()
    return WorkerAsrEngine(s, worker_script=FAKE_WORKER), s


# ---------- WAV 校验 ----------
def test_wav_rejects_bad_sample_rate(client):
    r = client.post("/v1/asr", content=_wav(sr=8000), headers={"Content-Type": "audio/wav"})
    assert r.json()["code"] == 10
    assert "16kHz" in r.json()["msg"]


def test_wav_rejects_bad_bit_depth(client):
    pcm = struct.pack("<" + "b" * 16000, *([0] * 16000))  # 8bit
    wav = make_wav_16k_mono(pcm, width=1)
    r = client.post("/v1/asr", content=wav, headers={"Content-Type": "audio/wav"})
    assert r.json()["code"] == 10
    assert "16bit" in r.json()["msg"]


def test_wav_rejects_stereo(client):
    pcm = struct.pack("<" + "h" * 32000, *([0] * 32000))
    wav = make_wav_16k_mono(pcm, ch=2)
    r = client.post("/v1/asr", content=wav, headers={"Content-Type": "audio/wav"})
    assert r.json()["code"] == 10
    assert "单声道" in r.json()["msg"]


def test_wav_rejects_too_large(client):
    big = b"\x00" * (700 * 1024 + 1)
    r = client.post("/v1/asr", content=big, headers={"Content-Type": "audio/wav"})
    assert r.json()["code"] == 11


def test_wav_rejects_over_20_seconds(make_client):
    c = make_client()
    # 20 秒 + 0.1 秒，WAV 约 640KB（未超 700KB，应命中时长上限）
    wav = _wav(seconds=20.1)
    assert len(wav) < 700 * 1024
    r = c.post("/v1/asr", content=wav, headers={"Content-Type": "audio/wav"})
    assert r.json()["code"] == 18
    assert "过长" in r.json()["msg"]


def test_wav_accepts_20_seconds(make_client):
    c = make_client()
    wav = _wav(seconds=20.0)
    r = c.post("/v1/asr", content=wav, headers={"Content-Type": "audio/wav"})
    assert r.json()["code"] == 0


def test_asr_empty_pcm(client):
    wav = make_wav_16k_mono(b"")
    r = client.post("/v1/asr", content=wav, headers={"Content-Type": "audio/wav"})
    assert r.json()["code"] == 13


# ---------- 未就绪 ----------
def test_not_ready_returns_business_code(make_client):
    class NotReady:
        name = "paraformer"
        available = False

        def recognize(self, pcm, sr, dur_ms):
            raise AssertionError("未就绪时不应调用引擎")

    c = make_client(asr=NotReady())
    r = c.post("/v1/asr", content=_wav(), headers={"Content-Type": "audio/wav"})
    assert r.json()["code"] == 16
    assert "未就绪" in r.json()["msg"]


def test_ping_asr_capability_false_when_not_ready(make_client):
    class NotReady:
        name = "paraformer"
        available = False

    c = make_client(asr=NotReady())
    body = c.get("/v1/ping").json()
    assert body["data"]["asr"] is False


def test_ping_asr_capability_true_when_ready(client):
    assert client.get("/v1/ping").json()["data"]["asr"] is True


def test_missing_model_dir_still_starts(make_client, monkeypatch):
    """模型目录不存在时服务照常启动，/v1/asr 返回未就绪码，ping asr=false。"""
    c = make_client(env={
        "T5_GW_ASR_ENGINE": "paraformer",
        "T5_GW_ASR_FORCE_MOCK": "0",
        "T5_GW_ASR_MODEL_DIR": "/nonexistent/asr-model-dir",
    })
    # 上面的 make_client 注入了 MockAsrEngine；这里单独验证 build 不会抛异常
    from app.config import load_settings
    from app.engines.asr_engine import build_asr_engine

    s = load_settings()
    eng = build_asr_engine(s)
    assert eng.available is False
    from app.engines.asr_service import AsrService
    svc = AsrService(eng, s)
    with pytest.raises(Exception) as ei:
        svc.recognize(_wav())
    assert getattr(ei.value, "code", None) == 16
    assert c.get("/v1/ping").status_code == 200


# ---------- 真实 worker 进程模型（假 worker） ----------
def test_fake_worker_roundtrip(monkeypatch):
    eng, _ = _engine(monkeypatch)
    try:
        assert eng.start() is True
        assert eng.available is True
        text = eng.recognize(b"\x00\x00" * 1600, 16000, 100)
        assert text.startswith("fake:")
    finally:
        eng.stop()


def test_queue_limit_returns_busy(monkeypatch):
    """并发 1 + 排队上限 1：第 3 个并发请求立刻返回“忙”（17），不等慢推理。"""
    eng, s = _engine(monkeypatch, T5_GW_ASR_QUEUE_MAX=1, T5_GW_FAKE_WORKER_SLOW_MS="600")
    try:
        assert eng.start() is True
        # 业务层名额：1 在跑 + 1 排队
        from app.engines.asr_service import AsrService

        svc = AsrService(eng, s)
        assert svc.try_enter() is True
        assert svc.try_enter() is True
        assert svc.try_enter() is False
        svc.leave()
        svc.leave()
        assert svc.try_enter() is True
        svc.leave()
        # 引擎内部的信号量同理：占满后立刻抛“忙”
        results = []

        def _call():
            try:
                results.append(("ok", eng.recognize(b"\x00\x00" * 800, 16000, 50)))
            except Exception as e:  # noqa: BLE001
                results.append(("err", getattr(e, "code", None)))

        threads = [threading.Thread(target=_call) for _ in range(3)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(timeout=5)
        codes = sorted(str(r[1]) for r in results if r[0] == "err")
        assert "17" in codes, results
    finally:
        eng.stop()


def test_timeout_kills_and_restarts_worker(monkeypatch, tmp_path):
    """worker 卡住超过 asr_timeout：返回 15，旧进程被杀，后台重启出新 worker。"""
    slow_once = str(tmp_path / "slow-once.marker")
    eng, _ = _engine(
        monkeypatch,
        T5_GW_ASR_TIMEOUT="0.4",
        T5_GW_FAKE_WORKER_SLOW_MS="5000",
        T5_GW_FAKE_WORKER_SLOW_ONCE_FILE=slow_once,
    )
    try:
        assert eng.start() is True
        old_pid = eng._proc.pid
        t0 = time.monotonic()
        with pytest.raises(Exception) as ei:
            eng.recognize(b"\x00\x00" * 800, 16000, 50)
        elapsed = time.monotonic() - t0
        assert getattr(ei.value, "code", None) == 15
        assert elapsed < 2.0, f"超时后应立即返回，实际 {elapsed:.2f}s"
        # 旧进程应已被终止
        assert eng._proc is None or eng._proc.pid != old_pid
        # 等后台重启完成（加载很快：假 worker 无模型）
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and not eng.available:
            time.sleep(0.05)
        assert eng.available is True
        assert eng._proc is not None and eng._proc.pid != old_pid
        # 新 worker 能正常服务
        text = eng.recognize(b"\x00\x00" * 800, 16000, 50)
        assert text.startswith("fake:")
    finally:
        eng.stop()


def test_worker_crash_returns_error_and_restarts(monkeypatch):
    eng, _ = _engine(monkeypatch)
    try:
        assert eng.start() is True
        old_pid = eng._proc.pid
        # 模拟 worker 崩溃：直接杀掉
        eng._proc.kill()
        eng._proc.wait(timeout=3)
        with pytest.raises(Exception) as ei:
            eng.recognize(b"\x00\x00" * 800, 16000, 50)
        assert getattr(ei.value, "code", None) in (14, 16)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and not eng.available:
            time.sleep(0.05)
        assert eng.available is True
        assert eng._proc.pid != old_pid
    finally:
        eng.stop()


def test_worker_fatal_start_marks_not_ready(monkeypatch, tmp_path):
    """worker 加载失败（ready ok=false）：available=False，/v1/asr 返回 16。"""
    eng, s = _engine(monkeypatch, T5_GW_FAKE_WORKER_FAIL="1")
    try:
        assert eng.start() is False
        assert eng.available is False
        from app.engines.asr_service import AsrService

        svc = AsrService(eng, s)
        with pytest.raises(Exception) as ei:
            svc.recognize(_wav())
        assert getattr(ei.value, "code", None) == 16
    finally:
        eng.stop()


def test_text_truncated_to_500_chars(make_client):
    class LongText:
        name = "paraformer"
        available = True

        def recognize(self, pcm, sr, dur_ms):
            return "字" * 600

    c = make_client(asr=LongText())
    r = c.post("/v1/asr", content=_wav(), headers={"Content-Type": "audio/wav"})
    assert r.json()["code"] == 0
    assert len(r.json()["data"]["text"]) == 500
