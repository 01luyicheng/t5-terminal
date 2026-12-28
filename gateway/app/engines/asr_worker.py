#!/usr/bin/env python3
"""ASR 常驻子进程：sherpa-onnx + paraformer-zh-small int8（可选中文标点模型）。

为什么单独起进程而不是在 FastAPI 进程里加载：
1. onnxruntime 的推理会吃 GIL/内存，和 uvicorn 事件循环、piper TTS 挤在一起会
   让 TTS/IME 接口抖动；独立进程还能被 systemd 的 MemoryMax 单独约束。
2. worker 卡死/崩溃时可以整进程杀掉再重启，不牵连 Web 服务（CPython 线程杀不掉）。
3. 父进程退出时 stdin 收到 EOF，worker 自己退出，不会留孤儿进程。

进程间协议（父进程 ↔ 本进程，全部走管道，不监听任何网络端口）：
- 父进程 -> worker：stdin（fd 0）上 `4 字节大端长度 + 16k/16bit/mono PCM 原始字节`。
- worker -> 父进程：stdout 的副本 fd 上 `4 字节大端长度 + UTF-8 JSON`，JSON 两种：
  - `{"type":"ready","ok":true,"engine":"paraformer","punc":bool,"rss_mb":N,"ms":N}`
  - `{"type":"result","text":"...","ms":N}` 或 `{"type":"error","error":"..."}`
为什么用管道而不是 127.0.0.1 上的 socket：管道天然只有父子两方可见，不用管端口
占用/口令鉴权/防火墙，也不存在"忘了绑 127.0.0.1 就暴露公网"的风险。

注意：sherpa-onnx 的 C++ 层可能直接往 fd 1 打日志，会把协议帧冲乱。启动时先把
fd 1 复制成协议 fd，再把 fd 1 dup2 到 stderr（父进程会收走并转日志），这样所有
非协议输出都落到 stderr，协议帧永远干净。

日志不含音频内容，只记时长/耗时/内存。
"""
from __future__ import annotations

import argparse
import json
import os
import struct
import sys
import time

# 协议帧长度上限：请求是 16k/16bit 音频，业务层限制 20s≈640KB，这里留到 4MB 防御
MAX_FRAME = 4 * 1024 * 1024


def _log(msg: str) -> None:
    print(f"asr-worker: {msg}", file=sys.stderr, flush=True)


def _rss_mb() -> float:
    try:
        with open("/proc/self/status", encoding="utf-8") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1]) / 1024.0
    except OSError:
        pass
    return -1.0


def _hwm_mb() -> float:
    try:
        with open("/proc/self/status", encoding="utf-8") as f:
            for line in f:
                if line.startswith("VmHWM:"):
                    return int(line.split()[1]) / 1024.0
    except OSError:
        pass
    return -1.0


class _Proto:
    """父子进程之间的定长帧收发（协议 fd 上是裸字节，不经 Python 缓冲）。

    读和写是两个不同的 fd：请求从 stdin（fd 0）读，结果写到 stdout 的副本 fd
    （因为 fd 1 已被重定向到 stderr，见 main()）。
    """

    def __init__(self, in_fd: int, out_fd: int) -> None:
        self._in_fd = in_fd
        self._out_fd = out_fd

    def read_exact(self, n: int) -> bytes | None:
        buf = bytearray()
        while len(buf) < n:
            chunk = os.read(self._in_fd, n - len(buf))
            if not chunk:  # EOF：父进程关了 stdin，准备退出
                return None
            buf += chunk
        return bytes(buf)

    def read_frame(self) -> bytes | None:
        hdr = self.read_exact(4)
        if hdr is None:
            return None
        (size,) = struct.unpack(">I", hdr)
        if size <= 0 or size > MAX_FRAME:
            raise ValueError(f"非法帧长度 {size}")
        return self.read_exact(size)

    def send(self, payload: dict) -> None:
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        view = memoryview(struct.pack(">I", len(data)) + data)
        while view:
            written = os.write(self._out_fd, view)
            view = view[written:]


