#!/usr/bin/env python3
"""cfg_backup 文件格式互通测试（与设备侧 cfg_backup_codec.c 对跑）

C 侧：/tmp/t5_backup_test/host_test（链接仓库里的 cfg_backup_codec.c）
Python 侧：按 cfg_backup_codec.h 描述的格式独立实现编码/解码
覆盖：C 编码 -> Python 解；Python 编码 -> C 解；错口令/篡改/版本/坏 JSON。
"""
import base64
import hashlib
import hmac
import json
import os
import subprocess
import sys

from cryptography.hazmat.primitives import padding
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

BIN = os.environ.get("CFG_BACKUP_BIN", "/tmp/t5_cfg_backup_test/host_test")
WORK = os.environ.get("CFG_BACKUP_WORK", "/tmp/t5_cfg_backup_test/work")
ITER = 20000


def derive(passwd: str, salt: bytes) -> tuple[bytes, bytes]:
    km = hashlib.pbkdf2_hmac("sha256", passwd.encode(), salt, ITER, 64)
    return km[:32], km[32:]


def aes_cbc_enc(key: bytes, iv: bytes, data: bytes) -> bytes:
    padder = padding.PKCS7(128).padder()
    padded = padder.update(data) + padder.finalize()
    enc = Cipher(algorithms.AES(key), modes.CBC(iv)).encryptor()
    return enc.update(padded) + enc.finalize()


def aes_cbc_dec(key: bytes, iv: bytes, data: bytes) -> bytes:
    dec = Cipher(algorithms.AES(key), modes.CBC(iv)).decryptor()
    padded = dec.update(data) + dec.finalize()
    unpadder = padding.PKCS7(128).unpadder()
    return unpadder.update(padded) + unpadder.finalize()


def py_encode(plain_text: str, passwd: str, created: str, salt: bytes, iv: bytes) -> str:
    key, mac_key = derive(passwd, salt)
    ct = aes_cbc_enc(key, iv, plain_text.encode())
    tag = hmac.new(mac_key, ct, hashlib.sha256).digest()
    items = len(json.loads(plain_text)["items"])
    obj = {
        "format": "t5-config",
        "version": 1,
        "created": created,
        "items": items,
        "kdf": {
            "algo": "pbkdf2-hmac-sha256",
            "iterations": ITER,
            "salt": base64.b64encode(salt).decode(),
        },
        "cipher": {"algo": "aes-256-cbc", "iv": base64.b64encode(iv).decode()},
        "hmac": "sha256",
        "tag": base64.b64encode(tag).decode(),
        "ciphertext": base64.b64encode(ct).decode(),
    }
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":"))


def py_decode(text: str, passwd: str) -> str:
    obj = json.loads(text)
    assert obj["format"] == "t5-config"
    assert obj["version"] == 1
    assert obj["kdf"]["algo"] == "pbkdf2-hmac-sha256"
    assert obj["kdf"]["iterations"] == ITER
    assert obj["cipher"]["algo"] == "aes-256-cbc"
    assert obj["hmac"] == "sha256"
    salt = base64.b64decode(obj["kdf"]["salt"])
    iv = base64.b64decode(obj["cipher"]["iv"])
    ct = base64.b64decode(obj["ciphertext"])
    tag = base64.b64decode(obj["tag"])
    assert len(salt) == 16 and len(iv) == 16 and len(tag) == 32
    key, mac_key = derive(passwd, salt)
    expect = hmac.new(mac_key, ct, hashlib.sha256).digest()
    if not hmac.compare_digest(tag, expect):
        raise ValueError("AUTH")
    return aes_cbc_dec(key, iv, ct).decode()


def run(*args):
    p = subprocess.run([BIN, *args], capture_output=True, text=True, check=False)
    return p.stdout.strip(), p.stderr.strip()


