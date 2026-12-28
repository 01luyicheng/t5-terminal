#!/usr/bin/env bash
# T5 网关目标机安装脚本（无 docker：venv + systemd + uvicorn 直接 TLS）
#
# 设计前提（目标机硬约束）：2 核 x86_64 / 可用内存约 840MB / 无 docker；
# 已装 python3(>=3.10) 与 ffmpeg。脚本幂等：重复执行会更新代码/依赖并重启服务，
# 保留已有 token 与自签证书；任何一步失败立即停止并打印原因。
# 端口占用：先停旧的本服务，再检测端口是否被别的进程占用，明确报错，不自动换端口。
#
# ASR 模型（sherpa-onnx paraformer-zh-small + 可选标点模型）：
#   - 给 ASR_MODEL_DIR=<已解压的两个模型目录的父目录> 时直接从本机拷贝；
#   - 不给时尝试从 GitHub Releases 下载（国内服务器可能很慢或不通）；
#   - 下载失败不会静默缺模型：会明确提示“请在本机下载后用 ASR_MODEL_DIR 指定”，
#     并以非 0 退出（安装失败）。
#
# 用法：sudo bash scripts/install.sh
# 可选环境变量：
#   T5_GW_PORT=8443           监听端口（首次写入 /etc/t5-gateway/gateway.env）
#   T5_GW_HOST=0.0.0.0        监听地址
#   T5_GW_SAN_IP=<公网/内网IP> 自签证书 SAN 里的 IP（默认取 hostname -I 第一个）
#   T5_GW_INSTALL_DIR=/opt/t5-gateway
#   T5_GW_CONF_DIR=/etc/t5-gateway
#   T5_GW_DATA_DIR=/var/lib/t5-gateway
#   ASR_MODEL_DIR=<本机父目录>  含 sherpa-onnx-paraformer-zh-small-2024-03-09/ 与
#                             punct-int8/（或 sherpa-onnx-punct-.../）；给了就不联网下载
#   PIP_INDEX_URL=<镜像地址>   pip 镜像（默认 https://pypi.tuna.tsinghua.edu.cn/simple）
#   ASR_SKIP_MODEL=1          跳过 ASR 模型准备（ASR 能力位将为 false，服务照常启动）

set -Eeuo pipefail

SERVICE_NAME="t5-gateway"
SERVICE_USER="t5gw"
SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
INSTALL_DIR="${T5_GW_INSTALL_DIR:-/opt/t5-gateway}"
CONF_DIR="${T5_GW_CONF_DIR:-/etc/t5-gateway}"
ENV_FILE="${CONF_DIR}/gateway.env"
DATA_DIR="${T5_GW_DATA_DIR:-/var/lib/t5-gateway}"
CERT_DIR="${CONF_DIR}/tls"
CERT_FILE="${CERT_DIR}/cert.pem"
KEY_FILE="${CERT_DIR}/key.pem"
PYTHON_BIN="${PYTHON_BIN:-python3}"
UNIT_FILE="/etc/systemd/system/${SERVICE_NAME}.service"

# ASR 模型：仓库不存模型文件，部署时从本机拷贝或从 GitHub Releases 下载
ASR_MODEL_NAME="sherpa-onnx-paraformer-zh-small-2024-03-09"
ASR_PUNCT_NAME="punct-int8"
ASR_PUNCT_RELEASE="sherpa-onnx-punct-ct-transformer-zh-en-vocab272727-2024-04-12-int8"
ASR_MODELS_DIR="${INSTALL_DIR}/models"
ASR_RELEASE_BASE="https://github.com/k2-fsa/sherpa-onnx/releases/download"
# 与 README“语音识别”一节的实测文件一一对应；下载后校验，避免半截文件/镜像篡改
ASR_PARA_ONNX_SHA256="3ef6c19369b912f7caf3cef8e545c5ccd1a33d9d7ec792a46668dc41c4b229ec"
ASR_PARA_TOKENS_SHA256="4b2d964e18b9cf139b473003b6698fb2ed9a2a5ec55b93daa677b28f578897aa"
ASR_PUNCT_ONNX_SHA256="65a3fb9f5ad7bfb96bf69e0dc4481df97f6ee60513c1d94ce981ba6effd524b1"
ASR_PUNCT_TOKENS_SHA256="c960ab87bccea4aa15cf49a59f71973c2c330b46668048cd8da253749ec71ee3"