def _load_recognizer(model_dir: str, threads: int):
    import sherpa_onnx  # 延迟导入：让参数校验/报错先于人话输出

    onnx = os.path.join(model_dir, "model.int8.onnx")
    tokens = os.path.join(model_dir, "tokens.txt")
    return sherpa_onnx.OfflineRecognizer.from_paraformer(
        paraformer=onnx,
        tokens=tokens,
        num_threads=threads,
        sample_rate=16000,
        feature_dim=80,
        decoding_method="greedy_search",
    )


def _load_punct(punc_dir: str, threads: int):
    import sherpa_onnx

    cfg = sherpa_onnx.OfflinePunctuationConfig()
    cfg.model.ct_transformer = os.path.join(punc_dir, "model.int8.onnx")
    cfg.model.num_threads = threads
    return sherpa_onnx.OfflinePunctuation(cfg)


def main() -> int:
    ap = argparse.ArgumentParser(description="T5 网关 ASR 常驻 worker")
    ap.add_argument("--model-dir", required=True, help="paraformer 模型目录（含 model.int8.onnx/tokens.txt）")
    ap.add_argument("--punc-dir", default="", help="标点模型目录；空或 --punc 0 表示不启用")
    ap.add_argument("--punc", type=int, default=0, help="是否启用标点模型（1/0）")
    ap.add_argument("--threads", type=int, default=2, help="onnxruntime 线程数（目标机 2 核，默认 2）")
    args = ap.parse_args()

    # 先把协议 fd 拿出来，再把 fd 1 重定向到 stderr，防止 C++ 层日志污染协议帧
    proto_fd = os.dup(1)
    os.dup2(2, 1)
    proto = _Proto(0, proto_fd)

    import numpy as np

    t0 = time.monotonic()
    try:
        recognizer = _load_recognizer(args.model_dir, args.threads)
    except Exception as e:  # noqa: BLE001
        proto.send({"type": "ready", "ok": False, "error": f"加载识别模型失败: {e}"})
        _log(f"加载识别模型失败: {e}")
        return 2

    punct = None
    if args.punc and args.punc_dir:
        try:
            punct = _load_punct(args.punc_dir, args.threads)
        except Exception as e:  # noqa: BLE001
            # 标点是锦上添花：加载失败降级为不带标点继续服务，而不是整个 ASR 挂掉
            _log(f"标点模型加载失败，降级为无标点: {e}")
            punct = None

    # 预热：跑一次静音解码 + 一次标点，把 onnxruntime 首次分配/算子预热掉，
    # 避免第一个真实请求明显变慢（实测首个请求会慢 200~500ms）。
    try:
        silence = np.zeros(16000, dtype=np.float32)
        stream = recognizer.create_stream()
        stream.accept_waveform(16000, silence)
        recognizer.decode_stream(stream)
        if punct is not None:
            punct.add_punctuation("你好世界")
    except Exception as e:  # noqa: BLE001
        proto.send({"type": "ready", "ok": False, "error": f"预热失败: {e}"})
        _log(f"预热失败: {e}")
        return 3

    load_ms = int((time.monotonic() - t0) * 1000)
    proto.send({
        "type": "ready",
        "ok": True,
        "engine": "paraformer",
        "punc": punct is not None,
        "rss_mb": round(_rss_mb(), 1),
        "ms": load_ms,
    })
    _log(f"就绪：加载+预热 {load_ms}ms，标点={'on' if punct is not None else 'off'}，"
         f"RSS={_rss_mb():.0f}MB，峰值={_hwm_mb():.0f}MB")

    while True:
        frame = proto.read_frame()
        if frame is None:
            _log("父进程已关闭 stdin，退出")
            return 0
        t1 = time.monotonic()
        try:
            if len(frame) < 2 or len(frame) % 2 != 0:
                raise ValueError(f"PCM 长度非法: {len(frame)}")
            samples = np.frombuffer(frame, dtype="<i2").astype(np.float32) / 32768.0
            stream = recognizer.create_stream()
            stream.accept_waveform(16000, samples)
            recognizer.decode_stream(stream)
            text = (stream.result.text or "").strip()
            if punct is not None and text:
                text = punct.add_punctuation(text)
            proto.send({"type": "result", "text": text, "ms": int((time.monotonic() - t1) * 1000)})
        except Exception as e:  # noqa: BLE001
            _log(f"识别失败: {e}")
            proto.send({"type": "error", "error": str(e)[:200]})


if __name__ == "__main__":
    sys.exit(main())
