#!/usr/bin/env python3
"""构建 IME 词库 JSON（合并精选种子 + 可选开源词频）。

输出 gateway/data/ime_dict.json：
  { "nihao": [{"w":"你好","f":10000}, ...],
    "ni":    [{"w":"你","f":9000}, ...],
    ... }
键有两种：
  - 整词无空格拼音（"nihao"）：命中整词候选；
  - 单字拼音（"ni"）：命中单字，用于前缀补充。

用法：
  python scripts/build_ime_dict.py                 # 仅种子
  python scripts/build_ime_dict.py --extra path.txt # 追加 "词 词频" 行
"""
from __future__ import annotations

import argparse
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ime_seed import SINGLE, WORDS  # noqa: E402


def _add(bucket: dict, key: str, word: str, freq: int) -> None:
    bucket.setdefault(key, [])
    # 同键去重，保留最高频
    for it in bucket[key]:
        if it["w"] == word:
            it["f"] = max(it["f"], freq)
            return
    bucket[key].append({"w": word, "f": freq})


def build_seed() -> dict:
    bucket: dict = {}
    # 单字：基础频率按列表顺序递减
    base = 5000
    for i, (ch, py) in enumerate(SINGLE):
        _add(bucket, py, ch, base - i)
    # 词组：频率更高，整词键 + 逐字键
    wbase = 10000
    for i, (word, py) in enumerate(WORDS):
        freq = wbase - i * 5
        whole = py.replace(" ", "")
        _add(bucket, whole, word, freq)
        # 逐字也进对应单字键（补充）
        for ch, cpy in zip(word, py.split()):
            _add(bucket, cpy, ch, freq - 1000)
    return bucket


def append_extra(bucket: dict, path: str) -> None:
    """追加 '词 词频' 行（无频率则给 100）。"""
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.rsplit(None, 1)
            if len(parts) == 2 and parts[1].isdigit():
                word, freq = parts[0], int(parts[1])
            else:
                word, freq = line, 100
            whole = "".join(_pinyin_of_word(word))
            _add(bucket, whole, word, freq)


# 极简：extra 若无法自动注音则跳过（种子已覆盖核心场景）
def _pinyin_of_word(word: str):
    return []


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--extra", action="append", default=[],
                    help="额外词频文件（行: 词[ 词频]）")
    ap.add_argument("--out", default="data/ime_dict.json")
    args = ap.parse_args()

    bucket = build_seed()
    for p in args.extra:
        if os.path.isfile(p):
            append_extra(bucket, p)

    # 每个键内按词频降序
    for k in bucket:
        bucket[k].sort(key=lambda x: x["f"], reverse=True)

    os.makedirs(os.path.dirname(args.out) or ".", exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as f:
        json.dump(bucket, f, ensure_ascii=False, separators=(",", ":"))
    total = sum(len(v) for v in bucket.values())
    print(f"写入 {args.out}: {len(bucket)} 键, {total} 条")


if __name__ == "__main__":
    main()
