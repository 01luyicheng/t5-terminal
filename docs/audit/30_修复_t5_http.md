# 30 修复：t5_http 公共传输层收敛（阶段 2-A）

> 日期：2026-12-03
> 范围：`src/TuyaOpen/apps/t5_terminal/src/`（真实构建源）
> 权威依据：`docs/audit/00_总报告.md` §5-A / §7 阶段2；`docs/audit/02_HTTP_TLS客户端层.md`；`docs/audit/11_安全.md`
> 本阶段只做“收敛”，**不改协议语义、不收紧安全策略**（TLS 校验收紧属独立决策，入口已集中到一处）。

---

## 0. 一句话结论

新增公共层 `t5_http.c/.h`（**10 个精简函数**，非框架），把 **http_dl / llm_client / weather_client / gateway_client** 4 个客户端的传输骨架（TLS 握手、明文 select 门控、收发、头解析、超时、TOFU）收敛为一处实现；`ssh_client.c` 因传输层是 SSH-2.0 二进制帧协议（非 HTTP/TLS）**不纳入**。对外接口零变化，全量构建 BUILD SUCCESS，版本 0.13.0 不变，镜像全量 `cmp` 一致。

---

## 1. 5 客户端共同/差异分析表

| 维度 | gateway_client | weather_client | llm_client | http_dl | ssh_client |
|---|---|---|---|---|---|
| 协议 | HTTP + HTTPS | HTTPS | HTTP + HTTPS + SSE | 仅 HTTP 明文 | **SSH-2.0 二进制帧** |
| 传输实现 | 自建 mbedtls + 哑CA + TOFU | 自建 mbedtls + 哑CA + TOFU | 自建 mbedtls + 哑CA + TOFU | 明文直连 | **自研 aes128-ctr/hmac/ECDH** |
| 是否 HTTPS 客户端 | 是（可选） | 恒是 | 是（可选） | 否（纯明文） | **否** |
| TOFU 模型 | X.509 证书 SHA256 指纹 | 同左 | 同左 | 无 | **SSH 主机公钥 known_hosts** |
| 本次是否收敛 | ✅ | ✅ | ✅ | ✅ | ❌ 不纳入 |

### 进公共层的“共同部分”（4 个客户端共有）

| 能力 | 原实现分布 | 收敛到 |
|---|---|---|
| 连接：DNS + socket + connect | 4 份手抄（阻塞 `tal_net_connect`） | `t5_http_open` |
| TLS 握手（mbedtls + 哑CA + TOFU 回调） | 3 份手抄，且 gateway 内部 rng 初始化复制 4 遍 | `t5_http.c` `__tls_handshake` / `__tls_config`（唯一策略入口） |
| 明文 select 门控（200ms，EOF 即结束） | gateway/llm 有 EOF bug；http_dl 已修 | `t5_http_recv` 的 `__read_byte` |
| 发送（TLS WANT_READ/WRITE 重试 + 明文 send 循环） | 各写一份 | `t5_http_send` |
| TLS BIO 收发 | 3 份手抄 | `__bio_send` / `__bio_recv` |
| SHA-256 指纹 hex | 3 份手抄 | `__sha256_hex` |
| TOFU 指纹载入/固定/不符拒绝/重置 | 4 套（ssh/weather/gw/llm） | `t5_http_tofu_*`（按 KV 键分区，1 套实现） |
| 熵源 / DRBG / 哑 CA | 3 份静态单例 | 进程级单例 1 份（并发由 `tls_lock` 保证） |
| 超时口径 | 各自散落（连接 12s、读 8s…） | `T5_HTTP_CONNECT/READ/TOTAL_TIMEOUT_MS` + `T5_HTTP_SELECT_MS` |
| 取消 | 各用 s_quit/s_abort | `open_cfg.abort` 统一钩子 |

### 留各自的“业务部分”（不收敛）

