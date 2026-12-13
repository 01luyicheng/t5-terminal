#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
t5remote.py - T5 随身终端"开发机遥控真机"工具（依赖 pyserial + Pillow）

对端固件：apps/t5_terminal/src/t5_remote.c（UART0 CLI，115200 8N1，提示符 "tuya> "）。
串口：/dev/ttyACM0 = CLI/烧录口（UART0）；/dev/ttyACM1 = 日志口（本工具不碰）。
打开时 DTR/RTS 保持 False，避免干扰板子复位。

用法:
  python3 tools/t5remote.py shot <输出.png> [--port /dev/ttyACM0]
  python3 tools/t5remote.py tap <x> <y> [hold_ms]     # 打印板子实测延迟
  python3 tools/t5remote.py swipe <x1> <y1> <x2> <y2> [ms]
  python3 tools/t5remote.py info
  python3 tools/t5remote.py raw "<CLI 命令>"           # 任意 CLI 命令，原样打印
  python3 tools/t5remote.py batch <script.txt>         # 按序执行，串口只开一次
batch 脚本每行一条:
    tap <x> <y> [ms] | swipe <x1> <y1> <x2> <y2> [ms] | shot <file.png>
    wait <ms> | info | raw "<cmd>"
以 '#' 开头为注释。

截图协议（固件 t5_shot 输出，一行一块）:
  T5SHOT v=1 w=.. h=.. bpp=2 total=.. chunks=.. raw_per_chunk=.. crc=ccitt-false
  C<idx> <crc16hex> <base64(RLE)>      # RLE: RGB565 像素流，(count<=255, lo, hi) 三元组
  T5SHOTEND ok=<n>
帧方向/字节序（实测确定，见下）:
  帧缓冲为 LVGL 全帧缓冲池的"正在扫描输出"帧，尺寸 320x480（竖屏，与玻璃一致），
  RGB565 内存序为小端 u16（lo 字节在前），R/G/B 位域 r=(v>>11),g=(v>>5),b=v&0x1F，
  无需旋转。若与实测不符再修正此处（勘误会记录在实测日志）。
