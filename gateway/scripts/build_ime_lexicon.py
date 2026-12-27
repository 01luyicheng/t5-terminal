#!/usr/bin/env python3
"""构建输入法词典二进制（data/ime_lexicon.bin）。

为什么用纯 Python 引擎 + 预编译词典：
- 目标机没有 docker、内存小、不能保证能装/编译 librime 绑定；纯 Python 只依赖
  标准库，运行时零外部依赖、无外网访问；
- 构词/切分/候选排序在 scripts 阶段离线算好，服务启动只做 mmap/解压 + 建索引。

语料来源（均在构建期使用，许可证见 gateway/README.md 第三方小节）：
- rime-essay 的 essay.txt：繁体词频（LGPL-3，Debian 包 rime-essay），用 OpenCC
  做 t2s 转简体；
- jieba 的 dict.txt：简体词及词频（MIT）；
- pypinyin：给词注音（MIT）。
运行时不需要 pypinyin / opencc / 上述语料文件。

用法（示例）：
  python scripts/build_ime_lexicon.py \
      --essay /usr/share/rime-data/essay.txt \
      --jieba-dict /path/to/jieba/dict.txt \
      --out data/ime_lexicon.bin
"""
from __future__ import annotations

import argparse
import array
import math
import os
import shutil
import struct
import subprocess
import sys
import zlib
from typing import Iterable

from pypinyin import Style, lazy_pinyin, pinyin

MAGIC = b"T5IMELX3\n"
PENALTY_BONUS = 2.0  # 在 log(总词频) 之上再压一点，尽量避免单字硬拆（见 README）
MAX_WORD_LEN = 8
JIANPIN_MAX_WORDS = 120000
JIANPIN_MAX_LEN = 4


def _cjk_only(word: str) -> bool:
    return bool(word) and all("\u4e00" <= ch <= "\u9fff" for ch in word)


def _valid_syllables(syls: Iterable[str]) -> bool:
    out = list(syls)
    return bool(out) and all(s and s.isascii() and s.isalpha() for s in out)


def _norm_syllable(s: str) -> str:
    # pypinyin 对 ü 输出 nv/lv 这类写法；这里只接受 a-z，避免与输入约定不符
    return s.lower().replace("ü", "v")


def load_essay(path: str) -> dict[str, int]:
    """读 rime essay.txt（繁体词频），批量转简体后返回 {简体词: 词频}。"""
    raw: dict[str, int] = {}
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) == 2 and parts[1].isdigit():
                word = parts[0]
                if _cjk_only(word) and 1 <= len(word) <= MAX_WORD_LEN:
                    raw[word] = max(raw.get(word, 0), int(parts[1]))
    if not raw:
        return {}
    opencc = shutil.which("opencc")
    if not opencc:
        raise SystemExit("缺少 opencc 命令（构建期需要，例如 apt install opencc 或 pip install opencc）")
    words = list(raw.keys())
    proc = subprocess.run(
        [opencc, "-c", "t2s"],
        input="\n".join(words) + "\n",
        text=True,
        capture_output=True,
    )
    if proc.returncode != 0:
        raise SystemExit(f"opencc t2s 失败: {proc.stderr[:200]}")
    lines = proc.stdout.splitlines()
    if len(lines) != len(words):
        raise SystemExit(f"opencc 输出行数不符: {len(lines)} != {len(words)}")
    out: dict[str, int] = {}
    for trad, simp in zip(words, lines):
        simp = simp.strip()
        if _cjk_only(simp) and 1 <= len(simp) <= MAX_WORD_LEN:
            out[simp] = max(out.get(simp, 0), raw[trad])
    return out


def load_jieba(path: str) -> dict[str, int]:
    out: dict[str, int] = {}
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            parts = line.split()
            if len(parts) >= 2 and parts[1].isdigit():
                word = parts[0]
                if _cjk_only(word) and 1 <= len(word) <= MAX_WORD_LEN:
                    out[word] = max(out.get(word, 0), int(parts[1]))
    return out


def build_words(essay: dict[str, int], jieba: dict[str, int]) -> dict[str, int]:
    words: dict[str, int] = {}
    for src in (essay, jieba):
        for w, f in src.items():
            if f > 0:
                words[w] = max(words.get(w, 0), f)
    return words


