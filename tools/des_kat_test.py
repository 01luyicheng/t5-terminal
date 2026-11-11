#!/usr/bin/env python3
"""des_ecb.c 宿主机对拍：随机密钥/明文 + VNC 位反转口令场景"""
import ctypes
import os
import random
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "..", "src", "TuyaOpen", "apps", "t5_terminal", "src", "des_ecb.c")
LIB = "/tmp/libdes_ecb.so"

lib = ctypes.CDLL(LIB)
lib.des_ecb_encrypt.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p]
lib.des_ecb_encrypt.restype = None


def c_des(key: bytes, blk: bytes) -> bytes:
    assert len(key) == 8 and len(blk) == 8
    # 用 create_string_buffer 而不是裸 bytes：c_char_p 会把 0x00 当字符串结尾截断
    k = ctypes.create_string_buffer(key, 8)
    b = ctypes.create_string_buffer(blk, 8)
    out = ctypes.create_string_buffer(8)
    lib.des_ecb_encrypt(k, b, out)
    return out.raw[:8]


def py_des(key: bytes, blk: bytes) -> bytes:
    from Crypto.Cipher import DES
    return DES.new(key, DES.MODE_ECB).encrypt(blk)


def bitrev(b: bytes) -> bytes:
    return bytes(int(f"{x:08b}"[::-1], 2) for x in b)


random.seed(20261107)
fail = 0
total = 0

# 1) 随机密钥/明文
for i in range(300):
    key = bytes(random.randrange(256) for _ in range(8))
    blk = bytes(random.randrange(256) for _ in range(8))
    total += 1
    if c_des(key, blk) != py_des(key, blk):
        fail += 1
        print(f"MISMATCH random key={key.hex()} blk={blk.hex()}")

# 2) VNC 场景：口令比特反转后补齐 8 字节作 key
for pw in [b"", b"a", b"t5vnc", b"12345678", b"secret12", b"\xff\x00\xaa\x55"]:
    key = bitrev(pw[:8].ljust(8, b"\x00"))
    for i in range(20):
        blk = bytes(random.randrange(256) for _ in range(8))
        total += 1
        if c_des(key, blk) != py_des(key, blk):
            fail += 1
            print(f"MISMATCH vnc pw={pw!r} blk={blk.hex()}")

# 3) 弱密钥（密钥半区相同/相反）+ 全 0/全 1
for key in [b"\x00" * 8, b"\xff" * 8, b"\x01" * 8, b"\xfe" * 8,
            bytes(range(1, 9)), b"\x0f\x0f\x0f\x0f\xf0\xf0\xf0\xf0"]:
    for i in range(10):
        blk = bytes(random.randrange(256) for _ in range(8))
        total += 1
        if c_des(key, blk) != py_des(key, blk):
            fail += 1
            print(f"MISMATCH weak key={key.hex()} blk={blk.hex()}")

print(f"total={total} fail={fail}")
sys.exit(1 if fail else 0)
