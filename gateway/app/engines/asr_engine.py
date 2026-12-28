"""ASR 后端：sherpa-onnx + paraformer-zh-small int8（可选中文标点模型）。

为什么把模型放在独立的常驻子进程（`asr_worker.py`）而不是在本进程里加载：
- onnxruntime 推理会占住 GIL 和 ~300MB 内存，和 uvicorn 事件循环、piper TTS
  挤在一个进程里会让 TTS/IME 接口抖动；独立进程还能被 systemd 单独记账/限内存；
- worker 卡死或崩溃时可以整进程杀掉重启，不牵连 Web 服务（CPython 线程杀不掉）；
- worker 在 stdin 收到 EOF（父进程退出）后自行退出，不留孤儿进程。

父进程侧职责：
- 启动即拉起 worker 并等 ready（模型目录缺失/加载失败时 available=False，
  服务照常启动，`/v1/asr` 返回“语音识别未就绪”业务码）；
- 并发度 1（`_run_lock`），排队上限 `asr_queue_max`（名额满了立刻返回“忙”）；
- 单次调用超时 `asr_timeout`（默认 8s）：超时或 worker 崩溃 → 杀掉并重启 worker，
  本次请求返回超时/失败业务码；
- 后台看门狗每秒检查一次 worker 存活，异常退出则自动重启（带节流，避免模型加载
  失败时反复拉起）。
"""
from __future__ import annotations

import json
import logging
import os
import select
import struct
import subprocess
import sys
import threading
import time
from typing import Protocol

from ..config import Settings
from ..errors import (
    ASR_BUSY,
    ASR_ENGINE_UNAVAILABLE,
    ASR_NOT_READY,
    ASR_RECOG_FAILED,
    ASR_TIMEOUT,
    err,
)

logger = logging.getLogger("t5gw.asr")

# worker 脚本与本文件同目录；用绝对路径，避免 cwd 变化找不到
_WORKER_SCRIPT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "asr_worker.py")
_MAX_FRAME = 4 * 1024 * 1024
_RESTART_THROTTLE = 3.0  # 看门狗重启的最小间隔（秒）
# 引擎内部超时比 asr_timeout 早一点触发：外层 main.py 还有一层 wait_for(asr_timeout)，
# 留出 0.3s 余量让“超时 + 重启 worker”这套逻辑先跑完，返回的仍是超时码而不是
# 外层 wait_for 抛出的超时（后者不会重启 worker）。
_TIMEOUT_MARGIN = 0.3


class _WorkerTimeout(Exception):
    """等待 worker 响应超时。"""


class _WorkerGone(Exception):
    """worker 管道断开（进程崩溃/被关闭）。"""


class AsrEngine(Protocol):
    name: str
    available: bool

    def recognize(self, pcm16k_mono: bytes, sample_rate: int, dur_ms: int) -> str:
        ...


def _read_exact(fd: int, n: int, deadline: float) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise _WorkerTimeout()
        try:
            r, _, _ = select.select([fd], [], [], remaining)
        except (OSError, ValueError) as e:
            raise _WorkerGone() from e
        if not r:
            raise _WorkerTimeout()
        try:
            chunk = os.read(fd, n - len(buf))
        except OSError as e:
            raise _WorkerGone() from e
        if not chunk:  # EOF：worker 已退出
            raise _WorkerGone()
        buf += chunk
    return bytes(buf)


def _read_frame(fd: int, deadline: float) -> dict:
    (size,) = struct.unpack(">I", _read_exact(fd, 4, deadline))
    if size <= 0 or size > _MAX_FRAME:
        raise _WorkerGone()
    return json.loads(_read_exact(fd, size, deadline).decode("utf-8"))


def _write_frame(fd: int, data: bytes, deadline: float) -> None:
    view = memoryview(struct.pack(">I", len(data)) + data)
    while view:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise _WorkerTimeout()
        try:
            _, w, _ = select.select([], [fd], [], remaining)
        except (OSError, ValueError) as e:
            raise _WorkerGone() from e
        if not w:
            raise _WorkerTimeout()
        try:
            n = os.write(fd, view)
        except OSError as e:  # BrokenPipe / EBADF：worker 已死
            raise _WorkerGone() from e
        view = view[n:]


