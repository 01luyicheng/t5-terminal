#!/bin/sh
# 云输入法纯逻辑主机测试：退避状态机 + 候选栏排版 + ctx 环形 + UTF-8/音节判定
#
# 用法：src/TuyaOpen/apps/t5_terminal/test/run_ime.sh
# 依赖：cc（-Werror）；不依赖 SDK/LVGL/第三方包
# 说明：只编译 ime_logic.c 一个源文件（它不依赖 SDK），产物落在 /tmp，不进仓库。
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SRC=$(CDPATH= cd -- "$HERE/../src" && pwd)   # t5_terminal/src（ime_logic.c/h 所在）
OUT=${IME_TEST_OUT:-/tmp/t5_ime_test}

rm -rf "$OUT"
mkdir -p "$OUT"

# -Werror：退避/截断/排版这类边界逻辑，告警就当错误看（设备侧同样开 -Wall）
cc -std=gnu99 -O1 -Wall -Wextra -Werror \
    -I "$SRC" \
    "$HERE/ime_test.c" \
    "$SRC/ime_logic.c" \
    -o "$OUT/ime_test"

"$OUT/ime_test"
