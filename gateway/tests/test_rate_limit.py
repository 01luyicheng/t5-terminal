"""限流 429 单测：按端点计数 + 按客户端隔离（HTTP 集成见 test_hardening.py）。"""
from __future__ import annotations

from app.middleware import EndpointRateLimiter


def test_rate_limiter_429():
    lim = EndpointRateLimiter({"/v1/ime": 3}, 3)
    assert lim.allow("/v1/ime", "192.0.2.1", now=0.0)
    assert lim.allow("/v1/ime", "192.0.2.1", now=0.1)
    assert lim.allow("/v1/ime", "192.0.2.1", now=0.2)
    assert not lim.allow("/v1/ime", "192.0.2.1", now=0.3)


def test_rate_limiter_per_ip_isolated():
    lim = EndpointRateLimiter({"/v1/ime": 1}, 1)
    assert lim.allow("/v1/ime", "198.51.100.9", now=0.0)
    assert not lim.allow("/v1/ime", "198.51.100.9", now=0.1)
    assert lim.allow("/v1/ime", "198.51.100.8", now=0.1)  # 不同客户端独立计数


def test_rate_limiter_per_endpoint_isolated():
    lim = EndpointRateLimiter({"/v1/ime": 1, "/v1/tts": 1}, 1)
    assert lim.allow("/v1/ime", "192.0.2.5", now=0.0)
    assert not lim.allow("/v1/ime", "192.0.2.5", now=0.1)
    assert lim.allow("/v1/tts", "192.0.2.5", now=0.1)
