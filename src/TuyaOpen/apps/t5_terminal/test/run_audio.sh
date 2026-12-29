#!/bin/sh
# 流式录音纯逻辑主机测试：WAV 头 + 环形缓冲 + 写状态模拟 + 空间限额
#
# 用法：src/TuyaOpen/apps/t5_terminal/test/run_audio.sh
# 依赖：cc（-Werror）；不依赖 SDK/音频驱动/文件系统
# 说明：只编译 audio_rec_stream.c 一个源文件（它不依赖 SDK），产物落 /tmp
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SRC=$(CDPATH= cd -- "$HERE/../src" && pwd)   # t5_terminal/src（audio_rec_stream.c/h 所在）
OUT=${AUDIO_REC_TEST_OUT:-/tmp/t5_audio_rec_test}

rm -rf "$OUT"
mkdir -p "$OUT"

# -Werror：环形缓冲回绕/长度边界这类逻辑，告警就当错误看（设备侧同样开 -Wall）
cc -std=gnu99 -O1 -Wall -Wextra -Werror \
    -I "$SRC" \
    -DAUDIO_REC_TEST_MAX_BYTES=230400000u \
    "$HERE/audio_rec_test.c" \
    "$SRC/audio_rec_stream.c" \
    -o "$OUT/audio_rec_test"

"$OUT/audio_rec_test"
