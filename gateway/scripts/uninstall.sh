#!/usr/bin/env bash
# T5 网关目标机卸载脚本（与 scripts/install.sh 对应）
#
# 默认删除：systemd 单元、/opt/t5-gateway、/etc/t5-gateway（含 token/证书）、
#           /var/lib/t5-gateway（记账）与运行用户 t5gw。
# 保留数据：KEEP_DATA=1 sudo -E bash scripts/uninstall.sh（保留 /etc 与 /var 数据）
# 脚本可重复执行；不存在的东西直接跳过。

set -Eeuo pipefail

SERVICE_NAME="t5-gateway"
SERVICE_USER="t5gw"
INSTALL_DIR="${T5_GW_INSTALL_DIR:-/opt/t5-gateway}"
CONF_DIR="${T5_GW_CONF_DIR:-/etc/t5-gateway}"
DATA_DIR="${T5_GW_DATA_DIR:-/var/lib/t5-gateway}"
KEEP_DATA="${KEEP_DATA:-0}"
UNIT_FILE="/etc/systemd/system/${SERVICE_NAME}.service"

fail() {
  echo "错误：$*" >&2
  exit 1
}
on_error() {
  local rc=$?
  echo "错误：卸载失败（退出码 ${rc}，第 ${BASH_LINENO[0]} 行）：${BASH_COMMAND}" >&2
  exit "$rc"
}
trap on_error ERR

[ "${EUID:-$(id -u)}" -eq 0 ] || fail "请用 root 运行（sudo bash scripts/uninstall.sh）"

echo "[1/4] 停止并禁用服务…"
if command -v systemctl >/dev/null 2>&1; then
  systemctl stop "$SERVICE_NAME" 2>/dev/null || true
  systemctl disable "$SERVICE_NAME" 2>/dev/null || true
  rm -f "$UNIT_FILE"
  systemctl daemon-reload 2>/dev/null || true
  systemctl reset-failed "$SERVICE_NAME" 2>/dev/null || true
fi

echo "[2/4] 清理残留的 ASR worker 进程…"
# ASR worker 是独立子进程（systemd KillMode=control-group 通常会一起停）；
# 这里兜底清理以 asr_worker.py 启动且属于本安装目录的进程，避免占着模型内存。
if command -v pkill >/dev/null 2>&1; then
  pkill -f "${INSTALL_DIR}/app/engines/asr_worker.py" 2>/dev/null || true
fi

echo "[2/4] 删除程序目录 ${INSTALL_DIR} …"
rm -rf "$INSTALL_DIR"

echo "[3/4] 删除配置/证书/数据…"
if [ "$KEEP_DATA" = "1" ]; then
  echo "KEEP_DATA=1：保留 ${CONF_DIR} 与 ${DATA_DIR}"
else
  rm -rf "$CONF_DIR" "$DATA_DIR"
fi

echo "[4/4] 删除运行用户…"
if id -u "$SERVICE_USER" >/dev/null 2>&1; then
  userdel "$SERVICE_USER" 2>/dev/null || true
fi

echo "卸载完成。"
