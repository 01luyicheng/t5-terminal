"""访问中间件（纯 ASGI）：限流（按端点）+ 认证 + 请求体上限 + 访问日志。

安全底线（设计文档 §4）：
- token 用 hmac.compare_digest 常量时间比较，不匹配 401；
- 日志只记 method/path/耗时/状态码/字节数，**绝不打请求正文、对话或 token**；
- 限流按端点配置：/v1/ime 600、/v1/tts 30、/v1/asr 20、/v1/ping 60、
  /v1/chat/completions 60（按客户端 IP 每分钟）；计数字典有上限并定期清理；
- X-Forwarded-For 只有直接对端在 T5_GW_TRUSTED_PROXIES 里时才采信；
- 请求体按端点有大小上限（Content-Length 预检 + 读取时累计），超限 413；
- /v1/chat/completions 鉴权单独处理：透传模式下 Authorization Bearer 是设备
  自带的上游密钥，不能按网关 token 拒绝（详见 README）。
"""
from __future__ import annotations

import hmac
import ipaddress
import json
import logging
import time
from collections import OrderedDict, deque
from typing import Any

from .config import Settings
from .errors import BAD_TOKEN, PAYLOAD_TOO_LARGE, RATE_LIMITED

logger = logging.getLogger("t5gw.access")


class BodyTooLarge(Exception):
    """请求体超过端点大小上限（由路由读取时抛出，FastAPI 异常处理器转 413）。"""


class EndpointRateLimiter:
    """按 (端点, 客户端) 的滑动窗口限流器。

    内部用 OrderedDict 记录最近访问顺序，计数字典超过 max_keys 或每 30 秒清理
    一次过期窗口；超限时先清过期项，仍超限则淘汰最久未访问的键，避免内存无限涨。
    """

    def __init__(self, limits: dict[str, int], default_limit: int,
                 window: float = 60.0, max_keys: int = 4096) -> None:
        self._limits = dict(limits)
        self._default = max(1, int(default_limit))
        self._window = float(window)
        self._max_keys = max(1, int(max_keys))
        # endpoint -> per-minute limit；保留 per_minute 便于旧单测/调试
        self.per_minute = self._default
        self._hits: OrderedDict[tuple[str, str], deque[float]] = OrderedDict()
        self._last_cleanup = 0.0

    def limit_for(self, endpoint: str) -> int:
        return max(1, int(self._limits.get(endpoint, self._default)))

    def _cleanup(self, now: float) -> None:
        cutoff = now - self._window
        if now - self._last_cleanup >= 30.0 or len(self._hits) > self._max_keys:
            for key in list(self._hits.keys()):
                dq = self._hits[key]
                while dq and dq[0] < cutoff:
                    dq.popleft()
                if not dq:
                    del self._hits[key]
            self._last_cleanup = now
        while len(self._hits) > self._max_keys:
            self._hits.popitem(last=False)

    def allow(self, endpoint: str, client: str, now: float | None = None) -> bool:
        now = time.monotonic() if now is None else now
        self._cleanup(now)
        key = (endpoint, client)
        dq = self._hits.get(key)
        if dq is None:
            dq = deque()
            self._hits[key] = dq
        else:
            self._hits.move_to_end(key)
        cutoff = now - self._window
        while dq and dq[0] < cutoff:
            dq.popleft()
        if len(dq) >= self.limit_for(endpoint):
            return False
        dq.append(now)
        # 新增键后仍超上限：淘汰最久未访问的键（当前键在队尾不会被淘汰）
        while len(self._hits) > self._max_keys:
            self._hits.popitem(last=False)
        return True

    def set_limit(self, endpoint: str, per_minute: int) -> None:
        """测试/运维调试用：运行时调整某端点阈值。"""
        self._limits[endpoint] = max(1, int(per_minute))


