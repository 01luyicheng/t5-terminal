#!/usr/bin/env bash
# T5 网关目标机安装脚本（无 docker：venv + systemd + uvicorn 直接 TLS）
#
# 设计前提（目标机硬约束）：2 核 x86_64 / 1.7GB 内存 / 无 docker；
# 已装 python3(>=3.10) 与 ffmpeg。脚本幂等：重复执行会更新代码/依赖并重启服务，
# 保留已有 token 与自签证书；任何一步失败立即停止并打印原因。
# 端口占用：先停旧的本服务，再检测端口是否被别的进程占用，明确报错，不自动换端口。
#
# 用法：sudo bash scripts/install.sh
# 可选环境变量：
#   T5_GW_PORT=8443           监听端口（首次写入 /etc/t5-gateway/gateway.env）
#   T5_GW_HOST=0.0.0.0        监听地址
#   T5_GW_SAN_IP=<公网/内网IP> 自签证书 SAN 里的 IP（默认取 hostname -I 第一个）
#   T5_GW_INSTALL_DIR=/opt/t5-gateway
#   T5_GW_CONF_DIR=/etc/t5-gateway
#   T5_GW_DATA_DIR=/var/lib/t5-gateway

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

echo "[1/8] 检查基础环境…"
command -v "$PYTHON_BIN" >/dev/null 2>&1 || fail "找不到 python3，请先安装 Python 3.10+"
"$PYTHON_BIN" - <<'PY' || fail "Python 版本过低，需要 >= 3.10"
import sys
sys.exit(0 if sys.version_info >= (3, 10) else 1)
PY
"$PYTHON_BIN" -c "import venv, ensurepip" >/dev/null 2>&1 \
  || fail "python3-venv 不可用，请先安装：apt-get install -y python3-venv"
command -v openssl >/dev/null 2>&1 || fail "缺少 openssl（apt-get install -y openssl）"
command -v ffmpeg >/dev/null 2>&1 || fail "缺少 ffmpeg（apt-get install -y ffmpeg）"
command -v systemctl >/dev/null 2>&1 || fail "缺少 systemd/systemctl，本脚本只支持 systemd 主机"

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

echo "[2/8] 检测端口 ${PORT} 是否被占用…"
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

echo "[3/8] 创建运行用户与目录…"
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

echo "[4/8] 创建 venv 并安装依赖…"
VENV="${INSTALL_DIR}/.venv"
if [ ! -x "${VENV}/bin/python" ]; then
  "$PYTHON_BIN" -m venv "$VENV" || fail "创建 venv 失败（检查 python3-venv）"
fi
"${VENV}/bin/python" -m pip install --disable-pip-version-check --no-input -r "${INSTALL_DIR}/requirements.txt" \
  || fail "pip 安装依赖失败（检查网络/PyPI 源与 requirements.txt）"

echo "[5/8] 生成网关 token 与运行配置…"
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

echo "[6/8] 生成自签证书（10 年，SAN 含 IP）…"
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

echo "[7/8] 安装 systemd 单元…"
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
MemoryAccounting=yes
MemoryMax=450M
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

echo "[8/8] 启动并自检 /healthz …"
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