| 客户端 | 保留内容 | 原因 |
|---|---|---|
| gateway_client | 端点解析 `__ep_parse`、请求头拼装 `X-T5-Token`、TTS/ASR/IME/PING 四任务、WAV `data` 块定位、状态机/gen 过滤、cJSON 解析 | 业务协议与 UI 契约 |
| weather_client | SNTP 对时、Open-Meteo 路径拼装/坐标白名单、WMO→中文映射、刷新节奏退避、cJSON 落库 | 天气业务 |
| llm_client | SSE 行解析、历史上下文、`__build_body`、回复截断 | 对话业务 |
| http_dl | 文件名派生（URL/Content-Disposition/UTF-8 尾修）、重名查重、`.part`→改名、写卡/断流/停止判定、写卡状态文案 | 下载业务 |
| 全部 | chunked **解码状态机** | 各客户端行为细节不同（http_dl 落盘按块、SSE 按行），侵入式改造会改变行为；本层只解析头并置 `hc.chunked` 标志，状态机仍在本层包装内（见 §3 各文件说明） |

> 说明：chunked 解码“留在各自”是**刻意**的克制。任务要求“行为不变是铁律”，而 4 处 chunked 读法细节各异（http_dl 有 `;chunk-ext` 容忍 + 落盘、llm/weather/gw 逐字节读 size 行）。把这些差异也算进公共层会引入行为漂移。公共层只统一了“底层字节读 + EOF/取消/超时口径”，chunk 状态机保留轻量包装，仍调用 `t5_http_recv`。

---

## 2. 公共层 API（10 个函数，签名 + 一句话职责）

头文件 `src/TuyaOpen/apps/t5_terminal/src/t5_http.h`。

| # | 签名 | 职责 |
|---|---|---|
| 1 | `int t5_http_open(t5_http_conn_t*, const t5_http_open_cfg_t*, char *err, size_t err_len)` | 打开连接：DNS+socket+connect（+TLS 握手+TOFU）；失败回填人话错误 |
| 2 | `void t5_http_close(t5_http_conn_t*)` | 关闭连接：close_notify（仅 TLS）+关 fd+释放 SSL；幂等 |
| 3 | `int t5_http_send(t5_http_conn_t*, const void*, size_t, uint32_t deadline)` | 发送全部字节（TLS/明文统一，含 WANT_READ/WRITE 重试、取消、超时） |
| 4 | `int t5_http_recv(t5_http_conn_t*, void*, size_t, uint32_t deadline)` | 读：`>0`字节 / `0`EOF / `-1`错 / `-2`取消 / `-3`超时（明文 select 门控 + EOF 即返 0） |
| 5 | `int t5_http_read_headers(..., int *status, uint64_t *content_length, ...)` | 逐字节读头到 `\r\n\r\n`，解析状态码/Content-Length/chunked |
| 6 | `void t5_http_set_abort(t5_http_conn_t*, t5_http_abort_t*)` | 挂取消标志（可选；推荐走 `open_cfg.abort`） |
| 7 | `void t5_http_tofu_load(const char *pin_kv_key, const char *host)` | 从 KV 载入该 host 已固定指纹（同 host 才沿用） |
| 8 | `bool t5_http_tofu_snapshot(const char *pin_kv_key, char *out, size_t n, bool *mismatch)` | 查询指纹状态（配置页“查看”；回填“指纹 xxxx…”或“未设置”） |
| 9 | `void t5_http_tofu_pinned_text(const char *pin_kv_key, char *out, size_t n, bool *mismatch)` | 查询“最近一次新固定”的指纹短文本（llm 指纹显示） |
| 10 | `void t5_http_tofu_forget(const char *pin_kv_key)` | 清 KV + 清内存态（配置页“重置指纹”，下次重新 TOFU） |

**API 设计取舍**：任务建议“1 连接 + 1 请求 + 1 错误查询”。实际实现为 **open/close/send/recv/read_headers + abort + 4×TOFU**，因为“行为不变”要求在同步请求模型下保留各客户端原有的“分段读/按需读头”调用形态（不能把请求/响应揉成一个同步 `request()` 而不改上层控制流）。函数总数 10、每个职责单一、无状态机框架、无回调注册表——目标是“5 处调用变 1 处实现”，不是通用库。TOFU 占 4 个是因为配置页需要“查看/重置/最近固定”三种读语义 + 载入，且这 4 个只是薄封装同一份分区状态。

