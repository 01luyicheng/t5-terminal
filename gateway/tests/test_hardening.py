"""A 项加固测试：限流按端点/清理上限、XFF 可信代理、请求体上限。"""
from __future__ import annotations

from app.middleware import EndpointRateLimiter, GatewayMiddleware


# ---------- 限流 ----------
def test_rate_limit_per_endpoint_integration(make_client):
    c = make_client(env={"T5_GW_RATE_LIMIT_PING": "2", "T5_GW_RATE_LIMIT_IME": "50"})
    assert c.get("/v1/ping").status_code == 200
    assert c.get("/v1/ping").status_code == 200
    r = c.get("/v1/ping")
    assert r.status_code == 429
    assert r.json()["code"] == 429
    # 另一端点不共享计数
    r = c.post("/v1/ime", json={"py": "nihao"})
    assert r.status_code == 200
    assert r.json()["code"] == 0


def test_rate_limit_tts_isolated_from_ping(make_client):
    c = make_client(env={"T5_GW_RATE_LIMIT_TTS": "1", "T5_GW_RATE_LIMIT_PING": "5"})
    assert c.post("/v1/tts", json={"text": "你好"}).status_code == 200
    assert c.post("/v1/tts", json={"text": "你好"}).status_code == 429
    assert c.get("/v1/ping").status_code == 200


def test_rate_limiter_expiry_and_cleanup():
    lim = EndpointRateLimiter({"/v1/ime": 1}, 1, max_keys=100)
    assert lim.allow("/v1/ime", "a", now=0.0)
    # 窗口过期后可再次放行
    assert lim.allow("/v1/ime", "a", now=61.0)
    # 过期键被清理（b 在 t=0 的记录应被清掉）
    lim2 = EndpointRateLimiter({"/v1/ime": 5}, 5, max_keys=100)
    assert lim2.allow("/v1/ime", "b", now=0.0)
    assert lim2.allow("/v1/ime", "c", now=61.0)
    assert ("/v1/ime", "b") not in lim2._hits


def test_rate_limiter_dict_capped():
    lim = EndpointRateLimiter({"/v1/ime": 10}, 10, max_keys=16)
    for i in range(200):
        assert lim.allow("/v1/ime", f"ip-{i}", now=1.0)
    assert len(lim._hits) <= 16


def test_rate_limit_endpoint_key_sets_limit():
    lim = EndpointRateLimiter({"/v1/ime": 2}, 1, max_keys=100)
    assert lim.limit_for("/v1/ime") == 2
    assert lim.limit_for("/unknown") == 1


# ---------- XFF 可信代理 ----------
def _scope(peer: str, xff: str | None = None):
    headers = []
    if xff is not None:
        headers.append((b"x-forwarded-for", xff.encode("latin-1")))
    return {"type": "http", "headers": headers, "client": (peer, 12345)}


def test_xff_ignored_by_default(monkeypatch):
    from app.config import load_settings

    monkeypatch.setenv("T5_GW_TRUSTED_PROXIES", "")
    s = load_settings()
    mw = GatewayMiddleware(None, s)
    assert mw._client_ip(_scope("203.0.113.9", "198.51.100.7, 198.51.100.8")) == "203.0.113.9"


def test_xff_trusted_exact_proxy(monkeypatch):
    from app.config import load_settings

    monkeypatch.setenv("T5_GW_TRUSTED_PROXIES", "192.0.2.10")
    s = load_settings()
    mw = GatewayMiddleware(None, s)
    assert mw._client_ip(_scope("192.0.2.10", "198.51.100.7, 198.51.100.8")) == "198.51.100.7"
    # 非可信对端即使带 XFF 也不采信
    assert mw._client_ip(_scope("192.0.2.11", "198.51.100.7")) == "192.0.2.11"


def test_xff_trusted_cidr_and_invalid_fallback(monkeypatch):
    from app.config import load_settings

    monkeypatch.setenv("T5_GW_TRUSTED_PROXIES", "192.0.2.0/24")
    s = load_settings()
    mw = GatewayMiddleware(None, s)
    assert mw._client_ip(_scope("192.0.2.55", "198.51.100.9")) == "198.51.100.9"
    # XFF 非法时回退到对端 IP，不能用垃圾值参与限流
    assert mw._client_ip(_scope("192.0.2.55", "not-an-ip")) == "192.0.2.55"


# ---------- 请求体上限 ----------
def test_body_limit_ime_413(make_client):
    c = make_client(env={"T5_GW_MAX_BODY_IME": "128"})
    r = c.post("/v1/ime", json={"py": "nihao", "pad": "x" * 300})
    assert r.status_code == 413
    assert r.json()["code"] == 413
    assert c.post("/v1/ime", json={"py": "nihao"}).status_code == 200


def test_body_limit_is_per_endpoint(make_client):
    # ime 限制 128B，但 tts 仍用默认 8KB：500B 的 tts 请求应正常到达业务层
    c = make_client(env={"T5_GW_MAX_BODY_IME": "128"})
    r = c.post("/v1/tts", json={"text": "啊" * 201})
    assert r.status_code == 200
    assert r.json().get("code") == 1  # 业务层文本过长，而不是中间件 413


def test_body_limit_chat_413(make_client):
    c = make_client(env={"T5_GW_MAX_BODY_CHAT": "64"})
    r = c.post(
        "/v1/chat/completions",
        json={"model": "m", "messages": [{"role": "user", "content": "x" * 200}]},
    )
    assert r.status_code == 413
    assert r.json()["code"] == 413


def test_content_length_header_precheck(make_client):
    c = make_client(env={"T5_GW_MAX_BODY_IME": "64"})
    # 伪造 Content-Length 大于上限，即使实际 body 很小也先拒绝
    r = c.post(
        "/v1/ime",
        content=b'{"py":"ni"}',
        headers={"Content-Type": "application/json", "Content-Length": "999999"},
    )
    assert r.status_code == 413