def write(path: str, text: str):
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def main() -> int:
    os.makedirs(WORK, exist_ok=True)
    ok = 0

    # 1) C 编码 -> Python 解码
    cfile = os.path.join(WORK, "c_encoded.json")
    out, err = run("encode", cfile, "PLACEHOLDER-PASS-1", "2026-12-21T08:30:00Z")
    assert out.startswith("OK "), (out, err)
    text = open(cfile, encoding="utf-8").read()
    plain_c = py_decode(text, "PLACEHOLDER-PASS-1")
    expected = ('{"items":[{"key":"wifi_cfg","data":"AAECAwT/"},'
                '{"key":"ssh_key_ec","data":"5Lit5paHAA=="}]}')
    assert plain_c == expected, plain_c
    obj = json.loads(text)
    assert obj["items"] == 2 and obj["created"] == "2026-12-21T08:30:00Z"
    print("[1] C encode -> Python decode: PASS (HMAC/AES/PKCS7/字段全对)")
    ok += 1

    # 2) C meta 只读文件头
    out, _ = run("meta", cfile)
    assert out == "OK t5-config 1 2026-12-21T08:30:00Z 2", out
    print("[2] C meta: PASS (format/version/created/items)")
    ok += 1

    # 3) Python 编码 -> C 解码（不同盐/IV、中文、二进制）
    py_plain = json.dumps(
        {
            "items": [
                {"key": "wifi_cfg", "data": base64.b64encode(b"ssid|pass\x00\x01").decode()},
                {"key": "hostkey_192.0.2.10_ssh-rsa", "data": base64.b64encode(b"\xff\xfe").decode()},
            ]
        },
        ensure_ascii=False,
        separators=(",", ":"),
    )
    pyfile = os.path.join(WORK, "py_encoded.json")
    write(pyfile, py_encode(py_plain, "PLACEHOLDER-PY-PASS", "2030-01-02T03:04:05Z",
                            bytes(range(16)), bytes(range(16, 32))))
    out, _ = run("decode", pyfile, "PLACEHOLDER-PY-PASS")
    assert out == "OK %d\n%s" % (len(py_plain.encode()), py_plain), out
    print("[3] Python encode -> C decode: PASS (独立实现与 C 互解)")
    ok += 1

    # 4) 错口令 -> AUTH(-4)
    out, _ = run("decode", cfile, "WRONG-PLACEHOLDER")
    assert out == "ERR -4", out
    print("[4] wrong passphrase -> ERR -4 (AUTH): PASS")
    ok += 1

    # 5) 篡改密文 -> AUTH(-4)
    bad = json.loads(text)
    ct = bytearray(base64.b64decode(bad["ciphertext"]))
    ct[0] ^= 0x01
    bad["ciphertext"] = base64.b64encode(bytes(ct)).decode()
    badfile = os.path.join(WORK, "bad_ct.json")
    write(badfile, json.dumps(bad, ensure_ascii=False))
    out, _ = run("decode", badfile, "PLACEHOLDER-PASS-1")
    assert out == "ERR -4", out
    print("[5] tampered ciphertext -> ERR -4 (AUTH): PASS")
    ok += 1

    # 6) 版本不认识 -> VERSION(-3)
    bad = json.loads(text)
    bad["version"] = 2
    verfile = os.path.join(WORK, "bad_ver.json")
    write(verfile, json.dumps(bad, ensure_ascii=False))
    out, _ = run("decode", verfile, "PLACEHOLDER-PASS-1")
    assert out == "ERR -3", out
    out, _ = run("meta", verfile)
    assert out == "ERR -3", out
    print("[6] unknown version -> ERR -3 (version, decode+meta): PASS")
    ok += 1

    # 7) 坏 JSON -> BAD_FORMAT(-2)
    badfile = os.path.join(WORK, "bad_json.json")
    write(badfile, "{\"format\":\"t5-config\",")
    out, _ = run("decode", badfile, "PLACEHOLDER-BAD")
    assert out == "ERR -2", out
    print("[7] malformed JSON -> ERR -2 (BAD_FORMAT): PASS")
    ok += 1

    # 8) 截断文件 -> BAD_FORMAT(-2)
    trunc = os.path.join(WORK, "trunc.json")
    write(trunc, text[: len(text) // 2])
    out, _ = run("decode", trunc, "PLACEHOLDER-PASS-1")
    assert out == "ERR -2", out
    print("[8] truncated file -> ERR -2: PASS")
    ok += 1

    # 9) 明文超过 32KB -> NOSPACE(-6)，保证文件不越过 64KB 上限
    out, _ = run("big", "-")
    assert out == "ERR -6", out
    print("[9] oversize plaintext -> ERR -6 (NOSPACE): PASS")
    ok += 1

    print("ALL %d INTEROP CASES PASS" % ok)
    return 0


if __name__ == "__main__":
    sys.exit(main())