# pip 镜像：国内服务器默认走清华源；可用 PIP_INDEX_URL 覆盖
PIP_INDEX_URL="${PIP_INDEX_URL:-https://pypi.tuna.tsinghua.edu.cn/simple}"

fail() {
  echo "错误：$*" >&2
  exit 1
}

on_error() {
  local rc=$?
  echo "错误：安装失败（退出码 ${rc}，第 ${BASH_LINENO[0]} 行）：${BASH_COMMAND}" >&2
  exit "$rc"
}
trap on_error ERR

[ "${EUID:-$(id -u)}" -eq 0 ] || fail "请用 root 运行（sudo bash scripts/install.sh）"

echo "[1/9] 检查基础环境…"
command -v "$PYTHON_BIN" >/dev/null 2>&1 || fail "找不到 python3，请先安装 Python 3.10+"
"$PYTHON_BIN" - <<'PY' || fail "Python 版本过低，需要 >= 3.10"
import sys
sys.exit(0 if sys.version_info >= (3, 10) else 1)
PY
command -v openssl >/dev/null 2>&1 || fail "缺少 openssl（apt-get install -y openssl）"
command -v ffmpeg >/dev/null 2>&1 || fail "缺少 ffmpeg（apt-get install -y ffmpeg）"
command -v systemctl >/dev/null 2>&1 || fail "缺少 systemd/systemctl，本脚本只支持 systemd 主机"

# python3-venv：目标机（Ubuntu 26.04 / Python 3.14）系统没有 ensurepip，
# `python3 -m venv` 现在建不出带 pip 的环境。这里先 apt 安装（幂等），
# 失败时退回 --without-pip + get-pip.py 引导，两步都给出中文报错。
if ! "$PYTHON_BIN" -c "import venv, ensurepip" >/dev/null 2>&1; then
  echo "系统 Python 缺少 venv/ensurepip，尝试 apt-get install -y python3-venv …"
  if ! apt-get install -y python3-venv; then
    fail "apt-get install -y python3-venv 失败：请检查 apt 源/网络后重试，或手动安装 python3-venv"
  fi
fi
if ! "$PYTHON_BIN" -c "import venv, ensurepip" >/dev/null 2>&1; then
  echo "提示：系统仍无 ensurepip，将在建 venv 时退回 --without-pip + get-pip.py 引导" >&2
fi

# 已运行的旧服务先停掉（幂等重装；否则端口检测会误判成“被占用”）
if systemctl list-unit-files 2>/dev/null | grep -q "^${SERVICE_NAME}\.service"; then
  if systemctl is-active --quiet "$SERVICE_NAME"; then
    echo "检测到已运行的 ${SERVICE_NAME}，先停止以做幂等安装…"
    systemctl stop "$SERVICE_NAME"
  fi
fi

# 读取已有配置（若存在），保证重跑时沿用旧端口/token/证书
read_env() {
  local key="$1"
  [ -f "$ENV_FILE" ] || return 0
  grep -E "^${key}=" "$ENV_FILE" | tail -n 1 | cut -d= -f2- || true
}

HOST="${T5_GW_HOST:-$(read_env T5_GW_HOST)}"
HOST="${HOST:-0.0.0.0}"
PORT="${T5_GW_PORT:-$(read_env T5_GW_PORT)}"
PORT="${PORT:-8443}"
[[ "$PORT" =~ ^[0-9]+$ ]] || fail "端口不是数字：$PORT"

echo "[2/9] 检测端口 ${PORT} 是否被占用…"
if ! "$PYTHON_BIN" - "$PORT" <<'PY'
import socket, sys
port = int(sys.argv[1])
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
try:
    s.bind(("0.0.0.0", port))
except OSError as e:
    print(f"端口 {port} 已被占用或无法绑定：{e}", file=sys.stderr)
    sys.exit(1)
