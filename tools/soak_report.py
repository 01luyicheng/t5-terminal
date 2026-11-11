#!/usr/bin/env python3
"""浸泡日志解析：SOAK 行 -> 每小时数值表 + CSV + 堆趋势判定。

用法:
    python3 tools/soak_report.py logs/soak_xxx.log [--csv logs/soak_xxx.csv]

日志里的两种行:
    SOAK t=<秒> tag=5m heap=... largest=... ...
    SOAK h=<小时> heap=... largest=... min_stack=... wifi_reconn=...
"""

import argparse
import re
import sys
from pathlib import Path

KEY_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=(-?\d+)")
SOAK_RE = re.compile(r"SOAK (.*)$")


def parse(path):
    hourly = []
    samples = []
    with open(path, "r", errors="replace") as f:
        for line in f:
            m = SOAK_RE.search(line)
            if not m:
                continue
            kv = {k: int(v) for k, v in KEY_RE.findall(m.group(1))}
            if "h" in kv:
                hourly.append(kv)
            elif "t" in kv:
                samples.append(kv)
    return hourly, samples


def slope(points):
    """最小二乘斜率（bytes/hour）。"""
    n = len(points)
    if n < 2:
        return 0.0
    sx = sum(p[0] for p in points)
    sy = sum(p[1] for p in points)
    sxx = sum(p[0] * p[0] for p in points)
    sxy = sum(p[0] * p[1] for p in points)
    den = n * sxx - sx * sx
    if den == 0:
        return 0.0
    return (n * sxy - sx * sy) / den


def fmt_kb(v):
    return f"{v / 1024:.1f}K" if isinstance(v, int) else "-"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--csv")
    args = ap.parse_args()

    hourly, samples = parse(args.log)
    if not hourly:
        print(f"没有找到 SOAK h= 行: {args.log}", file=sys.stderr)
        return 1

    print("| 小时 | heap | largest | min_stack(word) | wifi_reconn | heap_min | vnc_ok | vnc_fail |")
    print("|---|---|---|---|---|---|---|---|")
    for r in hourly:
        print(
            "| {h} | {heap} ({kb}) | {largest} ({lkb}) | {ms} | {wr} | {hm} | {ok} | {fail} |".format(
                h=r.get("h", "-"),
                heap=r.get("heap", "-"),
                kb=fmt_kb(r.get("heap")),
                largest=r.get("largest", "-"),
                lkb=fmt_kb(r.get("largest")),
                ms=r.get("min_stack", "-"),
                wr=r.get("wifi_reconn", "-"),
                hm=r.get("heap_min", "-"),
                ok=r.get("vnc_ok", "-"),
                fail=r.get("vnc_fail", "-"),
            )
        )

    pts = [(r.get("h", 0), r.get("heap", 0)) for r in hourly]
    s = slope(pts)
    print()
    print(f"堆线性回归斜率: {s:+.1f} B/小时")
    if s < -50:
        print("判定: 趋势性下跌（<-50 B/h），需要定位分配点")
    else:
        print("判定: 无趋势性下跌（允许锯齿）")

    drops = [
        (pts[i - 1][1] - pts[i][1], pts[i - 1][0], pts[i][0])
        for i in range(1, len(pts))
    ]
    if drops:
        worst = max(drops)
        print(f"相邻小时最大跌幅: {worst[0]} B (h{worst[1]} -> h{worst[2]})")

    if args.csv:
        keys = ["t", "h", "heap", "psram", "min_ever", "largest", "min_stack",
                "stack_vnc", "stack_lvgl", "vnc_ok", "vnc_fail", "wifi_reconn", "wifi_disc"]
        with open(args.csv, "w") as f:
            f.write(",".join(keys) + "\n")
            for r in samples + hourly:
                f.write(",".join(str(r.get(k, "")) for k in keys) + "\n")
        print(f"CSV: {args.csv}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
