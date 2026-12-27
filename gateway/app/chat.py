"""OpenAI 兼容的 chat/completions 转发（AI 助手出口）。

设计要点：
- 请求/响应与 OpenAI chat/completions 同构：除 model 覆盖与可选 system 注入外，
  其余字段原样转发；上游 4xx/5xx 的状态码与错误体原样透传（设备靠状态码区分
  上下文过长/被拒）；
- stream:true 时用 httpx 流式读取 + StreamingResponse 逐块透传，不缓冲到结束；
- 两种鉴权模式：服务端配了 UPSTREAM_API_KEY 用服务端密钥（可覆盖 model）；
  没配则把设备带来的 Authorization: Bearer … 原样转上游（服务器不经手长期密钥）；
- 日志只记 method/path/status/耗时/模型名，绝不记密钥、对话正文、token；
- 记账按天写入 JSON 文件（只含请求数/失败数，不含正文）。
"""
from __future__ import annotations

import asyncio
import json
import logging
import os
import threading
import time
from datetime import datetime
from typing import Optional

import httpx
from starlette.responses import JSONResponse, Response, StreamingResponse

from .config import Settings

logger = logging.getLogger("t5gw.chat")


class UsageRecorder:
    """按天累计 chat 请求数/失败数，落一个 JSON 文件（原子替换）。"""

    def __init__(self, path: str) -> None:
        self.path = path
        self._lock = threading.Lock()
        self._data: dict[str, dict[str, int]] = {}
        if path and os.path.isfile(path):
            try:
                with open(path, "r", encoding="utf-8") as f:
                    raw = json.load(f)
                if isinstance(raw, dict):
                    for day, v in raw.items():
                        if isinstance(v, dict):
                            total = int(v.get("total", 0))
                            failed = int(v.get("failed", 0))
                            self._data[str(day)] = {"total": total, "failed": failed}
            except Exception:  # noqa: BLE001 - 记账文件损坏不阻塞服务
                self._data = {}

    def _today(self) -> str:
        return datetime.now().strftime("%Y-%m-%d")

    def _save(self) -> None:
        if not self.path:
            return
        d = os.path.dirname(self.path)
        if d:
            os.makedirs(d, exist_ok=True)
        tmp = f"{self.path}.tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(self._data, f, ensure_ascii=False, separators=(",", ":"), sort_keys=True)
        os.replace(tmp, self.path)

    def record_total(self) -> None:
        with self._lock:
            day = self._today()
            row = self._data.setdefault(day, {"total": 0, "failed": 0})
            row["total"] += 1
            self._save()

    def record_failed(self) -> None:
        with self._lock:
            day = self._today()
            row = self._data.setdefault(day, {"total": 0, "failed": 0})
            row["failed"] += 1
            self._save()


def _openai_error(status: int, message: str, err_type: str = "gateway_error") -> JSONResponse:
    return JSONResponse(
        status_code=status,
        content={"error": {"message": message, "type": err_type}},
    )


def _safe_model(model) -> str:
    s = str(model) if model is not None else ""
    s = s.replace("\r", " ").replace("\n", " ")[:64]
    return s or "-"


