import io
import struct
import time
import wave

import pytest

from tests.conftest import SlowAsr, SlowTts, make_wav_16k_mono

TOKEN = "placeholder-token-for-tests"


def test_ping_capabilities(client):
    r = client.get("/v1/ping")
    assert r.status_code == 200
    body = r.json()
    assert body["code"] == 0
    data = body["data"]
    assert data["ver"] == "1.0"
    assert data["ime"] is True  # 真实 IME 引擎加载 data/ime_lexicon.bin
    assert "tts" in data and "asr" in data


def test_token_missing_401(client):
    r = client.get("/v1/ping", headers={"X-T5-Token": ""})
    assert r.status_code == 401


def test_token_wrong_401(client):
    r = client.get("/v1/ping", headers={"X-T5-Token": "nope"})
    assert r.status_code == 401


def test_token_authorization_bearer_ok(client):
    r = client.get("/v1/ping", headers={"Authorization": f"Bearer {TOKEN}"})
    assert r.status_code == 200
    assert r.json()["code"] == 0


def test_token_authorization_bearer_wrong_401(client):
    r = client.get(
        "/v1/ping",
        headers={"X-T5-Token": "", "Authorization": "Bearer wrong-token"},
    )
    assert r.status_code == 401


def test_healthz_no_token(client):
    r = client.get("/healthz")
    assert r.status_code == 200
    assert r.json()["ok"] is True


def test_tts_ok_wav(client, state):
    r = client.post("/v1/tts", json={"text": "你好世界", "voice": "", "speed": 1.0})
    assert r.status_code == 200
    assert r.headers["content-type"] == "audio/wav"
    assert len(r.content) > 44
    # WAV 头校验 16k/16bit/mono
    w = wave.open(io.BytesIO(r.content))
    assert w.getframerate() == 16000
    assert w.getsampwidth() == 2
    assert w.getnchannels() == 1


def test_tts_empty_text(client):
    r = client.post("/v1/tts", json={"text": ""})
    assert r.status_code == 200
    body = r.json()
    assert body["code"] != 0
    assert body["msg"]


def test_tts_too_long(client):
    r = client.post("/v1/tts", json={"text": "啊" * 201})
    body = r.json()
    assert body["code"] != 0
    assert "过长" in body["msg"]


def test_tts_error_json_structure(client):
    r = client.post("/v1/tts", json={"text": "啊" * 201})
    body = r.json()
    assert set(body.keys()) == {"code", "msg"}


def test_invalid_json_returns_bad_request(client):
    r = client.post("/v1/tts", content=b"{not-json", headers={"Content-Type": "application/json"})
    assert r.status_code == 200
    body = r.json()
    assert body["code"] == 400
    assert "JSON" in body["msg"]


def test_tts_timeout_returns_business_error(make_client):
    c = make_client(env={"T5_GW_TTS_TIMEOUT": "0.05"}, tts=SlowTts(0.5))
    t0 = time.monotonic()
    r = c.post("/v1/tts", json={"text": "你好"})
    elapsed = time.monotonic() - t0
    assert r.status_code == 200
    body = r.json()
    assert body["code"] == 5
    assert "超时" in body["msg"]
    assert elapsed < 0.4  # 不等慢推理跑完


def test_asr_ok_json(client):
    pcm = struct.pack("<" + "h" * 8000, *([0] * 8000))
    wav = make_wav_16k_mono(pcm)
    r = client.post("/v1/asr", content=wav, headers={"Content-Type": "audio/wav"})
    assert r.status_code == 200
    body = r.json()
    assert body["code"] == 0
    assert "text" in body["data"]
    assert body["data"]["engine"] == "mock"
    assert body["data"]["dur_ms"] == 500


def test_asr_timeout_returns_business_error(make_client):
    c = make_client(env={"T5_GW_ASR_TIMEOUT": "0.05"}, asr=SlowAsr(0.5))
    pcm = struct.pack("<" + "h" * 8000, *([0] * 8000))
    wav = make_wav_16k_mono(pcm)
    r = c.post("/v1/asr", content=wav, headers={"Content-Type": "audio/wav"})
    assert r.status_code == 200
    body = r.json()
    assert body["code"] == 15
    assert "超时" in body["msg"]


