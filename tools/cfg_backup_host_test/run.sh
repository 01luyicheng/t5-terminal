#!/bin/sh
# 配置备份文件格式往返测试：在开发机编译 cfg_backup_codec.c，与 Python 独立实现互解
#
# 用法：tools/cfg_backup_host_test/run.sh
# 依赖：cc/make/python3 + cryptography（pip install cryptography）
# 说明：mbedtls 源码复制到 /tmp 再构建，不在仓库里留任何产物。
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)
OUT=${CFG_BACKUP_OUT:-/tmp/t5_cfg_backup_test}
MB_SRC="$ROOT/src/TuyaOpen/src/libtls/mbedtls-3.1.0"

rm -rf "$OUT"
mkdir -p "$OUT"
# 设备侧 mbedtls 的 build_info.h 会 include tuya_tls_config.h；主机测试用 stub
# 把它换成 mbedTLS 默认配置，避免拉进 TuyaOpen 的平台头。
cp -r "$MB_SRC" "$OUT/mbedtls"
make -C "$OUT/mbedtls" -j"${JOBS:-4}" lib \
    CFLAGS="-I$HERE/stub -O2 -Wall" >/dev/null

cc -std=gnu99 -O2 -Wall -Wextra \
    -I "$HERE/stub" \
    -I "$OUT/mbedtls/include" \
    -I "$ROOT/src/TuyaOpen/apps/t5_terminal/src" \
    -I "$ROOT/src/TuyaOpen/src/libcjson/cJSON" \
    "$HERE/host_test.c" \
    "$ROOT/src/TuyaOpen/apps/t5_terminal/src/cfg_backup_codec.c" \
    "$ROOT/src/TuyaOpen/src/libcjson/cJSON/cJSON.c" \
    "$OUT/mbedtls/library/libmbedcrypto.a" \
    -o "$OUT/host_test"

CFG_BACKUP_BIN="$OUT/host_test" CFG_BACKUP_WORK="$OUT/work" \
    python3 "$HERE/interop.py"
