"""C 项：/v1/chat/completions 转发测试（真实本地假上游，不用 mock transport）。"""
from __future__ import annotations

import json
import logging
import socket
import threading
import time

import httpx
import pytest
import uvicorn
from fastapi import FastAPI, Request
from fastapi.responses import JSONResponse, StreamingResponse

from tests.conftest import GATEWAY_DIR  # noqa: F401  (保证 sys.path 已插入)

UPSTREAM_KEY = "placeholder-upstream-key"
DEVICE_KEY = "placeholder-device-key"


def _free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def _make_upstream_app(seen: list[dict]) -> FastAPI:
    up = FastAPI()

    @up.post("/v1/chat/completions")
    async def cc(request: Request):
        raw = await request.body()
        body = json.loads(raw)
        seen.append({
            "auth": request.headers.get("authorization"),
            "body": body,
        })
        if body.get("model") == "err400":
            return JSONResponse(
                status_code=400,
                content={"error": {"message": "context_length_exceeded",
                                   "type": "invalid_request_error",
                                   "code": "context_length_exceeded"}},
            )
        if body.get("model") == "err500":
            return JSONResponse(status_code=500, content={"error": {"message": "upstream boom"}})
        if any(m.get("content") == "slow" for m in body.get("messages", []) if isinstance(m, dict)):
            import asyncio

            await asyncio.sleep(1.5)
        if body.get("stream") is True:
            async def gen():
                import asyncio

                for i in range(3):
                    yield f'data: {{"choices":[{{"index":0,"delta":{{"content":"c{i}"}}}}]}}\n\n'.encode()
                    await asyncio.sleep(0.2)
                yield b"data: [DONE]\n\n"

            return StreamingResponse(gen(), media_type="text/event-stream")
        return {
            "id": "chatcmpl-local",
            "object": "chat.completion",
            "model": body.get("model"),
            "choices": [{
                "index": 0,
                "message": {"role": "assistant", "content": "pong"},
                "finish_reason": "stop",
            }],
        }

    return up


@pytest.fixture
def upstream():
    seen: list[dict] = []
    port = _free_port()
    app = _make_upstream_app(seen)
    server = uvicorn.Server(uvicorn.Config(app, host="127.0.0.1", port=port, log_level="warning"))
    thread = threading.Thread(target=server.run, daemon=True)
    thread.start()
    for _ in range(200):
        if server.started:
            break
        time.sleep(0.02)
    assert server.started
    yield {"port": port, "seen": seen}
    server.should_exit = True
    thread.join(timeout=5)


def _base_env(port: int, usage_file, **extra):
    env = {
        "UPSTREAM_BASE_URL": f"http://127.0.0.1:{port}/v1",
        "T5_GW_CHAT_USAGE_FILE": str(usage_file),
    }
    env.update(extra)
    return env


def test_server_key_mode_and_model_override_and_system_prompt(make_client, upstream, tmp_path):
    c = make_client(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=UPSTREAM_KEY,
        UPSTREAM_MODEL="server-model",
        UPSTREAM_SYSTEM_PROMPT="server-system-prompt",
    ))
    r = c.post("/v1/chat/completions", json={
        "model": "device-model",
        "messages": [{"role": "user", "content": "你好"}],
        "temperature": 0.3,
    })
    assert r.status_code == 200
    assert r.json()["choices"][0]["message"]["content"] == "pong"
    item = upstream["seen"][-1]
    assert item["auth"] == f"Bearer {UPSTREAM_KEY}"
    assert item["body"]["model"] == "server-model"
    assert item["body"]["temperature"] == 0.3  # 其余字段原样转发
    msgs = item["body"]["messages"]
    assert msgs[0] == {"role": "system", "content": "server-system-prompt"}
    assert msgs[-1] == {"role": "user", "content": "你好"}


