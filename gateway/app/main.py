"""FastAPI 应用工厂：路由、中间件、并发信号量、状态装配。设计文档 G0。"""
from __future__ import annotations

import asyncio
import json
import logging
import sys
from contextlib import asynccontextmanager
from typing import Any

from fastapi import FastAPI, Request
from fastapi.responses import JSONResponse, Response

from .chat import ChatProxy
from .config import load_settings
from .engines import build_app_state
from .errors import (
    ASR_BUSY,
    ASR_TIMEOUT,
    BAD_REQUEST,
    IME_TIMEOUT,
    INTERNAL,
    PAYLOAD_TOO_LARGE,
    TTS_TIMEOUT,
    GwError,
    err,
)
from .middleware import BodyTooLarge, GatewayMiddleware

logger = logging.getLogger("t5gw.app")


def create_app(state: dict[str, Any] | None = None) -> FastAPI:
    settings = state["settings"] if state else load_settings()
    logging.basicConfig(
        level=getattr(logging, settings.log_level, logging.INFO),
        format="%(asctime)s %(levelname)s %(name)s %(message)s",
    )

    # token 不再有代码内默认值：未配置直接拒绝启动（打印中文提示）。
    # 放在加载模型/词库之前，避免配置错了还白花几秒加载 piper/IME。
    token = (settings.token or "").strip()
    if not token:
        msg = (
            "拒绝启动：未配置网关访问令牌。请设置环境变量 T5_GW_TOKEN 后重启，"
            "例如：export T5_GW_TOKEN=$(openssl rand -hex 32)"
        )
        logger.error(msg)
        print(msg, file=sys.stderr, flush=True)
        raise RuntimeError(msg)

    st = state or build_app_state(settings)
    infer_sem = asyncio.Semaphore(st["settings"].infer_concurrency)
    chat = ChatProxy(st["settings"])

    @asynccontextmanager
    async def lifespan(app: FastAPI):
        await chat.startup()
        logger.info("网关启动 tts=%s asr=%s ime=%s chat=%s",
                    st["tts"].engine_name, st["asr"].engine.name, "on",
                    "on" if st["settings"].upstream_base_url else "off")
        try:
            yield
        finally:
            await chat.aclose()
            # ASR worker 是独立常驻进程：应用退出时显式停掉，避免留下孤儿进程
            try:
                stop = getattr(st["asr"].engine, "stop", None)
                if callable(stop):
                    stop()
            except Exception:  # noqa: BLE001
                logger.exception("停止 ASR worker 失败")

    app = FastAPI(title="T5 ECS Gateway", version="0.20.0", lifespan=lifespan)
    app.state.settings = st["settings"]
    app.state.tts = st["tts"]
    app.state.asr = st["asr"]
    app.state.ime = st["ime"]
    app.state.chat = chat
    app.state.infer_sem = infer_sem

    app.add_middleware(GatewayMiddleware, settings=st["settings"])

    @app.exception_handler(BodyTooLarge)
    async def _body_too_large(_request: Request, _exc: BodyTooLarge) -> JSONResponse:
        # 中间件读体时累计超限；返回与 Content-Length 预检一致的 413
        return JSONResponse(status_code=413, content={"code": PAYLOAD_TOO_LARGE, "msg": "请求体过大"})

    # ---------- 健康检查（容器探针，免 token）----------
    @app.get("/healthz")
    async def healthz() -> dict:
        return {"ok": True}

    # ---------- G0: 能力探测 ----------
    @app.get("/v1/ping")
    async def ping() -> JSONResponse:
        tts = app.state.tts
        asr = app.state.asr
        data = {
            "ver": "1.0",
            "tts": bool(tts.ready),
            # asr 能力位如实反映 worker 是否 ready（模型缺失/加载失败/正在重启都是 false）
            "asr": bool(asr.ready),
            "ime": bool(app.state.ime.ready),
            "tts_engine": tts.engine_name,
        }
        return JSONResponse({"code": 0, "data": data})

    # ---------- G1: TTS ----------
    @app.post("/v1/tts")
    async def tts(request: Request):
        try:
            body = await _read_json(request)
        except GwError as e:
            return _err(e)
        text = body.get("text", "")
        voice = body.get("voice", "")
        speed = body.get("speed", 1.0)
        if not isinstance(text, str):
            return _err(err(BAD_REQUEST, "参数错误：text 必须是字符串"))
        try:
            speed = float(speed)
        except (TypeError, ValueError):
            speed = 1.0

        async with app.state.infer_sem:  # 并发=1
            try:
                result = await asyncio.wait_for(
                    asyncio.to_thread(app.state.tts.synthesize, text, voice, speed),
                    timeout=app.state.settings.tts_timeout,
                )
            except asyncio.TimeoutError:
                logger.warning("TTS 推理超时（%ss）", app.state.settings.tts_timeout)
                return _err(err(TTS_TIMEOUT, "语音合成超时"))
            except Exception as e:  # noqa: BLE001
                if isinstance(e, GwError):
                    return _err(e)
                logger.exception("TTS 未知错误")
                return _err(err(INTERNAL, "语音合成失败"))

        return Response(
            content=result.wav,
            media_type="audio/wav",
            headers={
                "X-T5-Engine": result.engine,
                "Content-Length": str(len(result.wav)),
            },
        )

    # ---------- G2: ASR ----------
    @app.post("/v1/asr")
    async def asr(request: Request):
        body = await request.body()
        # 并发=1 + 排队上限：名额满了立刻返回“忙”，不进入排队（排队由业务层计数）
        if not app.state.asr.try_enter():
            logger.info("ASR 繁忙：在途请求已达上限（排队 %s）", app.state.settings.asr_queue_max)
            return _err(err(ASR_BUSY, "语音识别繁忙，请稍后重试"))
        try:
            async with app.state.infer_sem:  # 并发=1（与 TTS 共享推理信号量）
                try:
                    result = await asyncio.wait_for(
                        asyncio.to_thread(app.state.asr.recognize, body),
                        timeout=app.state.settings.asr_timeout,
                    )
                except asyncio.TimeoutError:
                    logger.warning("ASR 推理超时（%ss）", app.state.settings.asr_timeout)
                    return _err(err(ASR_TIMEOUT, "语音转写超时"))
                except Exception as e:  # noqa: BLE001
                    if isinstance(e, GwError):
                        return _err(e)
                    logger.exception("ASR 未知错误")
                    return _err(err(INTERNAL, "语音转写失败"))
        finally:
            app.state.asr.leave()

        return JSONResponse({
            "code": 0,
            "data": {
                "text": result.text,
                "dur_ms": result.dur_ms,
                "engine": result.engine,
            },
        })

    # ---------- G3: IME ----------
    @app.post("/v1/ime")
    async def ime(request: Request):
        try:
            body = await _read_json(request)
        except GwError as e:
            return _err(e)
        py = body.get("py", "")
        ctx = body.get("ctx", [])
        if not isinstance(py, str):
            return _err(err(BAD_REQUEST, "参数错误：py 必须是字符串"))
        if ctx is not None and not isinstance(ctx, list):
            return _err(err(BAD_REQUEST, "参数错误：ctx 必须是数组"))
        raw_max = body.get("max", 9)
        try:
            mx = int(raw_max)
        except (TypeError, ValueError):
            mx = 9
        try:
            page = int(body.get("page", 0) or 0)
        except (TypeError, ValueError):
            page = 0
        if page < 0:
            page = 0
        try:
            cands, partials, more = await asyncio.wait_for(
                asyncio.to_thread(app.state.ime.suggest, py, ctx, mx, page),
                timeout=app.state.settings.ime_timeout,
            )
        except asyncio.TimeoutError:
            logger.warning("IME 查询超时（%ss）", app.state.settings.ime_timeout)
            return _err(err(IME_TIMEOUT, "输入法查询超时"))
        except Exception as e:  # noqa: BLE001
            if isinstance(e, GwError):
                return _err(e)
            logger.exception("IME 未知错误")
            return _err(err(INTERNAL, "输入法查询失败"))

        return JSONResponse({
            "code": 0,
            "data": {
                "cands": cands,
                "partial": partials,
                "more": bool(more),
                "id": py,
            },
        })

    # ---------- C: AI 转发（OpenAI 兼容 chat/completions） ----------
    @app.post("/v1/chat/completions")
    async def chat_completions(request: Request):
        raw = await request.body()
        device_auth = request.headers.get("authorization", "")
        return await app.state.chat.forward(raw, device_auth)

    return app


async def _read_json(request: Request) -> dict:
    raw = await request.body()
    if not raw:
        return {}
    try:
        data = json.loads(raw)
    except Exception:  # noqa: BLE001
        raise err(BAD_REQUEST, "请求体不是合法 JSON")
    if not isinstance(data, dict):
        raise err(BAD_REQUEST, "请求体必须是 JSON 对象")
    return data


def _err(e) -> JSONResponse:
    return JSONResponse(status_code=200, content={"code": e.code, "msg": e.msg})