class WorkerAsrEngine:
    """常驻 worker 版 ASR 引擎（sherpa-onnx paraformer + 可选标点）。"""

    name = "paraformer"

    def __init__(self, settings: Settings, worker_script: str | None = None) -> None:
        self.settings = settings
        # 单测可注入假 worker 脚本（tests/test_asr_worker.py）；生产用同目录 asr_worker.py
        self._worker_script = worker_script or _WORKER_SCRIPT
        self._lifecycle = threading.Lock()  # 保护 worker 的启停/重启
        self._run_lock = threading.Lock()  # 并发=1
        # 排队名额：1 个在跑 + asr_queue_max 个等待；多出来的直接返回“忙”
        self._slots = threading.BoundedSemaphore(1 + max(0, settings.asr_queue_max))
        self._proc: subprocess.Popen | None = None
        self._ready = False
        self._fatal = False  # 模型目录缺失/加载失败：不再重试
        self._model_dir = ""
        self._punct_dir = ""
        self._stopping = threading.Event()
        self._watchdog: threading.Thread | None = None
        self._restarting = False
        self._last_spawn = 0.0

    # ---------- 能力位 ----------
    @property
    def available(self) -> bool:
        proc = self._proc
        return bool(self._ready and proc is not None and proc.poll() is None)

    # ---------- 生命周期 ----------
    def start(self) -> bool:
        """启动 worker 并等 ready。模型缺失/加载失败只记日志，不抛异常。"""
        self._model_dir = self._resolve_dir(
            self.settings.asr_model_dir, ("model.int8.onnx", "tokens.txt")
        )
        if not self._model_dir:
            logger.warning(
                "ASR 模型目录缺失或文件不全: %s（需要 model.int8.onnx 与 tokens.txt）；"
                "服务照常启动，/v1/asr 将返回“语音识别未就绪”",
                self.settings.asr_model_dir,
            )
            self._fatal = True
            return False
        self._punct_dir = ""
        if self.settings.asr_punct:
            self._punct_dir = self._resolve_dir(self.settings.asr_punct_dir, ("model.int8.onnx",))
            if not self._punct_dir:
                logger.warning(
                    "ASR 标点模型目录缺失或文件不全: %s（降级为无标点识别；"
                    "要关闭标点可设 T5_GW_ASR_PUNCT=0）",
                    self.settings.asr_punct_dir,
                )
        ok = self._spawn_and_wait()
        if ok:
            self._start_watchdog()
        return ok

    def stop(self) -> None:
        """停掉 worker（应用关闭时调用）；重复调用安全。"""
        self._stopping.set()
        with self._lifecycle:
            self._kill_worker()
        self._ready = False

    def _resolve_dir(self, path: str, required: tuple[str, ...]) -> str:
        if not path or not os.path.isdir(path):
            return ""
        for name in required:
            if not os.path.isfile(os.path.join(path, name)):
                return ""
        return os.path.abspath(path)

    def _spawn_and_wait(self) -> bool:
        self._kill_worker()
        cmd = [
            sys.executable, self._worker_script,
            "--model-dir", self._model_dir,
            "--threads", str(max(1, self.settings.asr_threads)),
        ]
        if self._punct_dir:
            cmd += ["--punc-dir", self._punct_dir, "--punc", "1"]
        env = dict(os.environ)
        env["PYTHONUNBUFFERED"] = "1"
        env["PYTHONDONTWRITEBYTECODE"] = "1"
        t0 = time.monotonic()
        self._last_spawn = t0
        try:
            proc = subprocess.Popen(
                cmd,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                bufsize=0,
                env=env,
                close_fds=True,
            )
        except OSError as e:
            logger.error("启动 ASR worker 失败: %s", e)
            self._fatal = True
            return False
        self._proc = proc
        threading.Thread(
            target=self._drain_stderr, args=(proc,), name="asr-worker-stderr", daemon=True
        ).start()
        try:
            msg = _read_frame(proc.stdout.fileno(), t0 + self.settings.asr_start_timeout)
        except (_WorkerTimeout, _WorkerGone, ValueError, json.JSONDecodeError) as e:
            logger.error("ASR worker 未能在 %ss 内就绪: %s", self.settings.asr_start_timeout, e)
            self._kill_worker()
            return False
        if not msg.get("ok"):
            # 加载模型/预热失败：重试也大概率一样，标记 fatal 避免反复拉起
            logger.error("ASR worker 加载失败: %s", msg.get("error"))
            self._fatal = True
            self._kill_worker()
            return False
        self._ready = True
        logger.info(
            "ASR worker 就绪: engine=%s punc=%s 加载+预热=%sms RSS=%sMB",
            msg.get("engine"), msg.get("punc"), msg.get("ms"), msg.get("rss_mb"),
        )
        return True

    def _kill_worker(self) -> None:
        proc, self._proc = self._proc, None
        self._ready = False
        if proc is None:
            return
        try:
            if proc.stdin is not None:
                proc.stdin.close()  # 先关 stdin：worker 读到 EOF 自行退出
        except OSError:
            pass
        try:
            proc.terminate()
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                pass
        except OSError:
            pass
        for stream in (proc.stdout, proc.stderr):
            try:
                if stream is not None:
                    stream.close()
            except OSError:
                pass

    def _drain_stderr(self, proc: subprocess.Popen) -> None:
        """把 worker 的 stderr 逐行转进网关日志（worker 往 stderr 打自己的日志）。"""
        stream = proc.stderr
        if stream is None:
            return
        try:
            for raw in iter(stream.readline, b""):
                line = raw.decode("utf-8", "replace").rstrip()
                if line:
                    logger.info("%s", line)
        except (OSError, ValueError):
            pass

    def _start_watchdog(self) -> None:
        if self._watchdog is not None and self._watchdog.is_alive():
            return

        def _watch() -> None:
            while not self._stopping.wait(1.0):
                if self._fatal:
                    return
                if self._restarting:
                    continue
                proc = self._proc
                if proc is None or proc.poll() is not None:
                    if time.monotonic() - self._last_spawn < _RESTART_THROTTLE:
                        continue
                    rc = None if proc is None else proc.returncode
                    logger.warning("ASR worker 已退出（rc=%s），正在重启", rc)
                    self._restart()

        self._watchdog = threading.Thread(target=_watch, name="asr-watchdog", daemon=True)
        self._watchdog.start()

    def _restart(self) -> bool:
        """重启 worker；返回是否就绪。调用方已持有 _run_lock 或看门狗线程。"""
        if self._stopping.is_set() or self._fatal:
            return False
        with self._lifecycle:
            if self._stopping.is_set() or self._fatal:
                return False
            return self._spawn_and_wait()

    def _recover(self) -> None:
        """杀掉异常 worker 并在后台重启。

        为什么重启放到后台：超时/崩溃时请求方要立刻拿到错误码，而重新加载模型
        要 1~2 秒，同步等会让响应明显变慢（还会撞上外层的 asr_timeout）。
        """
        with self._lifecycle:
            self._kill_worker()
            if self._stopping.is_set() or self._fatal or self._restarting:
                return
            if time.monotonic() - self._last_spawn < _RESTART_THROTTLE:
                return  # 刚拉起过，交给看门狗按节流节奏重试，避免请求把启动打满
            self._restarting = True

        def _bg() -> None:
            try:
                self._restart()
            finally:
                self._restarting = False

        threading.Thread(target=_bg, name="asr-restart", daemon=True).start()

    # ---------- 识别 ----------
    def recognize(self, pcm16k_mono: bytes, sample_rate: int, dur_ms: int) -> str:
        if self._fatal:
            raise err(ASR_NOT_READY, "语音识别未就绪")
        # 排队上限：拿不到名额立刻返回“忙”，不占用请求超时
        if not self._slots.acquire(blocking=False):
            raise err(ASR_BUSY, "语音识别繁忙，请稍后重试")
        try:
            with self._run_lock:  # 并发=1
                # worker 不在（正在后台重启/已崩溃待看门狗拉起）：立刻返回未就绪，
                # 不在这里同步等重启——重启要 1~2 秒，会撞上外层 asr_timeout 超时。
                if not self.available:
                    raise err(ASR_NOT_READY, "语音识别未就绪")
                proc = self._proc
                if proc is None:
                    raise err(ASR_NOT_READY, "语音识别未就绪")
                deadline = time.monotonic() + max(0.2, self.settings.asr_timeout - _TIMEOUT_MARGIN)
                t0 = time.monotonic()
                try:
                    _write_frame(proc.stdin.fileno(), pcm16k_mono, deadline)
                    msg = _read_frame(proc.stdout.fileno(), deadline)
                except _WorkerTimeout:
                    logger.warning(
                        "ASR worker 推理超时（%ss），终止并在后台重启 worker",
                        self.settings.asr_timeout,
                    )
                    self._recover()
                    raise err(ASR_TIMEOUT, "语音转写超时")
                except _WorkerGone:
                    logger.warning("ASR worker 通信中断（可能已崩溃），在后台重启 worker")
                    self._recover()
                    raise err(ASR_RECOG_FAILED, "语音转写失败")
                if msg.get("type") != "result":
                    logger.warning("ASR worker 识别失败: %s", msg.get("error"))
                    raise err(ASR_RECOG_FAILED, "语音转写失败")
                text = str(msg.get("text", "")).strip()
                logger.info(
                    "ASR 识别完成 dur_ms=%d 耗时=%dms",
                    dur_ms, int((time.monotonic() - t0) * 1000),
                )
                return text
        finally:
            self._slots.release()