def test_system_prompt_not_duplicated_when_device_has_system(make_client, upstream, tmp_path):
    c = make_client(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=UPSTREAM_KEY,
        UPSTREAM_SYSTEM_PROMPT="server-system-prompt",
    ))
    r = c.post("/v1/chat/completions", json={
        "model": "m",
        "messages": [
            {"role": "system", "content": "device-system"},
            {"role": "user", "content": "hi"},
        ],
    })
    assert r.status_code == 200
    msgs = upstream["seen"][-1]["body"]["messages"]
    assert [m for m in msgs if m.get("role") == "system"] == [
        {"role": "system", "content": "device-system"}
    ]
    assert "server-system-prompt" not in json.dumps(msgs, ensure_ascii=False)


def test_passthrough_device_key_mode(make_client, upstream, tmp_path):
    # 服务端不配密钥：设备 Authorization: Bearer <上游 key> 原样转发；无需 X-T5-Token
    c = make_client(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=None,
        UPSTREAM_MODEL=None,
        UPSTREAM_SYSTEM_PROMPT="",
    ))
    r = c.post(
        "/v1/chat/completions",
        headers={"X-T5-Token": "", "Authorization": f"Bearer {DEVICE_KEY}"},
        json={"model": "device-model", "messages": [{"role": "user", "content": "hi"}]},
    )
    assert r.status_code == 200
    item = upstream["seen"][-1]
    assert item["auth"] == f"Bearer {DEVICE_KEY}"
    assert item["body"]["model"] == "device-model"
    # 没配服务端 system prompt 就不插入
    assert item["body"]["messages"] == [{"role": "user", "content": "hi"}]


def test_server_key_mode_rejects_device_upstream_key_as_gateway_auth(make_client, upstream, tmp_path):
    c = make_client(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=UPSTREAM_KEY,
    ))
    r = c.post(
        "/v1/chat/completions",
        headers={"X-T5-Token": "", "Authorization": f"Bearer {DEVICE_KEY}"},
        json={"model": "m", "messages": [{"role": "user", "content": "hi"}]},
    )
    assert r.status_code == 401


def test_server_key_mode_accepts_gateway_token_via_bearer(make_client, upstream, tmp_path):
    c = make_client(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=UPSTREAM_KEY,
    ))
    r = c.post(
        "/v1/chat/completions",
        headers={
            "X-T5-Token": "",
            "Authorization": "Bearer placeholder-token-for-tests",
        },
        json={"model": "m", "messages": [{"role": "user", "content": "hi"}]},
    )
    assert r.status_code == 200
    assert upstream["seen"][-1]["auth"] == f"Bearer {UPSTREAM_KEY}"


@pytest.mark.parametrize("model,status", [("err400", 400), ("err500", 500)])
def test_upstream_error_passthrough(make_client, upstream, tmp_path, model, status):
    c = make_client(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=UPSTREAM_KEY,
    ))
    r = c.post("/v1/chat/completions", json={
        "model": model,
        "messages": [{"role": "user", "content": "hi"}],
    })
    assert r.status_code == status
    if model == "err400":
        assert r.json() == {"error": {
            "message": "context_length_exceeded",
            "type": "invalid_request_error",
            "code": "context_length_exceeded",
        }}


def test_streaming_sse_chunk_passthrough(make_client, upstream, tmp_path):
    c = make_client(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=UPSTREAM_KEY,
    ))
    with c.stream("POST", "/v1/chat/completions", json={
        "model": "m", "stream": True,
        "messages": [{"role": "user", "content": "hi"}],
    }) as r:
        assert r.status_code == 200
        assert "text/event-stream" in r.headers.get("content-type", "")
        data = b"".join(r.iter_bytes())
    assert b"c0" in data and b"c1" in data and b"c2" in data
    assert b"[DONE]" in data