finally:
    s.close()
PY
then
  fail "端口 ${PORT} 已被占用；请释放该端口或改用 T5_GW_PORT=<其它端口> 重新运行"
fi

echo "[3/9] 创建运行用户与目录…"
if ! id -u "$SERVICE_USER" >/dev/null 2>&1; then
  useradd --system --user-group --no-create-home --shell /usr/sbin/nologin "$SERVICE_USER"
fi
install -d -m 0755 "$INSTALL_DIR"
if [ "$(cd "$SRC_DIR" && pwd -P)" != "$(cd "$INSTALL_DIR" && pwd -P)" ]; then
  for d in app data models scripts; do
    [ -d "${SRC_DIR}/${d}" ] || continue
    install -d -m 0755 "${INSTALL_DIR}/${d}"
    cp -a "${SRC_DIR}/${d}/." "${INSTALL_DIR}/${d}/"
  done
  cp -a "${SRC_DIR}/requirements.txt" "${INSTALL_DIR}/requirements.txt"
fi
if [ ! -f "${INSTALL_DIR}/data/ime_lexicon.bin" ]; then
  fail "缺少 ${INSTALL_DIR}/data/ime_lexicon.bin（输入法词典），请完整拷贝 gateway/ 目录"
fi
if [ ! -f "${INSTALL_DIR}/models/zh_CN-huayan-medium.onnx" ]; then
  echo "提示：未找到 piper 模型 ${INSTALL_DIR}/models/zh_CN-huayan-medium.onnx，TTS 能力位将为 false（见 README 下载命令）" >&2
fi
chmod -R a+rX "$INSTALL_DIR"

echo "[4/9] 创建 venv 并安装依赖…"
VENV="${INSTALL_DIR}/.venv"
PIP_FLAGS=(--disable-pip-version-check --no-input -i "$PIP_INDEX_URL")
if [ ! -x "${VENV}/bin/python" ]; then
  # 优先用带 pip 的正常 venv；系统没 ensurepip 时退回 --without-pip + get-pip.py
  if "$PYTHON_BIN" -m venv "$VENV" 2>/dev/null && [ -x "${VENV}/bin/pip" ]; then
    echo "venv 已创建（含 pip）"
  else
    rm -rf "$VENV"
    echo "系统 Python 无 ensurepip，改用 --without-pip + get-pip.py 引导 pip …"
    "$PYTHON_BIN" -m venv --without-pip "$VENV" \
      || fail "创建 venv（--without-pip）失败：请检查 python3-venv 是否安装完整"
    if [ ! -f "${VENV}/bin/pip" ]; then
      GETPIP="${INSTALL_DIR}/get-pip.py"
      if [ -n "${GETPIP_URL:-}" ]; then
        curl -fsSL --max-time 60 "$GETPIP_URL" -o "$GETPIP" \
          || fail "下载 get-pip.py 失败（GETPIP_URL=${GETPIP_URL}）；请检查网络或手动放入 ${GETPIP} 后重跑"
      elif [ -f "${INSTALL_DIR}/get-pip.py" ]; then
        : # 已有缓存，直接用
      else
        # get-pip.py 也来自 PyPI 的 bootstrap.pypa.io（国内可能慢），给多个来源兜底
        curl -fsSL --max-time 60 "https://bootstrap.pypa.io/get-pip.py" -o "$GETPIP" \
          || curl -fsSL --max-time 60 "https://pypi.tuna.tsinghua.edu.cn/get-pip.py" -o "$GETPIP" \
          || fail "下载 get-pip.py 失败（GitHub/PyPI 均不可达）：请在本机下载 get-pip.py 放到 ${INSTALL_DIR}/get-pip.py 后重跑，或设 GETPIP_URL=<镜像地址>"
      fi
      "${VENV}/bin/python" "$GETPIP" --no-warn-script-location -i "$PIP_INDEX_URL" \
        || fail "get-pip.py 引导 pip 失败：请检查 pip 镜像 ${PIP_INDEX_URL} 是否可达"
    fi
  fi