"""

import argparse
import base64
import binascii
import re
import sys
import time

import serial
from PIL import Image

DEFAULT_PORT = "/dev/ttyACM0"
BAUD = 115200
PROMPT = "tuya> "
CHUNK_RAW = 2048


class T5Error(Exception):
    pass


def crc16_ccitt(data: bytes) -> int:
    """CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF（与固件 t5_crc16 一致）"""
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


class T5Remote:
    def __init__(self, port=DEFAULT_PORT, baud=BAUD, echo=False):
        self.ser = serial.Serial()
        self.ser.port = port
        self.ser.baudrate = baud
        self.ser.bytesize = serial.EIGHTBITS
        self.ser.parity = serial.PARITY_NONE
        self.ser.stopbits = serial.STOPBITS_ONE
        self.ser.timeout = 0.05
        # 打开前明确拉低 DTR/RTS，避免 ACM0 上的复位脉冲
        self.ser.dtr = False
        self.ser.rts = False
        self.echo = echo
        self.t_open = 0.0

    def open(self):
        t0 = time.time()
        self.ser.open()
        self.ser.reset_input_buffer()
        self.t_open = time.time() - t0

    def close(self):
        try:
            self.ser.close()
        except Exception:
            pass

    # ---- 底层：发一条命令并收齐到提示符 ----
    def cmd(self, line: str, timeout: float = 15.0) -> list:
        self.ser.reset_input_buffer()
        self.ser.write((line + "\r\n").encode("ascii"))
        buf = b""
        t0 = time.time()
        while time.time() - t0 < timeout:
            buf += self.ser.read(4096)
            if PROMPT.encode() in buf:
                break
        else:
            raise T5Error("timeout waiting for prompt after %r" % line)
        text = buf.decode("utf-8", errors="replace")
        lines = text.split("\r\n")
        out = []
        for ln in lines:
            if PROMPT in ln:
                ln = ln.split(PROMPT)[0]
            if ln.strip() == line:      # CLI 回显
                continue
            out.append(ln)
        # 去掉结尾空行
        while out and not out[-1].strip():
            out.pop()
        if self.echo:
            for ln in out:
                print("  | " + ln)
        return out

    # ---- shot ----
    def shot(self, png_path: str) -> dict:
        lines = self.cmd("t5_shot", timeout=120.0)
        header = None
        chunks = {}
        end_ok = None
        for ln in lines:
            if ln.startswith("T5SHOT "):
                header = dict(
                    kv.split("=") for kv in ln.split()[1:] if "=" in kv
                )
            elif ln.startswith("T5SHOTEND "):
                m = re.search(r"ok=(\d+)", ln)
                end_ok = int(m.group(1)) if m else -1
            else:
                m = re.match(r"^C(\d+) ([0-9a-fA-F]{4}) (\S+)$", ln.strip())
                if m:
                    chunks[int(m.group(1))] = (m.group(2), m.group(3))
        if header is None:
            raise T5Error("no T5SHOT header; got %d lines" % len(lines))
        w, h = int(header["w"]), int(header["h"])
        total, n_chunks = int(header["total"]), int(header["chunks"])
        if end_ok != n_chunks or len(chunks) != n_chunks:
            raise T5Error("chunk count mismatch: header=%s end=%s got=%d"
                          % (n_chunks, end_ok, len(chunks)))
        raw = bytearray(total)
        bad = []
        for idx in range(n_chunks):
            crc_hex, b64 = chunks[idx]
            try:
                rle = base64.b64decode(b64, validate=True)
            except binascii.Error as e:
                raise T5Error("chunk %d base64 error: %s" % (idx, e))
            if crc16_ccitt(rle) != int(crc_hex, 16):
                bad.append(idx)
                continue
            off = idx * CHUNK_RAW
            self._rle_decode(rle, raw, off, total)
        if bad:
            raise T5Error("bad chunks (CRC mismatch): %s" % bad)
        # RGB565 -> PNG（小端 u16；r=(v>>11),g=(v>>5),b=v&0x1F）
        px = bytearray(w * h * 3)
        for i in range(0, min(total, w * h * 2), 2):
            v = raw[i] | (raw[i + 1] << 8)
            r = ((v >> 11) & 0x1F) * 255 // 31
            g = ((v >> 5) & 0x3F) * 255 // 63
            b = (v & 0x1F) * 255 // 31
            j = (i // 2) * 3
            px[j] = r
            px[j + 1] = g
            px[j + 2] = b
        img = Image.frombytes("RGB", (w, h), bytes(px))
        img.save(png_path)
        return {"w": w, "h": h, "total": total, "chunks": n_chunks, "path": png_path}

    @staticmethod
    def _rle_decode(rle: bytes, out: bytearray, off: int, total: int):
        p = 0
        i = 0
        while i + 2 < len(rle) + 1 and i + 3 <= len(rle):
            cnt = rle[i]
            lo, hi = rle[i + 1], rle[i + 2]
            i += 3
            if cnt == 0:
                raise T5Error("RLE count=0 at %d" % i)
            if off + p + cnt * 2 > total:
                cnt = (total - off - p) // 2
                if cnt <= 0:
                    break
            for _ in range(cnt):
                out[off + p] = lo
                out[off + p + 1] = hi
                p += 2

    # ---- 触摸 ----
    def tap(self, x: int, y: int, hold_ms: int = 80) -> list:
        return self.cmd("t5_tap %d %d %d" % (x, y, hold_ms))

    def down(self, x: int, y: int) -> list:
        return self.cmd("t5_down %d %d" % (x, y))

    def move(self, x: int, y: int) -> list:
        return self.cmd("t5_move %d %d" % (x, y))

    def up(self) -> list:
        return self.cmd("t5_up")

    def swipe(self, x1, y1, x2, y2, ms=300, steps=10):
        self.down(x1, y1)
        dt = ms / max(steps, 1) / 1000.0
        for s in range(1, steps + 1):
            time.sleep(dt)
            x = x1 + (x2 - x1) * s // steps
            y = y1 + (y2 - y1) * s // steps
            self.move(x, y)
        time.sleep(0.03)
        return self.up()

    def print_latencies(self, lines: list):
        for ln in lines:
            if ln.startswith("TAP_OK") or ln.startswith("TAP_MS"):
                print(ln)
            elif "ERR" in ln or "timeout" in ln.lower():
                print("[!] " + ln)


def main():
    ap = argparse.ArgumentParser(description="T5 board remote control")
    ap.add_argument("--port", default=DEFAULT_PORT)
    ap.add_argument("action")
    ap.add_argument("args", nargs="*")
    ns = ap.parse_args()

    r = T5Remote(port=ns.port)
    r.open()
    try:
        a = ns.action
        if a == "shot":
            png = ns.args[0]
            info = r.shot(png)
            print("SHOT_OK %sx%s total=%s chunks=%s -> %s"
                  % (info["w"], info["h"], info["total"], info["chunks"], info["path"]))
        elif a == "tap":
            x, y = int(ns.args[0]), int(ns.args[1])
            hold = int(ns.args[2]) if len(ns.args) > 2 else 80
            r.print_latencies(r.tap(x, y, hold))
        elif a == "swipe":
            x1, y1, x2, y2 = map(int, ns.args[:4])
            ms = int(ns.args[4]) if len(ns.args) > 4 else 300
            r.print_latencies(r.swipe(x1, y1, x2, y2, ms))
        elif a == "info":
            for ln in r.cmd("t5_info"):
                if ln.strip():
                    print(ln)
        elif a == "raw":
            for ln in r.cmd(ns.args[0]):
                if ln.strip():
                    print(ln)
        elif a == "batch":
            run_batch(r, ns.args[0])
        else:
            ap.error("unknown action: %s" % a)
    finally:
        r.close()


def run_batch(r: T5Remote, path: str):
    with open(path, "r", encoding="utf-8") as f:
        for no, line in enumerate(f, 1):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split()
            act = parts[0]
            print("[batch %02d] %s" % (no, line))
            if act == "tap":
                r.print_latencies(r.tap(int(parts[1]), int(parts[2]),
                                        int(parts[3]) if len(parts) > 3 else 80))
            elif act == "swipe":
                r.print_latencies(r.swipe(*map(int, parts[1:5]),
                                          ms=int(parts[5]) if len(parts) > 5 else 300))
            elif act == "shot":
                info = r.shot(parts[1])
                print("SHOT_OK %sx%s -> %s" % (info["w"], info["h"], info["path"]))
            elif act == "wait":
                time.sleep(int(parts[1]) / 1000.0)
            elif act == "info":
                for ln in r.cmd("t5_info"):
                    if ln.strip():
                        print(ln)
            elif act == "raw":
                for ln in r.cmd(" ".join(parts[1:]).strip('"')):
                    if ln.strip():
                        print(ln)
            else:
                raise T5Error("batch line %d: unknown action %r" % (no, act))


if __name__ == "__main__":
    try:
        main()
    except T5Error as e:
        print("ERROR: %s" % e, file=sys.stderr)
        sys.exit(1)
