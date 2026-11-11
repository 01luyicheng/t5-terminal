#!/usr/bin/env bash
# 用真实构建参数对 apps/t5_terminal/src 下的单个 .c 文件做语法检查（不产出目标文件）
# 用法: ./tools/check_app_file.sh src/ssh_client.c
set -e
SDK=/home/luyicheng/Documents/Trae-CN/temp_20261107_07/t5-board/src/TuyaOpen
APP=$SDK/apps/t5_terminal/src
F="$1"
if [ ! -f "$APP/$F" ]; then echo "no such file: $APP/$F"; exit 2; fi

CMD=$(python3 - "$SDK" "$APP/$F" <<'PY'
import json, sys, shlex
sdk, target = sys.argv[1], sys.argv[2]
d = json.load(open(sdk + '/compile_commands.json'))
base = [x for x in d if x['file'].endswith('audio_app.c')][0]['command']
args = shlex.split(base)
out = []
skip = False
for i, a in enumerate(args):
    if skip:
        skip = False
        continue
    if a == '-o':
        skip = True
        continue
    if a == '-c':
        continue
    out.append(a)
out = [a for a in out if not a.endswith('audio_app.c')]
print(' '.join(shlex.quote(a) for a in out))
PY
)
eval "$CMD -fsyntax-only '$APP/$F'" && echo "SYNTAX OK: $F"
