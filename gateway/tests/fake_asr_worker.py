#!/usr/bin/env python3
"""单测用假 ASR worker：实现与 app/engines/asr_worker.py 相同的管道协议。

环境变量：
- T5_GW_FAKE_WORKER_FAIL=1：启动时报 ready ok=false（模拟模型加载失败）
- T5_GW_FAKE_WORKER_SLOW_MS=<n>：每次识别前 sleep n 毫秒（模拟慢推理/卡死）
- T5_GW_FAKE_WORKER_SLOW_ONCE_FILE=<path>：仅当该文件不存在时慢一次并创建它
  （用于"超时→重启后新 worker 恢复正常"的测试；文件跨进程存在）
"""
from __future__ import annotations

import json
import os
import struct
import sys
import time


def main() -> int:
    proto_fd = os.dup(1)
    os.dup2(2, 1)

    def send(payload: dict) -> None:
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        os.write(proto_fd, struct.pack(">I", len(data)) + data)

    if os.environ.get("T5_GW_FAKE_WORKER_FAIL") == "1":
        send({"type": "ready", "ok": False, "error": "模拟加载失败"})
        return 2
    send({"type": "ready", "ok": True, "engine": "paraformer", "punc": False,
          "rss_mb": 1.0, "ms": 1})

    slow_ms = int(os.environ.get("T5_GW_FAKE_WORKER_SLOW_MS", "0") or "0")
    slow_once = os.environ.get("T5_GW_FAKE_WORKER_SLOW_ONCE_FILE", "")
    while True:
        hdr = _read_exact(0, 4)
        if hdr is None:
            return 0
        (size,) = struct.unpack(">I", hdr)
        if _read_exact(0, size) is None:
            return 0
        if slow_ms:
            if slow_once and os.path.exists(slow_once):
                pass  # 已慢过一次：重启后的 worker 走快路径
            else:
                if slow_once:
                    open(slow_once, "w").close()
                time.sleep(slow_ms / 1000.0)
        send({"type": "result", "text": f"fake:{size}", "ms": 1})


def _read_exact(fd: int, n: int) -> bytes | None:
    buf = bytearray()
    while len(buf) < n:
        chunk = os.read(fd, n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return bytes(buf)


if __name__ == "__main__":
    sys.exit(main())