### 统一常量（`t5_http.h`）
- `T5_HTTP_CONNECT_TIMEOUT_MS` 12000（连接+握手）
- `T5_HTTP_READ_TIMEOUT_MS` 8000（recv 兜底）
- `T5_HTTP_TOTAL_TIMEOUT_MS` 20000（默认请求总超时）
- `T5_HTTP_SELECT_MS` 200（select 门控单次等待）

### TLS 校验策略（唯一入口）
头文件已写明：“当前策略：哑 CA 链 + `*flags=0` 清空 X.509 校验位，信任只靠 TOFU 证书 SHA-256 指纹固定（审计 11 号 P1：跳过主机名/有效期校验）。**本次只收敛不收紧**；收紧入口在 `t5_http.c` 的 `__tls_config()` 一处，改这一处 4 客户端同步生效。”

---

## 3. 逐文件改动：原 → 新 → 调用点 → 行为不变性

### 3.1 `t5_http.h` / `t5_http.c`（新增）
- 原：无。
- 新：公共层实现。`__tls_config` 唯一 TLS 策略入口；`__tls_handshake` 复用 `tls_lock`；`__read_byte` 明文 select 门控（EOF 返 0）+ TLS WANT_READ→-3；`__bio_send/__bio_recv`；`__verify_cb`+`__slot_of`（按 KV 键分区的 TOFU）；`t5_http_read_headers` 解析头。
- TOFU 分区：`s_pin_slots[4]`，按 `pin_kv_key` 懒分配。天气常驻线程与网关/LLM 交错时各查各分区，互不踩。熵源/drbg/哑CA 为进程级单例，握手串行化由 `tls_lock` 保证（与原逻辑一致）。
- 行为不变性：明文分支由“select 门控 + recv 0→sleep+continue 空转”改为“EOF 即 return 0”，这是**审计 P1 要求修复**的收敛点（与阶段1 http_dl 修复口径一致），属收敛而非语义变更；TLS 分支维持 WANT_READ 重试 + deadline。

### 3.2 `http_dl.c`
- 原：自有 `DL_SRC_T`+`__src_read`（select 门控+停止/断流），自有 socket/connect/send/close。
- 新：
  - 删除 `DL_SELECT_MS`；`__src_read` 改为保留“s_stop→-2 / 15s 断流→-3”，底层读改调 `t5_http_recv`。
  - `__hdr_read` 加 `t5_http_conn_t *hc` 参数，底层读经 `__src_read(..., hc)`。
  - `__do_job` 连接段：删 `tal_net_gethostbyname/socket/connect/set_timeout`，改 `t5_http_open(&hc, {tls=false,...})`；发送改 `t5_http_send`；`__cleanup` 改 `t5_http_close`。
- 调用点变化：仅文件内部；`http_dl_init/start/stop/status/busy/has_unseen/mark_done_seen` 对外签名不变。
- 行为不变性：明文 GET、`read-until-close`/Content-Length/chunked 三模式判定、`.part`→改名、写卡状态文案（fs_app_storage 区分）全部原样保留；`__src_read` 返回码语义（>0/0/-1/-2/-3）不变。EOF 仍返回 0（阶段1 已修，本层一致）。
- **收敛期修正**：首版 `__src_read` 给 `t5_http_recv` 传 `deadline=0`，而 t5_http 的 deadline 是“绝对时刻”语义，`0 - now <= 0` 会立即判超时（每次读返 -3 → 卡到 15s 断流）。已改为 `now + DL_RECV_TIMEOUT_MS`（1.5s），无数据时由 t5_http 内部 200ms select 门控先返 -3、本层回循环重查停止/断流，响应性与原实现一致。

