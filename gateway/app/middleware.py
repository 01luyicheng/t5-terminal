"""请求日志 + 认证 + 限流中间件。

安全底线（设计文档 §4）：
- token 用 hmac.compare_digest 常量时间比较，不匹配 401；
- 日志只记 method/path/耗时/状态码/字节数，**绝不打请求正文或 token**；
- 限流：每 IP 每分钟 N 次（默认 30），内存滑动窗口，超限 429。
"""
from __future__ import annotations

import hmac
import logging
import time
from collections import defaultdict, deque

from starlette.middleware.base import BaseHTTPMiddleware
from starlette.requests import Request
from starlette.responses import JSONResponse, Response

from .config import Settings
from .errors import BAD_TOKEN, RATE_LIMITED, err

logger = logging.getLogger("t5gw.access")


class SlidingWindowRateLimiter:
    """单 IP 滑动窗口限流（内存；单用户场景足够）。"""

    def __init__(self, per_minute: int) -> None:
        self.per_minute = per_minute
        self._hits: dict[str, deque[float]] = defaultdict(deque)

    def allow(self, client_ip: str, now: float | None = None) -> bool:
        now = time.monotonic() if now is None else now
        window_start = now - 60.0
        dq = self._hits[client_ip]
        while dq and dq[0] < window_start:
            dq.popleft()
        if len(dq) >= self.per_minute:
            return False
        dq.append(now)
        return True


class GatewayMiddleware(BaseHTTPMiddleware):
    def __init__(self, app, settings: Settings) -> None:
        super().__init__(app)
        self.settings = settings
        self._token = settings.token.encode("utf-8")
        self.limiter = SlidingWindowRateLimiter(settings.rate_limit_per_min)

    def _client_ip(self, request: Request) -> str:
        # 反代场景可经 X-Forwarded-For 取真实 IP；取首个
        xff = request.headers.get("x-forwarded-for")
        if xff:
            return xff.split(",")[0].strip()
        if request.client:
            return request.client.host
        return "unknown"

    async def dispatch(self, request: Request, call_next):
        started = time.monotonic()
        path = request.url.path
        method = request.method
        client_ip = self._client_ip(request)

        # 健康检查探针（容器 healthcheck）放行，不计 token/限流
        if path == "/healthz":
            return await call_next(request)

        # 1) 限流（先于认证，防刷 token）
        if not self.limiter.allow(client_ip):
            logger.info(
                "rate_limited ip=%s path=%s", client_ip, path
            )
            return self._json_err(err(RATE_LIMITED, "请求过于频繁，请稍后再试"), 429)

        # 2) 认证：常量时间比较
        token = request.headers.get("x-t5-token", "")
        if not token or not hmac.compare_digest(token.encode("utf-8"), self._token):
            logger.info("bad_token ip=%s path=%s", client_ip, path)
            return self._json_err(err(BAD_TOKEN, "访问令牌无效"), 401)

        # 3) 业务
        try:
            response = await call_next(request)
        except Exception:  # noqa: BLE001 - 兜底，返回人话错误
            logger.exception("internal_error path=%s", path)
            return self._json_err(err(500, "服务内部错误"), 500)

        elapsed_ms = int((time.monotonic() - started) * 1000)
        # 响应字节数（body 已生成）；不打正文
        nbytes = response.headers.get("content-length")
        logger.info(
            "done ip=%s method=%s path=%s status=%s ms=%s bytes=%s",
            client_ip, method, path, response.status_code, elapsed_ms, nbytes,
        )
        return response

    @staticmethod
    def _json_err(e, status: int) -> JSONResponse:
        return JSONResponse(
            status_code=status,
            content={"code": e.code, "msg": e.msg},
        )
