#!/bin/sh
# 网关纯逻辑主机测试：自动 ping 退避 + 错误码文案 + 端点比较 + WAV 头
#
# 用法：src/TuyaOpen/apps/t5_terminal/test/run_gw.sh
# 依赖：cc（-Werror）；不依赖 SDK/LVGL/第三方包
# 说明：只编译 gw_logic.c 一个源文件（它不依赖 SDK），产物落在 /tmp，不进仓库。
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SRC=$(CDPATH= cd -- "$HERE/../src" && pwd)   # t5_terminal/src（gw_logic.c/h 所在）
OUT=${GW_TEST_OUT:-/tmp/t5_gw_test}

rm -rf "$OUT"
mkdir -p "$OUT"

# -Werror：退避/截断这类边界逻辑，告警就当错误看（设备侧同样开 -Wall）
cc -std=gnu99 -O1 -Wall -Wextra -Werror \
    -I "$SRC" \
    "$HERE/gw_test.c" \
    "$SRC/gw_logic.c" \
    -o "$OUT/gw_test"

"$OUT/gw_test"