### 3.3 `llm_client.c`
- 原：自有 `LLM_CONN_T{ssl,conf,...}`、BIO、sha256、verify_cb、pin_load、tls_handshake、net_read、body_read、send_all、read_headers、rng/dummy_ca 静态态。
- 新：
  - 删上述 TLS 传输实现与 `s_pin_*`/`s_entropy`/`s_drbg`/`s_rng_ok`/`s_dummy_ca`/`s_note`。
  - `LLM_CONN_T` 改为内嵌 `t5_http_conn_t hc` + chunked 状态机。
  - `__net_read`/`__body_read`/`__send_all`/`__read_headers` 改为薄包装调 `t5_http_recv/send`（SSE chunked 状态机保留）。
  - `__job_run` 连接段改 `t5_http_open(&c.hc, {tls=ep.tls, pin_kv_key=LLM_KV_PIN, abort=&s_abort})`；`__cleanup` 改 `t5_http_close`；`llm_pin_text` 走 `t5_http_tofu_pinned_text`；`llm_forget_pin` 走 `t5_http_tofu_forget`。
- 调用点变化：内部；`llm_send/state/reply/error/ack/cancel/clear_context/pin_text/forget_pin/load_cfg/save_cfg/has_key` 全部签名不变。
- 行为不变性：SSE 流式解析、`[DONE]` 终止、错误体 cJSON、取消（`s_abort` 经 abort 钩子，握手期也可取消）、`final_state` 判定（mismatch→ERROR、abort→ERROR、有回复→DONE…）原样；`__hist_push`/截断逻辑不变。

### 3.4 `weather_client.c`
- 原：自有 `WEATHER_CONN_T{ssl,conf,...}`、BIO、sha256、mbedtls_dbg、verify_cb、pin_load、tls_handshake、net_read、body_read、send_all、read_headers、rng/dummy_ca 静态态。
- 新：
  - 删上述 TLS 实现与 `s_pin_hex/s_pin_mismatch/s_entropy/s_drbg/s_rng_ok/s_dummy_ca`。
  - `WEATHER_CONN_T` 内嵌 `t5_http_conn_t hc` + chunked。
  - `__net_read/__body_read/__send_all/__read_headers` 薄包装。
  - `__fetch_once` 连接段改 `t5_http_open(&c.hc, {tls=true, host=WEATHER_HOST, port=443, pin_kv_key=WEATHER_KV_PIN})`；cleanup 改 `t5_http_close`；`weather_pin_text/forget_pin` 走 `t5_http_tofu_*`。
- 调用点变化：内部；`weather_client_init/stop/snapshot/seq/time_synced/time_posix/force_refresh/selftest_probe` 及 `weather_code_desc/daily_advice/pin_text/forget_pin` 签名不变。
- 行为不变性：SNTP 对时（UDP，独立于本层）完全不动；Open-Meteo 拉取、坐标白名单、`__apply_json` 落库、刷新/退避节奏不变；握手失败文案（指纹不符/已取消/TLS 失败）保留。
- **已知展示口径微调**：`weather_pin_text` 原返回 KV 内裸 64 hex，收敛后返回“指纹 xxxx…”人话文本（与 llm 一致）。该接口**尚未接 UI**（源码注释明说 wip 未接），无用户可见影响；已在报告标注，待接入时如需裸 hex 再加一个取原始值的接口。