fi
"${VENV}/bin/python" -m pip install "${PIP_FLAGS[@]}" -r "${INSTALL_DIR}/requirements.txt" \
  || fail "pip 安装依赖失败（检查网络/PyPI 源 ${PIP_INDEX_URL} 与 requirements.txt）"

echo "[5/9] 准备 ASR 模型…"
asr_model_ok() { # 目录含必需文件即视为已就绪（幂等跳过）
  [ -f "$1/model.int8.onnx" ] && [ -f "$1/tokens.txt" ]
}
asr_punct_ok() {
  [ -f "$1/model.int8.onnx" ]
}
verify_sha256() { # 文件 期望值 说明
  local f="$1" want="$2" what="$3"
  [ -f "$f" ] || fail "ASR 模型文件缺失：${f}（${what}）"
  local got
  got="$(sha256sum "$f" | awk '{print $1}')"
  [ "$got" = "$want" ] || fail "ASR 模型校验失败（${what}）：${f} sha256=${got}，期望 ${want}"
}
if [ "${ASR_SKIP_MODEL:-0}" = "1" ]; then
  echo "ASR_SKIP_MODEL=1：跳过 ASR 模型准备（/v1/ping 的 asr 将为 false）"
else
  TARGET_PARA="${ASR_MODELS_DIR}/${ASR_MODEL_NAME}"
  TARGET_PUNCT="${ASR_MODELS_DIR}/${ASR_PUNCT_NAME}"
  if asr_model_ok "$TARGET_PARA" && asr_punct_ok "$TARGET_PUNCT"; then
    echo "ASR 模型已存在，跳过准备（${TARGET_PARA} / ${TARGET_PUNCT}）"
  elif [ -n "${ASR_MODEL_DIR:-}" ]; then
    echo "从本机拷贝 ASR 模型：${ASR_MODEL_DIR} -> ${ASR_MODELS_DIR}"
    [ -d "${ASR_MODEL_DIR}/${ASR_MODEL_NAME}" ] \
      || fail "ASR_MODEL_DIR=${ASR_MODEL_DIR} 下找不到 ${ASR_MODEL_NAME}/（需要已解压的模型目录）"
    install -d -m 0755 "$ASR_MODELS_DIR"
    cp -a "${ASR_MODEL_DIR}/${ASR_MODEL_NAME}" "$TARGET_PARA" \
      || fail "拷贝 ${ASR_MODEL_NAME} 失败"
    if [ -d "${ASR_MODEL_DIR}/${ASR_PUNCT_NAME}" ]; then
      cp -a "${ASR_MODEL_DIR}/${ASR_PUNCT_NAME}" "$TARGET_PUNCT" \
        || fail "拷贝 ${ASR_PUNCT_NAME} 失败"
    else
      echo "提示：${ASR_MODEL_DIR} 下没有 ${ASR_PUNCT_NAME}/，标点模型将不可用（识别结果无标点）" >&2
    fi
    verify_sha256 "${TARGET_PARA}/model.int8.onnx" "$ASR_PARA_ONNX_SHA256" "paraformer model.int8.onnx"
    verify_sha256 "${TARGET_PARA}/tokens.txt" "$ASR_PARA_TOKENS_SHA256" "paraformer tokens.txt"
    if asr_punct_ok "$TARGET_PUNCT"; then
      verify_sha256 "${TARGET_PUNCT}/model.int8.onnx" "$ASR_PUNCT_ONNX_SHA256" "标点 model.int8.onnx"
    fi
  else
    # 没给 ASR_MODEL_DIR：尝试从 GitHub Releases 下载。国内服务器可能不通，
    # 失败要明确提示“请在本机下载后用 ASR_MODEL_DIR 指定”，不能静默缺模型。
    echo "未设置 ASR_MODEL_DIR，尝试从 GitHub Releases 下载 ASR 模型（国内可能很慢）…"
    install -d -m 0755 "$ASR_MODELS_DIR"
    dl_ok=0
    if command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1; then
      fetch() { # url 输出文件
        if command -v curl >/dev/null 2>&1; then
          curl -fL --retry 2 --connect-timeout 20 --max-time 900 "$1" -o "$2"
        else
          wget -q -O "$2" --tries=2 --timeout=60 "$1"
        fi
      }
      TMPD="$(mktemp -d)"
      if fetch "${ASR_RELEASE_BASE}/asr-models/${ASR_MODEL_NAME}.tar.bz2" "${TMPD}/para.tar.bz2" \
        && tar -xjf "${TMPD}/para.tar.bz2" -C "$TMPD" \
        && [ -d "${TMPD}/${ASR_MODEL_NAME}" ]; then
        rm -rf "$TARGET_PARA"
        cp -a "${TMPD}/${ASR_MODEL_NAME}" "$TARGET_PARA"
        if fetch "${ASR_RELEASE_BASE}/punctuation-models/${ASR_PUNCT_RELEASE}.tar.bz2" "${TMPD}/punct.tar.bz2" \
          && tar -xjf "${TMPD}/punct.tar.bz2" -C "$TMPD" \
          && [ -d "${TMPD}/${ASR_PUNCT_RELEASE}" ]; then
          rm -rf "$TARGET_PUNCT"
          cp -a "${TMPD}/${ASR_PUNCT_RELEASE}" "$TARGET_PUNCT"
          dl_ok=1
        else
          echo "提示：标点模型下载失败，仅安装识别模型（识别结果无标点）" >&2
          dl_ok=1
        fi
      fi
      rm -rf "$TMPD"
    fi
    if [ "$dl_ok" != "1" ]; then
      fail "从 GitHub Releases 下载 ASR 模型失败（国内服务器通常访问不了 GitHub）。请在本机下载这两个包后解压，再用 ASR_MODEL_DIR=<解压后两个模型目录的父目录> 重新运行本脚本：
  1) ${ASR_RELEASE_BASE}/asr-models/${ASR_MODEL_NAME}.tar.bz2
  2) ${ASR_RELEASE_BASE}/punctuation-models/${ASR_PUNCT_RELEASE}.tar.bz2
  解压后目录应形如：
    <父目录>/${ASR_MODEL_NAME}/model.int8.onnx
    <父目录>/${ASR_MODEL_NAME}/tokens.txt
    <父目录>/${ASR_PUNCT_NAME}/model.int8.onnx（可选；目录名任意，但默认用 ${ASR_PUNCT_NAME}）
  也可用 ASR_SKIP_MODEL=1 跳过模型准备（ASR 能力位为 false，服务仍可启动）。"
    fi
    verify_sha256 "${TARGET_PARA}/model.int8.onnx" "$ASR_PARA_ONNX_SHA256" "paraformer model.int8.onnx"
    verify_sha256 "${TARGET_PARA}/tokens.txt" "$ASR_PARA_TOKENS_SHA256" "paraformer tokens.txt"
    if asr_punct_ok "$TARGET_PUNCT"; then
      verify_sha256 "${TARGET_PUNCT}/model.int8.onnx" "$ASR_PUNCT_ONNX_SHA256" "标点 model.int8.onnx"
    fi
  fi
  chmod -R a+rX "$ASR_MODELS_DIR"