class ChatProxy:
    def __init__(self, settings: Settings) -> None:
        self.settings = settings
        self.usage = UsageRecorder(settings.chat_usage_file)
        self._client: Optional[httpx.AsyncClient] = None

    # ---------- 生命周期 ----------
    async def startup(self) -> None:
        if self._client is None:
            timeout = httpx.Timeout(
                timeout=self.settings.upstream_timeout,
                connect=self.settings.upstream_connect_timeout,
            )
            self._client = httpx.AsyncClient(
                timeout=timeout,
                limits=httpx.Limits(max_connections=16, max_keepalive_connections=8),
                follow_redirects=False,
            )

    async def aclose(self) -> None:
        if self._client is not None:
            await self._client.aclose()
            self._client = None

    def _url(self) -> str:
        base = self.settings.upstream_base_url.strip().rstrip("/")
        if base.endswith("/chat/completions"):
            return base
        return base + "/chat/completions"

    def _upstream_auth(self, device_auth: str) -> Optional[str]:
        if self.settings.upstream_api_key:
            return "Bearer " + self.settings.upstream_api_key
        if device_auth and device_auth.lower().startswith("bearer "):
            if device_auth[7:].strip():
                return device_auth  # 原样转设备带来的 Authorization
        return None

    def _build_payload(self, raw_body: bytes) -> tuple[Optional[bytes], Optional[JSONResponse], str, bool]:
        """解析请求体并做最小改写；返回 (payload, error_response, model, stream)。"""
        try:
            body = json.loads(raw_body.decode("utf-8")) if raw_body else None
        except Exception:  # noqa: BLE001
            return None, _openai_error(400, "请求体不是合法 JSON", "invalid_request_error"), "-", False
        if not isinstance(body, dict):
            return None, _openai_error(400, "请求体必须是 JSON 对象", "invalid_request_error"), "-", False

        # 服务端 model 覆盖（不改其他字段）
        if self.settings.upstream_model:
            body["model"] = self.settings.upstream_model
        model = _safe_model(body.get("model"))
        stream = body.get("stream") is True

        # 可选服务端系统提示：设备已带 system 时不重复插入
        prompt = self.settings.upstream_system_prompt
        if prompt:
            msgs = body.get("messages")
            if isinstance(msgs, list):
                has_system = any(
                    isinstance(m, dict) and m.get("role") == "system" for m in msgs
                )
                if not has_system:
                    body["messages"] = [{"role": "system", "content": prompt}] + msgs

        try:
            payload = json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        except Exception:  # noqa: BLE001
            return None, _openai_error(400, "请求体无法序列化", "invalid_request_error"), model, stream
        return payload, None, model, stream

    async def forward(self, raw_body: bytes, device_auth: str) -> Response:
        self.usage.record_total()
        if not self.settings.upstream_base_url:
            self.usage.record_failed()
            return _openai_error(503, "AI 转发未配置上游地址（UPSTREAM_BASE_URL）", "gateway_not_configured")

        forward_auth = self._upstream_auth(device_auth)
        if not forward_auth:
            self.usage.record_failed()
            return _openai_error(401, "缺少上游 API Key", "auth_error")

        payload, parse_err, model, stream = self._build_payload(raw_body)
        if parse_err is not None:
            self.usage.record_failed()
            logger.info("chat model=%s status=%s stream=%s", model, parse_err.status_code, stream)
            return parse_err

        if self._client is None:
            await self.startup()
        assert self._client is not None

        url = self._url()
        headers = {
            "Authorization": forward_auth,
            "Content-Type": "application/json",
            "Accept": "text/event-stream" if stream else "application/json",
            "Accept-Encoding": "identity",
        }
        started = time.monotonic()

        # ---------- 非流式 ----------
        if not stream:
            try:
                resp = await self._client.post(url, content=payload, headers=headers)
            except httpx.TimeoutException:
                self.usage.record_failed()
                logger.info("chat model=%s status=504 stream=false ms=%d", model,
                            int((time.monotonic() - started) * 1000))
                return _openai_error(504, "上游 AI 服务超时", "gateway_timeout")
            except httpx.HTTPError:
                self.usage.record_failed()
                logger.info("chat model=%s status=502 stream=false ms=%d", model,
                            int((time.monotonic() - started) * 1000))
                return _openai_error(502, "上游 AI 服务连接失败", "gateway_upstream_error")

            if resp.status_code >= 400:
                self.usage.record_failed()
            ms = int((time.monotonic() - started) * 1000)
            logger.info("chat model=%s status=%s stream=false ms=%d", model, resp.status_code, ms)
            return Response(
                content=resp.content,
                status_code=resp.status_code,
                media_type=resp.headers.get("content-type", "application/json"),
            )

        # ---------- 流式（SSE 逐块透传） ----------
        req = self._client.build_request("POST", url, content=payload, headers=headers)
        try:
            resp = await self._client.send(req, stream=True)
        except httpx.TimeoutException:
            self.usage.record_failed()
            logger.info("chat model=%s status=504 stream=true ms=%d", model,
                        int((time.monotonic() - started) * 1000))
            return _openai_error(504, "上游 AI 服务超时", "gateway_timeout")
        except httpx.HTTPError:
            self.usage.record_failed()
            logger.info("chat model=%s status=502 stream=true ms=%d", model,
                        int((time.monotonic() - started) * 1000))
            return _openai_error(502, "上游 AI 服务连接失败", "gateway_upstream_error")

        if resp.status_code != 200:
            try:
                err_body = await resp.aread()
            except Exception:  # noqa: BLE001
                err_body = b""
            finally:
                await resp.aclose()
            self.usage.record_failed()
            ms = int((time.monotonic() - started) * 1000)
            logger.info("chat model=%s status=%s stream=true ms=%d", model, resp.status_code, ms)
            return Response(
                content=err_body,
                status_code=resp.status_code,
                media_type=resp.headers.get("content-type", "application/json"),
            )

        total_timeout = self.settings.upstream_timeout
        deadline = asyncio.get_running_loop().time() + total_timeout
        media_type = resp.headers.get("content-type", "text/event-stream")

        async def relay():
            failed = False
            try:
                ait = resp.aiter_bytes()
                while True:
                    remaining = deadline - asyncio.get_running_loop().time()
                    if remaining <= 0:
                        raise asyncio.TimeoutError()
                    try:
                        chunk = await asyncio.wait_for(anext(ait), timeout=remaining)
                    except StopAsyncIteration:
                        break
                    if chunk:
                        yield chunk
            except BaseException:
                # 包括总超时、上游中途断开、客户端断开；都计一次失败
                failed = True
                raise
            finally:
                if failed:
                    self.usage.record_failed()
                await resp.aclose()
                ms = int((time.monotonic() - started) * 1000)
                logger.info("chat model=%s status=200 stream=true ms=%d", model, ms)

        return StreamingResponse(
            relay(),
            status_code=200,
            media_type=media_type,
            headers={"Cache-Control": "no-cache"},
        )