### 3.5 `gateway_client.c`
- 原：自有 `GW_CONN_T{ssl,conf,...}`、BIO、sha256、verify_cb、pin_load、tls_handshake、net_read、body_read、send_all、read_headers、read_body、`__connect`（阻塞 connect）、`__conn_close`；**4 个 `__run_*` 各自复制一遍 rng 初始化 + pin_load**。
- 新：
  - 删 TLS 实现与 `s_pin_hex/s_pin_mismatch/s_pin_note/s_pin_host_buf/s_entropy/s_drbg/s_rng_ok/s_dummy_ca`。
  - `GW_CONN_T` 内嵌 `t5_http_conn_t hc` + chunked。
  - `__net_read/__body_read/__send_all/__read_headers/__read_body` 薄包装（`__read_headers` 保留 Content-Type 输出，供 TTS 判 WAV）。
  - `__connect` 改 `t5_http_open(&c->hc, {tls=ep->tls, pin_kv_key=ep->tls?GW_KV_PIN:NULL, abort=&s_quit})`；`__conn_close` 改 `t5_http_close`（`tls_up` 形参保留，维持调用点）。
  - 删除 4 处重复 rng 初始化 + `__pin_load` 块；`gw_pin_text/gw_forget_pin` 走 `t5_http_tofu_*`。
- 调用点变化：内部；`gw_cfg_load/save/has_token/pin_text/forget_pin/ping/tts/asr/ime/ack/tts_pcm_take/asr_text/ime_cands/status/available/client_init/client_stop` 全部签名不变。
- 行为不变性：双链路口径（`http://` vs 默认 HTTPS，端口默认 8443/80/443）、端点前缀拼接（不产生 `//` 的修复保留）、Host 头规则、TTS WAV `data` 块定位、ASR PSRAM 头+WAV 直传、IME JSON 拼装、状态机/gen 过滤、`__parse_err` 人话错误全部保留；明文分支 EOF 由空转修正为结束（审计 P1）。

### 3.6 `ssh_client.c`（不收敛）
- 见 §7。

---

## 4. 编译验证记录（逐文件，串行）

命令：`cd src/TuyaOpen && source ./export.sh && cd apps/t5_terminal && flock /tmp/t5_build.lock ../../.venv/bin/python ../../tos.py build`

| 步骤 | 改动 | 结果 | 备注 |
|---|---|---|---|
| 1 | 新增 `t5_http.c/.h`（未改客户端） | 先失败→修复→**BUILD SUCCESS** | 失败1：`val` 作用域；失败2：`__slot_find_or_alloc`/`__mbedtls_dbg` 未用（-Werror）。移除未用函数、`__mbedtls_dbg` 收进 `#ifdef` |
| 2 | `http_dl.c` | 先失败→修复→**BUILD SUCCESS** | 失败：`addr`/`deadline` 未用（连接交给 t5_http），移除 |
| 3 | `llm_client.c` | 先失败→修复→**BUILD SUCCESS** | 失败1：`addr` 未用；失败2：`t5_http_set_abort` 未链接（补实现）。改走 `open_cfg.abort` |
| 4 | `weather_client.c` | **BUILD SUCCESS**（首次） | 清理 `tls_up`/`addr` 冗余后一次过 |
| 5 | `gateway_client.c` | **BUILD SUCCESS**（首次编译通过） | 用 Python 精确删 4 处重复 rng 块；修正 `c->hc.fd` 双写 |
| 6 | 全量复编（4 客户端 + 公共层） | **BUILD SUCCESS**，Target `t5_terminal_QIO_0.13.0.bin` | 版本 **0.13.0 不变** |
| 7 | `http_dl.c` deadline 修正后复编 | **BUILD SUCCESS** | 修正 `__src_read` 的 `deadline=0`（见 §3.2）；镜像复校仍 108 SAME |

（构建日志中的 Kconfig `warning:` 均为 SDK 平台既有告警，与本次改动无关；`-Werror` 下应用代码零告警。）

---

## 5. 镜像同步清单

真实构建源：`src/TuyaOpen/apps/t5_terminal/src/`
镜像：`src/t5_terminal/`

同步文件（6 个：2 新增 + 4 修改）：
- `t5_http.h`（新增）
- `t5_http.c`（新增）
- `http_dl.c`
- `llm_client.c`
- `weather_client.c`
- `gateway_client.c`

同步后对**全目录**逐字节 `cmp`（见 §8 执行记录），零不一致。

---

## 6. 未真机验证声明 + 建议真机回归点

