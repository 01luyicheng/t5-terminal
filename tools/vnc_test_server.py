#!/usr/bin/env python3
"""
最小 RFB(VNC) 3.3/3.7/3.8 测试服务器 —— 用于 T5 板 P5 VNC 客户端联调。

特性：
  * 安全类型固定为 VNC auth(2，DES)，不再通告 / 接受 None(1)
  * SetPixelFormat 后的 raw(0) 编码；不接受其它编码（客户端只用 raw/copyrect）
  * 增量更新：只发脏矩形（时钟 / 触摸准星 / 按键回显）
  * 指针事件画准星、键盘事件画最后 keysym，便于肉眼确认板子输入已送达

用法：
  python3 vnc_test_server.py --port 5901 --password <强口令>  # 强制 VNC auth（口令必填）
"""
import argparse
import os
import socket
import struct
import sys
import time

from PIL import Image, ImageDraw, ImageFont
from Crypto.Cipher import DES


def log(*a):
    print("[%s]" % time.strftime("%H:%M:%S"), *a, flush=True)


# 口令下限：VNC auth 只用前 8 字节，短于 8 字节等价于弱口令
MIN_PASS_LEN = 8
# 已知弱口令 / 默认口令（不区分大小写，比对小写形式）
WEAK_PASSWORDS = {
    "password", "vnc", "t5vnc", "admin",
    "123456", "12345678", "00000000", "changeme",
}


def validate_password(pw):
    """缺失 / 空串 / 过短 / 弱口令一律拒绝，绝不启动监听。"""
    if not pw:
        log("ERROR: --password is required and must not be empty")
        return False
    if len(pw) < MIN_PASS_LEN:
        log("ERROR: --password too short (%d < %d)" % (len(pw), MIN_PASS_LEN))
        return False
    if pw.lower() in WEAK_PASSWORDS:
        log("ERROR: --password is a known weak/default value")
        return False
    return True


def bitrev8(b):
    r = 0
    for i in range(8):
        if b & (1 << i):
            r |= 1 << (7 - i)
    return r


def vnc_encrypt(challenge, password):
    key = bytes(bitrev8(password[i]) for i in range(8))
    return DES.new(key, DES.MODE_ECB).encrypt(bytes(challenge))


class PF:
    """客户端请求的像素格式"""

    def __init__(self, raw):
        (self.bpp, self.depth, self.bigendian, self.truecolor,
         self.rmax, self.gmax, self.bmax,
         self.rshift, self.gshift, self.bshift) = (
            raw[0], raw[1], raw[2], raw[3],
            struct.unpack(">H", raw[4:6])[0],
            struct.unpack(">H", raw[6:8])[0],
            struct.unpack(">H", raw[8:10])[0],
            raw[10], raw[11], raw[12])

    def __str__(self):
        return ("bpp=%d depth=%d be=%d tc=%d max=%d/%d/%d shift=%d/%d/%d" %
                (self.bpp, self.depth, self.bigendian, self.truecolor,
                 self.rmax, self.gmax, self.bmax, self.rshift, self.gshift, self.bshift))

    def encode(self, rgb_pixels):
        """rgb_pixels: numpy HxWx3 uint8 -> bytes in client format"""
        import numpy as np
        r = rgb_pixels[:, :, 0].astype("uint32")
        g = rgb_pixels[:, :, 1].astype("uint32")
        b = rgb_pixels[:, :, 2].astype("uint32")
        if self.rmax not in (0, 255):
            r = (r * self.rmax + 127) // 255
        if self.gmax not in (0, 255):
            g = (g * self.gmax + 127) // 255
        if self.bmax not in (0, 255):
            b = (b * self.bmax + 127) // 255
        v = (r << self.rshift) | (g << self.gshift) | (b << self.bshift)
        if self.bpp == 32:
            out = np.empty(v.shape + (4,), dtype=np.uint8)
            out[:, :, 0] = v & 0xFF
            out[:, :, 1] = (v >> 8) & 0xFF
            out[:, :, 2] = (v >> 16) & 0xFF
            out[:, :, 3] = 0
            return out.tobytes()
        if self.bpp == 16:
            out = np.empty(v.shape + (2,), dtype="<u2")
            out[:, :, 0] = v.astype("<u2")
            return out.tobytes()
        raise ValueError("unsupported bpp %d" % self.bpp)


def recvn(sock, n):
    buf = b""
    while len(buf) < n:
        d = sock.recv(n - len(buf))
        if not d:
            raise ConnectionError("peer closed")
        buf += d
    return buf