def test_streaming_is_incremental_not_buffered(make_state, upstream, tmp_path):
    """用真实 uvicorn 跑网关，确认 SSE 块按上游节奏到达（不是攒到最后）。"""
    port = _free_port()
    st = make_state(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=UPSTREAM_KEY,
    ))
    from app.main import create_app

    app = create_app(st)
    server = uvicorn.Server(uvicorn.Config(app, host="127.0.0.1", port=port, log_level="warning"))
    thread = threading.Thread(target=server.run, daemon=True)
    thread.start()
    try:
        for _ in range(200):
            if server.started:
                break
            time.sleep(0.02)
        assert server.started

        arrivals: list[tuple[float, bytes]] = []
        t0 = time.monotonic()
        with httpx.Client(timeout=10.0) as hc:
            with hc.stream(
                "POST", f"http://127.0.0.1:{port}/v1/chat/completions",
                headers={"X-T5-Token": "placeholder-token-for-tests"},
                json={"model": "m", "stream": True,
                      "messages": [{"role": "user", "content": "hi"}]},
            ) as r:
                assert r.status_code == 200
                for chunk in r.iter_raw():
                    arrivals.append((time.monotonic() - t0, chunk))
        total = time.monotonic() - t0
        joined = b"".join(c for _, c in arrivals)
        assert b"c0" in joined and b"c2" in joined and b"[DONE]" in joined
        # 上游每块间隔 0.2s：若网关缓冲，所有块会在 ~0.6s 同时到达
        assert len(arrivals) >= 3
        spread = arrivals[-1][0] - arrivals[0][0]
        assert spread > 0.15, f"块到达过集中：{arrivals}"
        assert arrivals[0][0] < total - 0.1
    finally:
        server.should_exit = True
        thread.join(timeout=5)


def test_chat_timeout_returns_504_and_counts_failed(make_client, upstream, tmp_path):
    c = make_client(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=UPSTREAM_KEY,
        UPSTREAM_TIMEOUT="0.3",
        UPSTREAM_CONNECT_TIMEOUT="0.2",
    ))
    t0 = time.monotonic()
    r = c.post("/v1/chat/completions", json={
        "model": "m", "messages": [{"role": "user", "content": "slow"}],
    })
    assert r.status_code == 504
    assert "error" in r.json()
    assert time.monotonic() - t0 < 1.0
    usage = json.loads((tmp_path / "usage.json").read_text(encoding="utf-8"))
    row = next(iter(usage.values()))
    assert row["total"] == 1 and row["failed"] == 1


def test_chat_usage_accounting(make_client, upstream, tmp_path):
    c = make_client(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=UPSTREAM_KEY,
    ))
    ok = c.post("/v1/chat/completions", json={
        "model": "m", "messages": [{"role": "user", "content": "hi"}],
    })
    bad = c.post("/v1/chat/completions", json={
        "model": "err400", "messages": [{"role": "user", "content": "hi"}],
    })
    assert ok.status_code == 200 and bad.status_code == 400
    usage = json.loads((tmp_path / "usage.json").read_text(encoding="utf-8"))
    assert len(usage) == 1
    row = next(iter(usage.values()))
    assert row["total"] == 2
    assert row["failed"] == 1
    assert "messages" not in json.dumps(usage)


def test_chat_logs_never_contain_secret_or_content(make_client, upstream, tmp_path, caplog):
    c = make_client(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=UPSTREAM_KEY,
    ))
    secret_content = "conversation-content-do-not-log"
    with caplog.at_level(logging.INFO):
        r = c.post("/v1/chat/completions", json={
            "model": "m",
            "messages": [{"role": "user", "content": secret_content}],
        })
    assert r.status_code == 200
    text = caplog.text
    assert UPSTREAM_KEY not in text
    assert "placeholder-token-for-tests" not in text
    assert secret_content not in text


def test_chat_missing_upstream_config_returns_503(make_client, tmp_path):
    c = make_client(env={
        "UPSTREAM_BASE_URL": "",
        "T5_GW_CHAT_USAGE_FILE": str(tmp_path / "usage.json"),
    })
    r = c.post("/v1/chat/completions", json={"model": "m", "messages": []})
    assert r.status_code == 503
    assert "error" in r.json()


def test_chat_invalid_json_returns_400(make_client, upstream, tmp_path):
    c = make_client(env=_base_env(
        upstream["port"], tmp_path / "usage.json",
        UPSTREAM_API_KEY=UPSTREAM_KEY,
    ))
    r = c.post("/v1/chat/completions", content=b"{bad", headers={"Content-Type": "application/json"})
    assert r.status_code == 400
    assert "error" in r.json()