def build_entries(words: dict[str, int]):
    """返回 (word_list, word_freq, py_entries, char_entries, jp_entries, penalty)。

    词 id 按词的 UTF-8 字节序排序（也就是 Unicode 码点序），运行时可以二分查找
    “词 -> id”，ctx 上下文加分需要用到，且不额外占内存。
    """
    word_list = sorted(words.keys())
    word_id = {w: i for i, w in enumerate(word_list)}
    word_freq = array.array("I", (words[w] for w in word_list))

    py_entries: list[tuple[str, int, int]] = []
    char_entries: list[tuple[str, int, int]] = []
    jp_entries: list[tuple[str, int, int]] = []
    total = 0

    # 先把高频词挑出来进简拼索引，控制内存
    ranked = sorted(words.items(), key=lambda kv: kv[1], reverse=True)
    jp_allowed = {w for w, _ in ranked[:JIANPIN_MAX_WORDS]}

    for w in word_list:
        wid = word_id[w]
        f = words[w]
        total += f
        if len(w) == 1:
            prim_list = pinyin(w, heteronym=False, errors="ignore", style=Style.NORMAL)
            prim = _norm_syllable(prim_list[0][0]) if prim_list and prim_list[0] else ""
            if prim and _valid_syllables([prim]):
                py_entries.append((prim, wid, f))
                char_entries.append((prim, wid, f))
            all_readings = pinyin(w, heteronym=True, errors="ignore", style=Style.NORMAL)
            seen = {prim} if prim else set()
            for r in (all_readings[0] if all_readings else []):
                r = _norm_syllable(r)
                if not _valid_syllables([r]) or r in seen:
                    continue
                seen.add(r)
                # 多音字次要读音降权，避免“最(cuo)”“前(jian)”这类生僻读音抢首位
                wf = max(1, f // 100)
                py_entries.append((r, wid, wf))
                char_entries.append((r, wid, wf))
        else:
            syls = lazy_pinyin(w, errors="ignore")
            if not _valid_syllables(syls):
                continue
            syls = [_norm_syllable(s) for s in syls]
            key = "".join(syls)
            if key:
                py_entries.append((key, wid, f))
            if (
                w in jp_allowed
                and 2 <= len(w) <= JIANPIN_MAX_LEN
                and len(syls) == len(w)
            ):
                initials = "".join(s[0] for s in syls)
                jp_entries.append((initials, wid, f))

    total = max(1, total)
    penalty = math.log(total) + PENALTY_BONUS
    return word_list, word_freq, py_entries, char_entries, jp_entries, penalty


def _pack_index(entries: list[tuple[str, int, int]]):
    """把 (key, wid, weight) 排成按 key 分组、组内按权重降序的紧凑结构。"""
    entries = [e for e in entries if e[0]]
    entries.sort(key=lambda e: (e[0].encode("utf-8"), -e[2], e[1]))
    keys: list[str] = []
    offsets = array.array("I", [0])
    ids = array.array("I")
    weights = array.array("I")
    last_key = None
    for key, wid, weight in entries:
        if key != last_key:
            if last_key is not None:
                offsets.append(len(ids))
            keys.append(key)
            last_key = key
        ids.append(wid)
        weights.append(weight)
    offsets.append(len(ids))

    key_blob = "".join(keys).encode("utf-8")
    key_off = array.array("I", [0])
    for k in keys:
        key_off.append(key_off[-1] + len(k.encode("utf-8")))
    return key_blob, key_off, offsets, ids, weights


def _u32_bytes(arr: array.array) -> bytes:
    if sys.byteorder != "little":
        arr = array.array(arr.typecode, arr)
        arr.byteswap()
    return arr.tobytes()


def _pack_words(words: list[str], freqs: array.array):
    blob = "".join(words).encode("utf-8")
    off = array.array("I", [0])
    for w in words:
        off.append(off[-1] + len(w.encode("utf-8")))
    return blob, _u32_bytes(off), _u32_bytes(freqs)


def _pack_sec_index(blob: bytes, key_off: array.array, offsets: array.array,
                    ids: array.array, weights: array.array) -> bytes:
    ko = _u32_bytes(key_off)
    eo = _u32_bytes(offsets)
    ib = _u32_bytes(ids)
    wb = _u32_bytes(weights)
    return b"".join([
        struct.pack("<I", len(blob)), blob,
        struct.pack("<I", len(ko) // 4), ko,
        struct.pack("<I", len(eo) // 4), eo,
        struct.pack("<I", len(ib) // 4), ib,
        struct.pack("<I", len(wb) // 4), wb,
    ])


def build(essay_path: str, jieba_path: str, out_path: str) -> None:
    print("读取词频数据…", flush=True)
    essay = load_essay(essay_path)
    jieba = load_jieba(jieba_path)
    words = build_words(essay, jieba)
    print(f"essay={len(essay)} jieba={len(jieba)} 合并后={len(words)}", flush=True)
    print("注音并建索引…", flush=True)
    word_list, word_freq, py_entries, char_entries, jp_entries, penalty = build_entries(words)
    print(f"pinyin条目={len(py_entries)} 单字条目={len(char_entries)} 简拼条目={len(jp_entries)}",
          flush=True)

    wblob, woff, wfreq = _pack_words(word_list, word_freq)
    py = _pack_sec_index(*_pack_index(py_entries))
    ch = _pack_sec_index(*_pack_index(char_entries))
    jp = _pack_sec_index(*_pack_index(jp_entries))

    header = struct.pack(
        "<dIIII",
        penalty,
        len(word_list),
        len(wblob),
        len(woff),
        len(wfreq),
    )
    body = b"".join([
        header, wblob, woff, wfreq,
        py, ch, jp,
    ])
    payload = zlib.compress(body, 9)
    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    tmp = out_path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(MAGIC)
        f.write(struct.pack("<I", len(payload)))
        f.write(payload)
    os.replace(tmp, out_path)
    print(f"写入 {out_path}: {os.path.getsize(out_path) / 1024 / 1024:.2f} MB", flush=True)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--essay", required=True, help="rime essay.txt 路径")
    ap.add_argument("--jieba-dict", required=True, help="jieba dict.txt 路径")
    ap.add_argument("--out", default="data/ime_lexicon.bin")
    args = ap.parse_args()
    build(args.essay, args.jieba_dict, args.out)


if __name__ == "__main__":
    main()
