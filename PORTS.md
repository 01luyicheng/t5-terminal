# PORTS.md — 公网映射端口登记表

环境：VPS `***REMOVED-HOST***`，iptables 在 DROP 前按 ipset `cn`（国内 IP 白名单）放行。

**登记规则**：任何临时公网映射都必须在这里登记端口、用途、认证方式、使用方、预计拆除日期。
**禁止**：把无认证（None）的远程桌面端口暴露到公网；只允许带口令的 VNC auth。

## 当前登记的映射

| 端口 | 协议 | 用途 | 认证方式 | 使用方 | 预计拆除 | 状态 |
|---|---|---|---|---|---|---|
| 13491 | TCP | v0.8.0 浸泡测试的 VNC 目标（开发机 `127.0.0.1:5901`，`tools/vnc_test_server.py`） | **仅 VncAuth（服务端只通告 `[2]`，拒绝 `sel=1`）**；口令 8 位以上随机串，不入库不入文档 | T5 终端（客户端）+ 同网段白名单 | 2026-11-08 19:30（浸泡结束即拆） | 使用中 |
| 8443 | TCP | T5 ECS 服务网关（`/v1/ping` `/v1/tts` `/v1/asr` `/v1/ime`） | HTTPS(TOFU)+X-T5-Token；经 frp 时 HTTP+token | T5 终端（纯客户端出站） | 长期 | **待部署（端口未开放）** |

> 2026-11-08 11:19 复核：`RFB 003.008` 交换后服务端通告 `security types: [2]`；客户端选 `1` 返回 `SecurityResult=1` 并断开。
> 2026-11-08 06:52 曾全部拆除；本轮为浸泡测试重新登记。原口令 `t5vnc` 已废弃（并入弱口令黑名单，服务端拒绝以它启动）。

> 8443（T5 ECS 服务网关）当前**仅登记未部署**，未开放任何公网映射、未配 iptables。
> 部署步骤见 `gateway/README.md`，开放前必须完成 token 设置、ipset cn 白名单与按量告警。

## 已拆除

| 端口 | 说明 | 拆除原因 / 时间 |
|---|---|---|
| 13491 | 映射到开发机 `127.0.0.1:5901`（VNC auth，口令 `t5vnc`） | 验证完成，按"测完就拆"规则拆除；2026-11-08 06:51 |
| 13490 | 映射到开发机 `127.0.0.1:5900` 的 VNC（**None 认证**） | 违反"只允许 VNC auth"规则，2026-11-08 06:42 立即摘除 |

拆除结果复核：
- frpc 已移除 `t5-vnc-auth` proxy，`***REMOVED-HOST***:13491` 探测为 `ConnectionRefusedError`。
- VPS `iptables -S | grep 1349[01]` 已无匹配（两条 `t5 vnc test` ACCEPT 规则已删除）。
- 本地 `tools/vnc_test_server.py`（5900/5901）已停止。

---

## 临时开通（真实 x11vnc / TightVNC，待用户确认后执行）

> 只在 13491 开一路，**只允许 VNC auth**；口令不要写进任何文件或固件。

### 1. 开发机：准备 VNC 口令

```bash
mkdir -p ~/.vnc
x11vnc -storepasswd '<口令>' ~/.vnc/passwd      # TightVNC 用 vncpasswd 效果相同
chmod 600 ~/.vnc/passwd
```

### 2. 开发机：起只监听本机的 VNC 服务

x11vnc（接管现有 X11 桌面，推荐）：

```bash
x11vnc -display :0 -auth guess -rfbport 5901 -rfbauth ~/.vnc/passwd \
       -localhost -forever -shared -noxdamage
```

TightVNC（新建一个桌面）：

```bash
vncserver :1 -geometry 1280x800 -depth 24 -rfbauth ~/.vnc/passwd -localhost yes
```

验证本机可连、且**必须**要求认证（输出里不能是 `SecurityTypes None`）：

```bash
vncviewer 127.0.0.1:5901            # 或
nc -z -w3 127.0.0.1 5901 && echo "5901 listening"
```

### 3. 开发机：加 frp 代理（只映射 5901 → 13491）

编辑 `/etc/frp/frpc.toml`，追加：

```toml
[[proxies]]
name = "t5-vnc-auth"
type = "tcp"
localIP = "127.0.0.1"
localPort = 5901
remotePort = 13491
```

```bash
sudo systemctl restart frpc
journalctl -u frpc -n 30 --no-pager | grep -E "t5-vnc-auth|proxy added|start proxy success"
```

### 4. VPS：按源 IP 白名单放行 13491

```bash
ssh root@***REMOVED-HOST*** '
  iptables -I INPUT -p tcp -m set --match-set cn src \
    -m comment --comment "t5 vnc test" --dport 13491 -j ACCEPT
  iptables -S | grep 13491
'
```

### 5. 开发机：从公网侧验证可达

```bash
nc -z -w5 ***REMOVED-HOST*** 13491 && echo "13491 reachable"
```

### 6. 登记

把端口、用途、认证方式（VNC auth）、使用方、预计拆除日期补进本页"当前登记的映射"。

### 7. 设备端

VNC 页 → `CFG` → HOST 填 `***REMOVED-HOST***:13491`、PASSWORD 填第 1 步的口令 →
`SAVE + CONN`。详细点按坐标见
[FINAL_FORM.md](FINAL_FORM.md) 8.1。

---

## 拆除（测完立刻做，逐项回收）

```bash
# 1) 设备：VNC 页点 CLOSE（或 CONN 断开）

# 2) 开发机：停 VNC 服务
pkill -f "x11vnc -display :0" || true
vncserver -kill :1 2>/dev/null || true

# 3) 开发机：从 /etc/frp/frpc.toml 删除 t5-vnc-auth 整段，然后重启
sudo systemctl restart frpc
journalctl -u frpc -n 20 --no-pager | grep -c t5-vnc-auth      # 期望 0

# 4) VPS：删除放行规则（循环删到没有为止）
ssh root@***REMOVED-HOST*** '
  while iptables -C INPUT -p tcp -m set --match-set cn src \
        -m comment --comment "t5 vnc test" --dport 13491 -j ACCEPT 2>/dev/null; do
    iptables -D INPUT -p tcp -m set --match-set cn src \
      -m comment --comment "t5 vnc test" --dport 13491 -j ACCEPT
  done
  iptables -S | grep 13491 || echo "none"
'

# 5) 开发机：复核公网已不可达
nc -z -w3 ***REMOVED-HOST*** 13491 || echo "13491 closed"

# 6) 把本页该行从"当前登记"移到"已拆除"，写明时间与原因
```

## 不属于本文件范围的

- `13422`：另一路（P4 SSH 验证）维护的公网映射，不归本项目管理，本文件不登记。
- `13489`：既有服务（laptop-rdp），未改动。