def test_asr_too_large(client):
    big = b"\x00" * (360 * 1024 + 1)
    r = client.post("/v1/asr", content=big, headers={"Content-Type": "audio/wav"})
    assert r.status_code == 200
    assert r.json()["code"] != 0


def test_asr_bad_wav(client):
    r = client.post("/v1/asr", content=b"not a wav at all", headers={"Content-Type": "audio/wav"})
    assert r.status_code == 200
    assert r.json()["code"] != 0


def test_asr_wrong_sample_rate(client):
    pcm = struct.pack("<" + "h" * 8000, *([0] * 8000))
    wav = make_wav_16k_mono(pcm, sr=8000)  # 8k，应被拒
    r = client.post("/v1/asr", content=wav, headers={"Content-Type": "audio/wav"})
    assert r.status_code == 200
    assert r.json()["code"] != 0


# ---------- IME（真实引擎，不再 mock） ----------
def test_ime_candidates(client):
    r = client.post("/v1/ime", json={"py": "nihao", "ctx": [], "max": 9})
    assert r.status_code == 200
    body = r.json()
    assert body["code"] == 0
    assert body["data"]["cands"][0] == "你好"
    assert len(body["data"]["cands"]) <= 9
    assert isinstance(body["data"]["more"], bool)


def test_ime_page_echo(client):
    r = client.post("/v1/ime", json={"py": "shi", "page": 1})
    data = r.json()["data"]
    assert data["cands"]
    # page 1 与 page 0 不应重复
    r0 = client.post("/v1/ime", json={"py": "shi", "page": 0})
    assert set(data["cands"]).isdisjoint(set(r0.json()["data"]["cands"]))


def test_ime_empty_py(client):
    r = client.post("/v1/ime", json={"py": "", "ctx": [], "max": 9})
    assert r.status_code == 200
    data = r.json()["data"]
    assert data["cands"] == []
    assert data["more"] is False


def test_ime_id_echo(client):
    r = client.post("/v1/ime", json={"py": "zhongguo", "ctx": [], "max": 9})
    assert r.json()["data"]["id"] == "zhongguo"


def test_ime_bad_py(client):
    r = client.post("/v1/ime", json={"py": "ni3hao", "ctx": [], "max": 9})
    assert r.status_code == 200
    assert r.json()["code"] != 0


def test_ime_too_long(client):
    r = client.post("/v1/ime", json={"py": "a" * 41, "ctx": [], "max": 9})
    assert r.status_code == 200
    assert r.json()["code"] != 0


def test_ime_bad_ctx(client):
    r = client.post("/v1/ime", json={"py": "nihao", "ctx": "not-a-list"})
    assert r.status_code == 200
    assert r.json()["code"] == 400


def test_error_json_structure_all(client):
    # 所有错误路径返回 {code,msg}
    r = client.post("/v1/ime", json={"py": "ni3"})
    assert set(r.json().keys()) == {"code", "msg"}


def test_ime_timeout_business_error(make_state):
    from fastapi.testclient import TestClient
    from app.main import create_app

    class SlowIme:
        ready = True

        def suggest(self, py, ctx, mx, page):
            time.sleep(0.5)
            return ["你"], [], False

    st = make_state(env={"T5_GW_IME_TIMEOUT": "0.05"})
    st["ime"] = SlowIme()
    app = create_app(st)
    with TestClient(app) as c:
        c.headers["X-T5-Token"] = st["settings"].token
        r = c.post("/v1/ime", json={"py": "ni"})
        body = r.json()
        assert body["code"] == 23
        assert "超时" in body["msg"]


def test_token_missing_refuses_start(monkeypatch, capsys):
    from app.config import load_settings
    from app.main import create_app

    monkeypatch.delenv("T5_GW_TOKEN", raising=False)
    s = load_settings()
    assert s.token == ""
    with pytest.raises(RuntimeError) as exc:
        create_app()
    assert "T5_GW_TOKEN" in str(exc.value)
    captured = capsys.readouterr()
    assert "T5_GW_TOKEN" in captured.err
