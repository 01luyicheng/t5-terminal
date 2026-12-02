"""限流 429 单测：低阈值 settings + 直接构造 limiter 与业务路径。"""
from __future__ import annotations

from app.config import load_settings
from app.middleware import GatewayMiddleware


def test_rate_limiter_429():
    s = load_settings()
    mw = GatewayMiddleware(app=None, settings=s)
    mw.limiter.per_minute = 3  # 低阈值便于测试
    ip = "1.2.3.4"
    assert mw.limiter.allow(ip)
    assert mw.limiter.allow(ip)
    assert mw.limiter.allow(ip)
    assert not mw.limiter.allow(ip)  # 第 4 次超限


def test_rate_limiter_per_ip_isolated():
    s = load_settings()
    mw = GatewayMiddleware(app=None, settings=s)
    mw.limiter.per_minute = 1
    assert mw.limiter.allow("9.9.9.9")
    assert not mw.limiter.allow("9.9.9.9")
    assert mw.limiter.allow("8.8.8.8")  # 不同 IP 独立计数