class Screen:
    def __init__(self, w, h, font_path=None):
        self.w, self.h = w, h
        self.img = Image.new("RGB", (w, h), (16, 24, 36))
        self.draw = ImageDraw.Draw(self.img)
        try:
            self.font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", 18)
            self.big = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf", 34)
        except Exception:
            self.font = ImageFont.load_default()
            self.big = self.font
        self.dirty = None
        self._paint_static()

    def mark(self, x0, y0, x1, y1):
        x0 = max(0, min(self.w - 1, int(x0)))
        y0 = max(0, min(self.h - 1, int(y0)))
        x1 = max(0, min(self.w - 1, int(x1)))
        y1 = max(0, min(self.h - 1, int(y1)))
        if x1 < x0 or y1 < y0:
            return
        if self.dirty is None:
            self.dirty = [x0, y0, x1, y1]
        else:
            self.dirty = [min(self.dirty[0], x0), min(self.dirty[1], y0),
                          max(self.dirty[2], x1), max(self.dirty[3], y1)]

    def _paint_static(self):
        d = self.draw
        # 顶部标题
        d.rectangle([0, 0, self.w - 1, 30], fill=(30, 41, 59))
        d.text((6, 6), "T5 VNC TEST", font=self.font, fill=(125, 211, 252))
        # 彩色竖条，验证颜色通道
        bars = [(255, 0, 0), (255, 128, 0), (255, 255, 0), (0, 200, 0),
                (0, 160, 255), (60, 60, 255), (200, 0, 200)]
        y0, y1, bw = 36, 36 + max(24, self.h // 12), self.w // len(bars)
        for i, c in enumerate(bars):
            d.rectangle([i * bw, y0, (i + 1) * bw - 1, y1], fill=c)
        # 网格：每 32 像素一条，检查缩放/坐标
        for x in range(0, self.w, 32):
            d.line([(x, y1 + 1), (x, self.h - 1)], fill=(40, 55, 75))
        for y in range(y1 + 1, self.h, 32):
            d.line([(0, y), (self.w - 1, y)], fill=(40, 55, 75))
        self.mark(0, 0, self.w - 1, self.h - 1)

    def tick(self, t):
        # 顶部右侧时间（每 100 ms 重画，脏区约 96x28）
        d = self.draw
        txt = time.strftime("%H:%M:%S") + ".%d" % (int(t * 10) % 10)
        d.rectangle([self.w - 108, 4, self.w - 4, 28], fill=(30, 41, 59))
        d.text((self.w - 104, 9), txt, font=self.font, fill=(74, 222, 128))
        self.mark(self.w - 108, 4, self.w - 4, 28)

    def pointer(self, x, y, mask):
        d = self.draw
        # 先擦掉上一处回显区
        d.rectangle([6, self.h - 40, 220, self.h - 10], fill=(16, 24, 36))
        d.text((8, self.h - 36), "pt %d,%d m%d" % (x, y, mask), font=self.font, fill=(251, 191, 36))
        self.mark(6, self.h - 40, 220, self.h - 10)
        if mask:
            d.line([(x - 8, y), (x + 8, y)], fill=(255, 255, 255))
            d.line([(x, y - 8), (x, y + 8)], fill=(255, 255, 255))
            d.rectangle([x - 1, y - 1, x + 1, y + 1], fill=(255, 0, 0))
            self.mark(x - 9, y - 9, x + 9, y + 9)

    def key(self, keysym, down):
        d = self.draw
        d.rectangle([6, self.h - 78, 220, self.h - 44], fill=(16, 24, 36))
        d.text((8, self.h - 74), "key 0x%04x %s" % (keysym, "down" if down else "up"),
               font=self.font, fill=(147, 197, 253))
        self.mark(6, self.h - 78, 220, self.h - 44)


def handle(conn, args, screen):
    conn.settimeout(0.4)
    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    peer = conn.getpeername()
    log("client from %s:%d" % peer)

    conn.sendall(b"RFB 003.008\n")
    ver = recvn(conn, 12).decode("ascii", "replace").strip()
    log("client version:", ver)
    try:
        minor = int(ver.split(".")[-1])
    except ValueError:
        minor = 3
    if minor >= 7:
        # 只通告 VncAuth(2)：None(1) 一律不提供
        types = [2]
        conn.sendall(bytes([len(types)] + types))
        log("security types offered: %s" % types)
        sel = recvn(conn, 1)[0]
        log("security chosen:", sel)
        if sel != 2:
            if minor >= 8:
                # 3.8：SecurityResult=1(failed) + 原因串
                conn.sendall(struct.pack(">I", 1))
                conn.sendall(struct.pack(">I", 0) + b"security type not offered")
            log("security REJECT sel=%d (only VncAuth offered)" % sel)
            return
        challenge = os.urandom(16)
        conn.sendall(challenge)
        resp = recvn(conn, 16)
        ok = bytes(resp) == vnc_encrypt(challenge, args.password.encode()[:8].ljust(8, b"\0"))
        if minor >= 8:
            conn.sendall(struct.pack(">I", 0 if ok else 1))
            if not ok:
                conn.sendall(struct.pack(">I", 0) + b"bad password")
                log("auth FAIL")
                return
        elif not ok:
            log("auth FAIL (3.7)")
            return
        log("auth OK (vnc auth / DES)")
    else:
        # 3.3：恒发 VNC auth(2)，直接 u32 安全类型
        conn.sendall(struct.pack(">I", 2))
        log("security type offered: 2 (3.3)")
        challenge = os.urandom(16)
        conn.sendall(challenge)
        resp = recvn(conn, 16)
        if bytes(resp) != vnc_encrypt(challenge, args.password.encode()[:8].ljust(8, b"\0")):
            log("auth FAIL (3.3)")
            return
        log("auth OK (vnc auth / DES, 3.3)")

    shared = recvn(conn, 1)[0]
    log("clientinit shared=%d" % shared)

    pf = PF(b"\x20\x18\x00\x01\x00\xff\x00\xff\x00\xff\x10\x08\x00\x00\x00\x00")
    name = b"T5 VNC Test Server"
    conn.sendall(struct.pack(">HH", screen.w, screen.h) + b"\x20\x18\x00\x01\x00\xff\x00\xff\x00\xff\x10\x08\x00\x00\x00\x00"
                 + struct.pack(">I", len(name)) + name)
    log("serverinit %dx%d default PF sent" % (screen.w, screen.h))

    pending_full = True
    last_tick = 0.0
    nreq = 0
    t_start = time.time()

    def send_update(rects):
        """rects: [(x, y, w, h)] raw 矩形"""
        msg = struct.pack(">BxH", 0, len(rects))
        for (x, y, w, h) in rects:
            crop = screen.img.crop((x, y, x + w, y + h))
            import numpy as np
            arr = np.asarray(crop, dtype="uint8")
            msg += struct.pack(">HHHHi", x, y, w, h, 0) + pf.encode(arr)
        conn.sendall(msg)

    while True:
        try:
            hdr = conn.recv(1)
            if not hdr:
                raise ConnectionError("closed")
            mtype = hdr[0]

            if mtype == 0:  # SetPixelFormat
                body = recvn(conn, 3 + 16)
                pf = PF(body[3:19])
                log("SetPixelFormat:", pf)
            elif mtype == 2:  # SetEncodings
                body = recvn(conn, 3)
                n = struct.unpack(">H", body[1:3])[0]
                encs = struct.unpack(">%di" % n, recvn(conn, 4 * n)) if n else ()
                log("SetEncodings:", encs)
            elif mtype == 3:  # FramebufferUpdateRequest
                body = recvn(conn, 9)
                inc, x, y, w, h = struct.unpack(">BHHHH", body)
                nreq += 1
                if not inc:
                    log("FBU request full %d,%d %dx%d -> send full frame" % (x, y, w, h))
                    send_update([(0, 0, screen.w, screen.h)])
                    pending_full = False
                    screen.dirty = None
                    continue
                now = time.time()
                if now - last_tick >= 0.1:
                    screen.tick(now)
                    last_tick = now
                if screen.dirty is not None:
                    d = screen.dirty
                    send_update([(d[0], d[1], d[2] - d[0] + 1, d[3] - d[1] + 1)])
                    screen.dirty = None
                else:
                    send_update([])
            elif mtype == 4:  # KeyEvent
                body = recvn(conn, 7)
                down, = struct.unpack(">B", body[0:1])
                ks, = struct.unpack(">I", body[3:7])
                log("KeyEvent down=%d keysym=0x%04x (%s)" % (down, ks, chr(ks) if 32 <= ks < 127 else "?"))
                screen.key(ks, down)
            elif mtype == 5:  # PointerEvent
                body = recvn(conn, 5)
                mask, x, y = struct.unpack(">BHH", body)
                log("PointerEvent mask=%d x=%d y=%d" % (mask, x, y))
                screen.pointer(x, y, mask)
            elif mtype == 6:  # ClientCutText
                body = recvn(conn, 7)
                n = struct.unpack(">I", body[3:7])[0]
                recvn(conn, n)
                log("ClientCutText %d bytes" % n)
            else:
                log("unknown client msg %d" % mtype)
                return
        except socket.timeout:
            now = time.time()
            if now - last_tick >= 0.1:
                # 无请求时也刷新时钟，避免客户端看到静止画面以为是卡死
                screen.tick(now)
                last_tick = now
            continue
        except ConnectionError as e:
            log("client disconnected:", e)
            return

    log("session stats: requests=%d uptime=%.1fs" % (nreq, time.time() - t_start))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=5900)
    ap.add_argument("--bind", default="127.0.0.1")
    ap.add_argument("--width", type=int, default=320)
    ap.add_argument("--height", type=int, default=352)
    ap.add_argument("--password", default=None,
                    help="必填：VNC auth 口令（>=8 字节，不得为弱口令）")
    args = ap.parse_args()

    if not validate_password(args.password):
        sys.exit(2)

    screen = Screen(args.width, args.height)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.bind, args.port))
    srv.listen(2)
    log("listening on %s:%d  %dx%d  auth=VncAuth" %
        (args.bind, args.port, args.width, args.height))
    while True:
        conn, _ = srv.accept()
        try:
            handle(conn, args, screen)
        except (ConnectionError, BrokenPipeError, OSError) as e:
            log("session end:", e)
        except Exception as e:  # 单次会话异常不能让服务退出
            log("session error:", type(e).__name__, e)
        finally:
            try:
                conn.close()
            except Exception:
                pass


if __name__ == "__main__":
    sys.exit(main())