**声明：本阶段全部改动仅经“编译通过（BUILD SUCCESS）”验证，未烧录、未上真机、未联网。** 审计已反复证明“编译通过≠完成”，故以下真机回归点必须逐项验证后才可宣称完成：

1. **http_dl**：局域网 `python3 -m http.server` 下载一个 >8KB 文件，确认 `.part`→改名、进度/速率、停止保留 `.part`、断流 15s 报错、Content-Disposition 文件名。
2. **llm_client**：HTTPS 流式对话（OpenAI 兼容），确认 SSE 逐字出、`[DONE]` 收尾、取消（3s 内）、指纹首次固定 + 换机后 mismatch 拒绝 + 配置页重置后可连。
3. **weather_client**：连 Wi-Fi 后 SNTP 对时 + Open-Meteo 拉取，确认温度/3天简报正确、断网重试节奏、指纹固定。
4. **gateway_client**：四个任务各测一次——PING（可用置位）、TTS（备忘录朗读出 PCM）、ASR（录音转写回文本）、IME（拼音出候选）；重点验证**明文 `http://IP:PORT` 链路不再卡满超时**（本层 EOF 修复）与 **HTTPS TOFU**。
5. **跨模块 TLS**：天气刷新与网关/LLM 请求交错时无死锁（`tls_lock` 仍生效）。
6. **TOFU 分区**：weather/llm/gw 三处指纹互不覆盖（各存各 KV 键、各自分区）。

已知风险（需真机确认）：`t5_http_open` 内对 `mbedtls_ssl_context/config` 用 `calloc` 分配（原实现在栈上），栈占用降低但多一次堆分配；若 PSRAM/内部堆紧张需观察。

---

## 7. 不纳入收敛的客户端及理由

**`ssh_client.c` 不纳入 `t5_http`。** 理由：
- 其传输层是 **SSH-2.0 二进制帧协议**（`SSH_MSG_*` 消息号、`aes128-ctr` 对称加密、`hmac-sha2-256` 完整性、自研 `ecdh-sha2-nistp256` 密钥交换、SSH 通道窗口管理），**不是 HTTP/TLS**。
- 它虽用 mbedtls 基础原语（aes/md/ecdh/rsa），但**不用 mbedtls SSL 上下文 / X.509 / 哑 CA**；其 TOFU 是 **SSH 主机公钥 known_hosts 式**固定，与 t5_http 的 X.509 证书 SHA-256 指纹不是同一模型。
- 强行纳入需要把“HTTP 客户端”抽象成“任意协议字节流”，会让公共层变成一个通用框架——正是任务要求**避免**的方向（“不是写一个通用库”）。
- 结论：SSH 传输层独特，**暂不收敛**，保持独立；其 P0（`__rd_str` 溢出）属阶段1 已修范围，与本阶段无关。

---

## 8. 执行记录（镜像 cmp）

同步 6 文件到镜像后执行：
- 构建源 `src/` 共 **108** 个文件，与镜像逐一 `cmp`：**SAME=108, DIFF=0, MISS=0**。
- 镜像多出的 2 个项目级文件（`CMakeLists.txt`、`app_default.config`）对应构建源父目录 `apps/t5_terminal/`，亦 `cmp` **SAME**。
- 结论：**全量逐字节零不一致**。

---

## 9. 已知遗留 / 后续建议

1. `t5_http` 的 TOFU 分区上限 `T5_HTTP_PIN_SLOTS=4`（当前 3 个 TLS 客户端够用）；未来若有第 4 个 TLS 客户端需调大。
2. chunked 解码状态机仍分散在 4 个客户端（刻意保留，见 §1 说明）；若要进一步收敛，须先统一“落盘/按行/整包”三种消费方式的契约，属后续独立任务。
3. TLS 校验收紧（启用 CN/SAN/有效期 或 预置公网 CA）入口已集中到 `__tls_config` 一处，待安全决策后单独实施。
4. `weather_pin_text` 展示口径由裸 hex 改为人话（未接 UI，见 §3.4），接入 UI 时确认是否需裸 hex。