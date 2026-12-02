import os
import struct

from tests.conftest import make_wav_16k_mono


TOKEN = os.environ.get("T5_GW_TOKEN", "t5-dev-token-change-me")


def test_ping_capabilities(client):
    r = client.get("/v1/ping")
    assert r.status_code == 200
    body = r.json()
    assert body["code"] == 0
    data = body["data"]
    assert data["ver"] == "1.0"
    assert data["ime"] is True
    assert "tts" in data and "asr" in data


def test_token_missing_401(client):
    r = client.get("/v1/ping", headers={"X-T5-Token": ""})
    assert r.status_code == 401


def test_token_wrong_401(client):
    r = client.get("/v1/ping", headers={"X-T5-Token": "nope"})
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
    import wave
    w = wave.open(__import__("io").BytesIO(r.content))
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


def test_ime_candidates(client):
    r = client.post("/v1/ime", json={"py": "nihao", "ctx": [], "max": 9})
    assert r.status_code == 200
    body = r.json()
    assert body["code"] == 0
    assert "你好" in body["data"]["cands"]
    assert len(body["data"]["cands"]) <= 9


def test_ime_empty_py(client):
    r = client.post("/v1/ime", json={"py": "", "ctx": [], "max": 9})
    assert r.status_code == 200
    assert r.json()["data"]["cands"] == []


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


def test_error_json_structure_all(client):
    # 所有错误路径返回 {code,msg}
    r = client.post("/v1/ime", json={"py": "ni3"})
    assert set(r.json().keys()) == {"code", "msg"}