fi

echo "[6/9] 生成网关 token 与运行配置…"
install -d -m 0755 "$CONF_DIR"
TOKEN_GENERATED=0
if [ ! -f "$ENV_FILE" ]; then
  TOKEN_GENERATED=1
  AUTH_HEX="$(openssl rand -hex 32)"
  cat > "$ENV_FILE" <<EOF
# T5 网关环境变量（systemd EnvironmentFile）；权限 0640 root:${SERVICE_USER}
T5_GW_TOKEN=${AUTH_HEX}
T5_GW_HOST=${HOST}
T5_GW_PORT=${PORT}
T5_GW_TLS_CERT=${CERT_FILE}
T5_GW_TLS_KEY=${KEY_FILE}
T5_GW_CHAT_USAGE_FILE=${DATA_DIR}/chat_usage.json
T5_GW_ASR_MODEL_DIR=${ASR_MODELS_DIR}/${ASR_MODEL_NAME}
T5_GW_ASR_PUNCT_DIR=${ASR_MODELS_DIR}/${ASR_PUNCT_NAME}
T5_GW_ASR_THREADS=2
PYTHONDONTWRITEBYTECODE=1
# 可选：AI 转发上游（接好之后去掉注释）
#UPSTREAM_BASE_URL=
#UPSTREAM_API_KEY=
#UPSTREAM_MODEL=
#UPSTREAM_SYSTEM_PROMPT=
EOF
else
  # 已有配置保留，只补缺失项，绝不覆盖用户填的 token/上游配置
  grep -q '^T5_GW_TOKEN=.\+' "$ENV_FILE" || fail "$ENV_FILE 存在但缺少 T5_GW_TOKEN，请修正后重跑"
  grep -q '^T5_GW_HOST=' "$ENV_FILE" || echo "T5_GW_HOST=${HOST}" >> "$ENV_FILE"
  grep -q '^T5_GW_PORT=' "$ENV_FILE" || echo "T5_GW_PORT=${PORT}" >> "$ENV_FILE"
  grep -q '^T5_GW_TLS_CERT=' "$ENV_FILE" || echo "T5_GW_TLS_CERT=${CERT_FILE}" >> "$ENV_FILE"
  grep -q '^T5_GW_TLS_KEY=' "$ENV_FILE" || echo "T5_GW_TLS_KEY=${KEY_FILE}" >> "$ENV_FILE"
  grep -q '^T5_GW_CHAT_USAGE_FILE=' "$ENV_FILE" || echo "T5_GW_CHAT_USAGE_FILE=${DATA_DIR}/chat_usage.json" >> "$ENV_FILE"
  grep -q '^T5_GW_ASR_MODEL_DIR=' "$ENV_FILE" || echo "T5_GW_ASR_MODEL_DIR=${ASR_MODELS_DIR}/${ASR_MODEL_NAME}" >> "$ENV_FILE"
  grep -q '^T5_GW_ASR_PUNCT_DIR=' "$ENV_FILE" || echo "T5_GW_ASR_PUNCT_DIR=${ASR_MODELS_DIR}/${ASR_PUNCT_NAME}" >> "$ENV_FILE"
  grep -q '^T5_GW_ASR_THREADS=' "$ENV_FILE" || echo "T5_GW_ASR_THREADS=2" >> "$ENV_FILE"
  grep -q '^PYTHONDONTWRITEBYTECODE=' "$ENV_FILE" || echo "PYTHONDONTWRITEBYTECODE=1" >> "$ENV_FILE"
