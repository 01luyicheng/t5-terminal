#!/bin/sh
# llm_ctx 纯逻辑主机测试：历史裁剪 + 请求体拼接，一条命令跑完
#
# 用法：src/TuyaOpen/apps/t5_terminal/test/run.sh
# 依赖：cc + python3（python 只做 json.loads 复核，无第三方包）
# 说明：只编译 llm_ctx.c 一个源文件（它不依赖 SDK），产物落在 /tmp，不进仓库。
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SRC=$(CDPATH= cd -- "$HERE/../src" && pwd)   # t5_terminal/src（llm_ctx.c/h 所在）
OUT=${LLM_CTX_TEST_OUT:-/tmp/t5_llm_ctx_test}

rm -rf "$OUT"
mkdir -p "$OUT"

# -Werror：裁剪/拼接这类边界逻辑，告警就当错误看（设备侧同样开 -Wall）
cc -std=gnu99 -O1 -Wall -Wextra -Werror \
    -I "$SRC" \
    "$HERE/host_test.c" \
    "$SRC/llm_ctx.c" \
    -o "$OUT/host_test"

"$OUT/host_test" | tee "$OUT/out.txt"

# JSON 复核：把 "JSON <name> <body>" 行逐条交给 json.loads，确认不是坏 JSON
/usr/bin/python3 - "$OUT/out.txt" <<'PY'
import json
import sys

bad = 0
n = 0
with open(sys.argv[1], encoding="utf-8") as f:
    for line in f:
        if not line.startswith("JSON "):
            continue
        _, name, body = line.rstrip("\n").split(" ", 2)
        n += 1
        try:
            obj = json.loads(body)
        except Exception as e:  # noqa: BLE001
            bad += 1
            print(f"  FAIL json[{name}]: {e}")
            continue
        roles = [m["role"] for m in obj["messages"]]
        ok = roles[0] == "system" and roles[1] == "user" and len(roles) >= 2
        print(f"  json[{name}] ok roles={roles} bytes={len(body.encode())}")
        if not ok:
            bad += 1
            print(f"  FAIL json[{name}]: 首条必须 system 且第二条必须 user")
print(f"\njson 复核：{n - bad}/{n} 通过")
sys.exit(1 if bad else 0)
PY

# 云输入法纯逻辑测试（退避/排版/ctx/UTF-8/音节）：与上面的 llm_ctx 测试一条命令串跑
if [ -x "$HERE/run_ime.sh" ]; then
    "$HERE/run_ime.sh"
fi

# 流式录音纯逻辑测试（WAV 头/环形缓冲/写状态模拟/空间限额）：同样一条命令串跑
if [ -x "$HERE/run_audio.sh" ]; then
    "$HERE/run_audio.sh"
fi

# 网关纯逻辑测试（自动 ping 退避/错误码文案/端点比较/WAV 头）
if [ -x "$HERE/run_gw.sh" ]; then
    "$HERE/run_gw.sh"
fi