class MockAsrEngine:
    """测试用假引擎：把 PCM 字节长度换算成一句占位文字。"""

    name = "mock"

    def __init__(self, settings: Settings | None = None) -> None:
        self.settings = settings
        self.available = True

    def start(self) -> bool:
        return True

    def stop(self) -> None:
        return None

    def recognize(self, pcm16k_mono: bytes, sample_rate: int, dur_ms: int) -> str:
        n = len(pcm16k_mono)
        return f"[mock] {dur_ms}ms/{n}bytes"


class NullAsrEngine:
    name = "none"
    available = False

    def start(self) -> bool:
        return False

    def stop(self) -> None:
        return None

    def recognize(self, pcm16k_mono: bytes, sample_rate: int, dur_ms: int) -> str:
        raise err(ASR_ENGINE_UNAVAILABLE, "语音转写服务暂不可用")


def build_asr_engine(settings: Settings, force_mock: bool = False) -> AsrEngine:
    if force_mock:
        return MockAsrEngine(settings)
    engine = WorkerAsrEngine(settings)
    # 启动即加载并预热 worker（模型缺失时只记日志，不抛异常，服务照常启动）
    try:
        engine.start()
    except Exception:  # noqa: BLE001 - 任何意外都不能让整个网关起不来
        logger.exception("ASR worker 启动异常")
    return engine
