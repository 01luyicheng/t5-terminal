"""FastAPI 应用工厂：路由、中间件、并发信号量、状态装配。设计文档 G0。"""
from __future__ import annotations

import asyncio
import logging
from contextlib import asynccontextmanager
from typing import Any

from fastapi import FastAPI, Request
from fastapi.responses import JSONResponse, Response

from .config import load_settings
from .engines import build_app_state
from .errors import INTERNAL, err
from .middleware import GatewayMiddleware

logger = logging.getLogger("t5gw.app")


def create_app(state: dict[str, Any] | None = None) -> FastAPI:
    settings = state["settings"] if state else load_settings()
    st = state or build_app_state(settings)

    logging.basicConfig(
        level=getattr(logging, st["settings"].log_level, logging.INFO),
        format="%(asctime)s %(levelname)s %(name)s %(message)s",
    )

    infer_sem = asyncio.Semaphore(st["settings"].infer_concurrency)

    @asynccontextmanager
    async def lifespan(app: FastAPI):
        logger.info("网关启动 tts=%s asr=%s ime=%s",
                    st["tts"].engine_name, st["asr"].engine.name, "on")
        yield

    app = FastAPI(title="T5 ECS Gateway", version="0.13.0", lifespan=lifespan)
    app.state.settings = st["settings"]
    app.state.tts = st["tts"]
    app.state.asr = st["asr"]
    app.state.ime = st["ime"]
    app.state.infer_sem = infer_sem

    app.add_middleware(GatewayMiddleware, settings=st["settings"])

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
            "asr": bool(asr.ready),
            "ime": bool(app.state.ime.ready),
            "tts_engine": tts.engine_name,
        }
        return JSONResponse({"code": 0, "data": data})

    # ---------- G1: TTS ----------
    @app.post("/v1/tts")
    async def tts(request: Request):
        body = await _read_json(request)
        text = body.get("text", "")
        voice = body.get("voice", "")
        speed = body.get("speed", 1.0)
        if not isinstance(text, str):
            return _err(err(400, "参数错误：text 必须是字符串"))
        try:
            speed = float(speed)
        except (TypeError, ValueError):
            speed = 1.0

        async with app.state.infer_sem:  # 并发=1
            try:
                result = await asyncio.to_thread(
                    app.state.tts.synthesize, text, voice, speed
                )
            except Exception as e:  # noqa: BLE001
                from .errors import GwError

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
        async with app.state.infer_sem:  # 并发=1
            try:
                result = await asyncio.to_thread(app.state.asr.recognize, body)
            except Exception as e:  # noqa: BLE001
                from .errors import GwError

                if isinstance(e, GwError):
                    return _err(e)
                logger.exception("ASR 未知错误")
                return _err(err(INTERNAL, "语音转写失败"))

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
        body = await _read_json(request)
        py = body.get("py", "")
        ctx = body.get("ctx", [])
        mx = body.get("max", 9)
        if ctx is not None and not isinstance(ctx, list):
            return _err(err(400, "参数错误：ctx 必须是数组"))
        try:
            mx = int(mx)
        except (TypeError, ValueError):
            mx = 9
        try:
            cands, partials, echo = await asyncio.to_thread(
                app.state.ime.suggest, py, ctx, mx
            )
        except Exception as e:  # noqa: BLE001
            from .errors import GwError

            if isinstance(e, GwError):
                return _err(e)
            logger.exception("IME 未知错误")
            return _err(err(INTERNAL, "输入法查询失败"))

        return JSONResponse({
            "code": 0,
            "data": {
                "cands": cands,
                "partial": partials,
                "id": py if isinstance(py, str) else "",
            },
        })

    return app


async def _read_json(request: Request) -> dict:
    raw = await request.body()
    if not raw:
        return {}
    try:
        import json

        return json.loads(raw)
    except Exception:  # noqa: BLE001
        return {}


def _err(e) -> JSONResponse:
    return JSONResponse(status_code=200, content={"code": e.code, "msg": e.msg})
