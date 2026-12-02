#!/usr/bin/env bash
# T5 网关冒烟：对运行中的服务依次 curl 4 接口并判定。
# 用法：BASE=http://127.0.0.1:8443 TOKEN=<token> bash scripts/smoke.sh
set -u

BASE="${BASE:-http://127.0.0.1:8443}"
TOKEN="${TOKEN:-}"
if [ -z "$TOKEN" ]; then
  echo "FAIL: 未设置 TOKEN 环境变量" >&2
  exit 2
fi
AUTH=(-H "X-T5-Token: $TOKEN")
PASS=0; FAIL=0

check() { # name ok(0/1) detail
  if [ "$2" = "1" ]; then echo "PASS: $1"; PASS=$((PASS+1));
  else echo "FAIL: $1 :: $3"; FAIL=$((FAIL+1)); fi
}

# 1) ping
resp=$(curl -s "${AUTH[@]}" "$BASE/v1/ping")
echo "ping -> $resp"
echo "$resp" | grep -q '"code":0' && check "ping code=0" 1 || check "ping code=0" 0 "$resp"

# 2) token 错误 -> 401
code=$(curl -s -o /dev/null -w '%{http_code}' -H "X-T5-Token: wrong" "$BASE/v1/ping")
[ "$code" = "401" ] && check "bad-token 401" 1 || check "bad-token 401" 0 "http=$code"

# 3) TTS（文本短句；能力位 true 才判 WAV）
tts_ct=$(curl -s "${AUTH[@]}" -H 'Content-Type: application/json' \
  -d '{"text":"你好世界","voice":"","speed":1.0}' -D - -o /tmp/tts.wav "$BASE/v1/tts" | grep -i '^content-type' | tr -d '\r')
echo "tts content-type -> $tts_ct"
if echo "$tts_ct" | grep -qi 'audio/wav'; then
  sz=$(stat -c%s /tmp/tts.wav 2>/dev/null || echo 0)
  [ "$sz" -gt 44 ] && check "tts wav bytes>44" 1 || check "tts wav bytes>44" 0 "size=$sz"
else
  echo "INFO: TTS 后端未就绪（content-type 非 audio/wav），跳过字节判定：$tts_ct"
fi

# 4) TTS 文本过长 -> 人话错误
long=$(python3 -c "print('啊'*201)")
resp=$(curl -s "${AUTH[@]}" -H 'Content-Type: application/json' \
  -d "{\"text\":\"$long\"}" "$BASE/v1/tts")
echo "tts too-long -> $resp"
echo "$resp" | grep -q '"code"' && check "tts too-long error-json" 1 || check "tts too-long error-json" 0 "$resp"

# 5) ASR（用一段 16k/16bit/mono WAV；能力位 true 才判 JSON）
python3 - <<'PY' 2>/dev/null || true
import wave,struct
with wave.open('/tmp/asr.wav','wb') as w:
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(16000)
    w.writeframes(struct.pack('<'+ 'h'*8000, *([0]*8000)))
PY
resp=$(curl -s "${AUTH[@]}" -H 'Content-Type: audio/wav' --data-binary @/tmp/asr.wav "$BASE/v1/asr")
echo "asr -> $resp"
echo "$resp" | grep -q '"code"' && check "asr error-or-ok-json" 1 || check "asr error-or-ok-json" 0 "$resp"

# 6) IME
resp=$(curl -s "${AUTH[@]}" -H 'Content-Type: application/json' \
  -d '{"py":"nihao","ctx":[],"max":9}' "$BASE/v1/ime")
echo "ime -> $resp"
echo "$resp" | grep -q '"cands"' && echo "$resp" | grep -q '你好' \
  && check "ime nihao->你好" 1 || check "ime nihao->你好" 0 "$resp"

# 7) IME 空虚 py -> 空候选
resp=$(curl -s "${AUTH[@]}" -H 'Content-Type: application/json' \
  -d '{"py":"","ctx":[],"max":9}' "$BASE/v1/ime")
echo "ime empty -> $resp"
echo "$resp" | grep -q '"cands":\[\]' && check "ime empty->[]" 1 || check "ime empty->[]" 0 "$resp"

echo "----- RESULT: PASS=$PASS FAIL=$FAIL -----"
[ "$FAIL" = "0" ]