class GatewayMiddleware:
    """纯 ASGI 中间件。

    为什么不用 BaseHTTPMiddleware：SSE 转发必须逐块透传，BaseHTTPMiddleware 会
    包一层 anyio 内存流，容易把响应块缓冲/延迟；纯 ASGI 的 send 包装只观察
    状态码并原样转发，不改变流式时序。
    """

    def __init__(self, app, settings: Settings) -> None:
        self.app = app
        self.settings = settings
        self._token = settings.token.encode("utf-8")
        limits = {
            "/v1/ime": settings.rate_limit_ime,
            "/v1/tts": settings.rate_limit_tts,
            "/v1/asr": settings.rate_limit_asr,
            "/v1/ping": settings.rate_limit_ping,
            "/v1/chat/completions": settings.rate_limit_chat,
        }
        self.limiter = EndpointRateLimiter(
            limits,
            settings.rate_limit_default,
            max_keys=settings.rate_max_keys,
        )
        self._body_limits = {
            "/v1/ime": settings.max_body_ime,
            "/v1/tts": settings.max_body_tts,
            "/v1/asr": settings.max_body_asr,
            "/v1/chat/completions": settings.max_body_chat,
            "/v1/ping": settings.max_body_ping,
        }
        self._trusted_nets: list[ipaddress._BaseNetwork] = []
        for raw in settings.trusted_proxies:
            try:
                self._trusted_nets.append(ipaddress.ip_network(raw, strict=False))
            except ValueError:
                logger.warning("忽略无效的可信代理配置: %r", raw)

    # ---------- 客户端地址 ----------
    def _peer_ip(self, scope: dict[str, Any]) -> str:
        client = scope.get("client")
        if client and client[0]:
            return str(client[0])
        return "unknown"

    def _is_trusted(self, peer: str) -> bool:
        if not self._trusted_nets:
            return False
        try:
            addr = ipaddress.ip_address(peer)
        except ValueError:
            return False
        return any(addr in net for net in self._trusted_nets)

    def _client_ip(self, scope: dict[str, Any]) -> str:
        peer = self._peer_ip(scope)
        if not self._is_trusted(peer):
            return peer
        xff = _header(scope, b"x-forwarded-for")
        if xff:
            first = xff.split(",")[0].strip()
            try:
                return str(ipaddress.ip_address(first))
            except ValueError:
                return peer
        return peer

    # ---------- 认证 ----------
    @staticmethod
    def _bearer(scope: dict[str, Any]) -> str:
        auth = _header(scope, b"authorization")
        if auth[:7].lower() == "bearer ":
            return auth[7:].strip()
        return ""

    def _token_ok(self, candidate: str) -> bool:
        if not candidate:
            return False
        try:
            return hmac.compare_digest(candidate.encode("utf-8"), self._token)
        except Exception:  # noqa: BLE001
            return False

    def _authorized(self, path: str, scope: dict[str, Any]) -> bool:
        x_t5 = _header(scope, b"x-t5-token")
        bearer = self._bearer(scope)
        if self._token_ok(x_t5) or self._token_ok(bearer):
            return True
        # chat 透传模式：服务端没配 UPSTREAM_API_KEY 时，Authorization Bearer
        # 是设备自带的上游密钥，不能当网关 token 校验失败；交给上游验 key。
        if path == "/v1/chat/completions" and not self.settings.upstream_api_key:
            return bool(bearer)
        return False

    # ---------- 请求体上限 ----------
    def _body_limit(self, path: str) -> int:
        return int(self._body_limits.get(path, self.settings.max_body_default))

    # ---------- ASGI 入口 ----------
    async def __call__(self, scope, receive, send) -> None:
        if scope["type"] != "http":
            await self.app(scope, receive, send)
            return

        started = time.monotonic()
        path = scope.get("path", "")
        method = scope.get("method", "")
        client_ip = self._client_ip(scope)

        # 健康检查探针放行，不计 token/限流/请求体
        if path == "/healthz":
            await self.app(scope, receive, send)
            return

        if not self.limiter.allow(_endpoint_key(path), client_ip):
            logger.info("rate_limited ip=%s path=%s", client_ip, path)
            await _send_json(send, 429, {"code": RATE_LIMITED, "msg": "请求过于频繁，请稍后再试"})
            return

        if not self._authorized(path, scope):
            logger.info("bad_token ip=%s path=%s", client_ip, path)
            await _send_json(send, 401, {"code": BAD_TOKEN, "msg": "访问令牌无效"})
            return

        limit = self._body_limit(path)
        cl = _header(scope, b"content-length")
        if cl:
            try:
                if int(cl) > limit:
                    await _send_json(
                        send, 413,
                        {"code": PAYLOAD_TOO_LARGE, "msg": "请求体过大"},
                    )
                    return
            except ValueError:
                pass

        received = 0

        async def limited_receive():
            nonlocal received
            message = await receive()
            if message["type"] == "http.request":
                received += len(message.get("body", b"") or b"")
                if received > limit:
                    raise BodyTooLarge()
            return message

        info = {"status": 0, "bytes": "-"}

        async def send_wrapper(message):
            if message["type"] == "http.response.start":
                info["status"] = message.get("status", 0)
                for k, v in message.get("headers", []):
                    if k.lower() == b"content-length":
                        info["bytes"] = v.decode("latin-1", "ignore")
            await send(message)

        try:
            await self.app(scope, limited_receive, send_wrapper)
        except BodyTooLarge:
            if not info["status"]:
                await _send_json(send, 413, {"code": PAYLOAD_TOO_LARGE, "msg": "请求体过大"})
            return
        except Exception:  # noqa: BLE001 - 兜底，返回人话错误
            logger.exception("internal_error path=%s", path)
            if not info["status"]:
                await _send_json(send, 500, {"code": 500, "msg": "服务内部错误"})
            return

        elapsed_ms = int((time.monotonic() - started) * 1000)
        logger.info(
            "done ip=%s method=%s path=%s status=%s ms=%s bytes=%s",
            client_ip, method, path, info["status"], elapsed_ms, info["bytes"],
        )


def _endpoint_key(path: str) -> str:
    if path in ("/v1/ime", "/v1/tts", "/v1/asr", "/v1/ping", "/v1/chat/completions"):
        return path
    return "__other__"


def _header(scope: dict[str, Any], name: bytes) -> str:
    for k, v in scope.get("headers", []):
        if k.lower() == name:
            return v.decode("latin-1", "ignore")
    return ""


async def _send_json(send, status: int, payload: dict) -> None:
    body = json.dumps(payload, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    await send({
        "type": "http.response.start",
        "status": status,
        "headers": [
            (b"content-type", b"application/json; charset=utf-8"),
            (b"content-length", str(len(body)).encode("ascii")),
        ],
    })
    await send({"type": "http.response.body", "body": body})