fi
# 以最终 env 文件为准（保证 unit 里端口/证书与配置一致）
HOST="$(read_env T5_GW_HOST)"; HOST="${HOST:-0.0.0.0}"
PORT="$(read_env T5_GW_PORT)"; PORT="${PORT:-8443}"
CERT_FILE="$(read_env T5_GW_TLS_CERT)"; CERT_FILE="${CERT_FILE:-${CONF_DIR}/tls/cert.pem}"
KEY_FILE="$(read_env T5_GW_TLS_KEY)"; KEY_FILE="${KEY_FILE:-${CONF_DIR}/tls/key.pem}"
CERT_DIR="$(dirname "$CERT_FILE")"
chown "root:${SERVICE_USER}" "$ENV_FILE"
chmod 0640 "$ENV_FILE"

echo "[7/9] 生成自签证书（10 年，SAN 含 IP）…"
install -d -m 0750 "$CERT_DIR"
if [ ! -f "$CERT_FILE" ] || [ ! -f "$KEY_FILE" ]; then
  SAN_IP="${T5_GW_SAN_IP:-}"
  if [ -z "$SAN_IP" ]; then
    SAN_IP="$(hostname -I 2>/dev/null | awk '{print $1}' || true)"
  fi
  SAN_IP="${SAN_IP:-127.0.0.1}"
  SAN=""
  for ip in ${SAN_IP//,/ }; do
    SAN="${SAN}IP:${ip},"
  done
  if [[ "${SAN}" != *"IP:127.0.0.1"* ]]; then
    SAN="${SAN}IP:127.0.0.1"
  else
    SAN="${SAN%,}"
  fi
  echo "执行：openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj /CN=t5-gateway -addext subjectAltName=${SAN}"
  openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \
    -keyout "$KEY_FILE" -out "$CERT_FILE" \
    -subj "/CN=t5-gateway" -addext "subjectAltName=${SAN}" \
    || fail "生成自签证书失败（需要 OpenSSL 1.1.1+ 支持 -addext）"
  chmod 0640 "$KEY_FILE"
  chmod 0644 "$CERT_FILE"
  chown "root:${SERVICE_USER}" "$KEY_FILE" "$CERT_FILE"
else
  echo "已存在证书，跳过生成（更换服务器 IP 后请删除 ${CERT_DIR} 再重跑本脚本）"
fi

install -d -m 0750 -o "$SERVICE_USER" -g "$SERVICE_USER" "$DATA_DIR"

echo "[8/9] 安装 systemd 单元…"
cat > "$UNIT_FILE" <<EOF
[Unit]
Description=T5 ECS Gateway (FastAPI + uvicorn TLS)
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=${SERVICE_USER}
Group=${SERVICE_USER}
WorkingDirectory=${INSTALL_DIR}
EnvironmentFile=${ENV_FILE}
ExecStart=${VENV}/bin/uvicorn app.main:create_app --factory --host ${HOST} --port ${PORT} --ssl-certfile ${CERT_FILE} --ssl-keyfile ${KEY_FILE} --no-access-log
Restart=always
RestartSec=3
# 网关总内存：Web + TTS(~184MB) + ASR worker(~300MB，峰值~350MB) → 800M 余量
MemoryAccounting=yes
MemoryMax=800M
# 整组杀：ASR worker 是独立子进程，服务停/被杀时一起停，避免留孤儿
KillMode=control-group
StandardOutput=journal
StandardError=journal
SyslogIdentifier=${SERVICE_NAME}
NoNewPrivileges=true
PrivateTmp=true
ProtectHome=true
ProtectSystem=strict
ReadWritePaths=${DATA_DIR}
LimitNOFILE=4096

[Install]
WantedBy=multi-user.target
EOF
systemctl daemon-reload
systemctl enable "$SERVICE_NAME" >/dev/null
systemctl restart "$SERVICE_NAME"

echo "[9/9] 启动并自检 /healthz …"
HEALTH_OK=0
for _ in $(seq 1 30); do
  if "$PYTHON_BIN" - "$PORT" <<'PY'
import ssl, sys, urllib.request
port = sys.argv[1]
ctx = ssl._create_unverified_context()  # 自签证书，本机自检不校验 CA
try:
    with urllib.request.urlopen(f"https://127.0.0.1:{port}/healthz", timeout=2, context=ctx) as r:
        sys.exit(0 if r.status == 200 else 1)
except Exception:
    sys.exit(1)
PY
  then
    HEALTH_OK=1
    break
  fi
  sleep 0.5
done
if [ "$HEALTH_OK" != "1" ]; then
  echo "自检失败：journalctl -u ${SERVICE_NAME} -n 80 --no-pager" >&2
  journalctl -u "$SERVICE_NAME" -n 80 --no-pager >&2 || true
  fail "服务启动后 /healthz 未就绪"
fi

echo
echo "安装完成："
echo "  服务: systemctl status ${SERVICE_NAME}（日志 journalctl -u ${SERVICE_NAME} -f）"
echo "  配置: ${ENV_FILE}（含 T5_GW_TOKEN，权限 0640；请勿提交到仓库/日志）"
echo "  数据: ${DATA_DIR}（chat_usage.json）"
echo "  证书: ${CERT_FILE}"
openssl x509 -in "$CERT_FILE" -noout -fingerprint -sha256 | sed 's/^/  证书 SHA256 指纹（设备端钉扎用）: /'
if [ "$TOKEN_GENERATED" = "1" ]; then
  echo "  已生成随机网关 token，请从 ${ENV_FILE} 读取后填入设备设置页"
fi
echo "  健康检查: https://<服务器IP>:${PORT}/healthz（自签证书，设备端用上面的证书指纹钉扎）"
