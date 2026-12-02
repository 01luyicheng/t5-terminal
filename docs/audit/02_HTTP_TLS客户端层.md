# 02 HTTP/TLS 客户端层 审计报告

## 0. 审计范围与方法

### 0.1 逐行审阅的所有权文件
全部位于 `/home/luyicheng/Documents/projects/t5-board/src/TuyaOpen/apps/t5_terminal/src/`，共 12 个文件、**6710 行**，均已从第 1 行至末行完整逐行读完：

| 模块 | 头文件（行数） | 实现文件（行数） | 合计 |
| --- | --- | --- | --- |
| 网关客户端 | `gateway_client.h` (172) | `gateway_client.c` (1729) | 1901 |
| 天气与 SNTP | `weather_client.h` (135) | `weather_client.c` (1320) | 1455 |
| 大模型客户端 | `llm_client.h` (81) | `llm_client.c` (1257) | 1338 |
| 局域网下载 | `http_dl.h` (88) | `http_dl.c` (1014) | 1102 |
| 联网与凭据层 | `net_app.h` (146) | `net_app.c` (682) | 828 |
| TLS 握手锁 | `tls_lock.h` (28) | `tls_lock.c` (58) | 86 |
| **总计** | **650** | **6060** | **6710** |

### 0.2 交叉核实手段
- **调用链追踪**：在 `apps/t5_terminal/src/` 内检索所有 UI / 启动代码对上述 6 个模块的调用点（`ui_settings.c`、`ui_memo.c`、`ui_kbd.c`、`ui_chat.c`、`ui_dl.c`、`ui_weather.c`、`ui_wifi.c`、`ui_app.c`、`tuya_main.c`、`soak_app.c`），重点核查 `ui_memo.c` 的 WAV 内存生命周期、UI 对 `gen` 代数与 `gw_ack()` 的契约，以及 LVGL 线程阻塞链路。
- **SDK 语义核查**（仅查语义，不审 SDK）：核读 `src/tal_network/src/tal_network.c`、`platform/T5AI/tuyaos/tuyaos_adapter/src/system/tkl_network.c`（确认 BK7258 `tkl_net_recv` 对阻塞 socket 执行无超时 `select(NULL)`）、`platform/T5AI/tuyaos/tuyaos_adapter/src/driver/tkl_wifi.c`、`src/tal_kv/src/tal_kv.c`、`src/libtls/mbedtls-3.1.0/library/ssl_tls.c`、`src/libtls/src/tuya_entropy_poll.c`、`src/libtls/port/tuya_tls_config.h`、`src/libcjson/cJSON/cJSON.h`、`src/libhttp/include/`。
- **服务端契约核对**：对照查看 `gateway/app/main.py`、`gateway/app/engines/ime_engine.py` 确认 `/v1/ping`、`/v1/tts`、`/v1/asr`、`/v1/ime` 路径及 JSON 结构。

### 0.3 未覆盖项
- 本报告不深挖 UI 页面渲染逻辑、音频编解码播放（`audio_app_play_extern`）、`ui_notify` 队列内部实现与服务端安全细节（属其他审计员范围）。
- 板子离线，未做真机抓包或内存水位实测；依赖运行时行为的细节（如 lwIP 阻塞 `connect` 的实际 SYN 重传时长、Wi-Fi 回调线程优先级）在发现条目及第 4 节如实标注。

---

## 1. 发现清单（按 P0 → P3 排序）

### [P0] `gateway_client` 全部 4 个提交入口恒返 `-2`，整条网关链路 100% 瘫痪
- **类别**：代码缺陷
- **位置**：`gateway_client.c:188-196`、`gateway_client.c:1509`、`gateway_client.c:1526`、`gateway_client.c:1548`、`gateway_client.c:1579`
- **现象**：`gw_cfg_load` 在入口处强制要求 `token != NULL`，否则直接返回 `-1`；而 `gw_ping()`、`gw_tts()`、`gw_asr()`、`gw_ime()` 四个提交函数全部传 `NULL, 0` 去检查 host 是否已配置：
```c
// gateway_client.c:188-192
int gw_cfg_load(char *host, size_t host_len, char *token, size_t token_len)
{
    if (NULL == host || NULL == token) {
        return -1;
    }
```
```c
// gateway_client.c:1509 / 1526 / 1548 / 1579（四处相同）
if (0 != gw_cfg_load(host, sizeof(host), NULL, 0)) {
    return -2;
}
```
- **用户后果**：无论用户是否已正确填写网关地址与 Token，点击测连（PING）、语音转写（ASR）、语音朗读（TTS）、云输入法（IME）均 100% 立即返回 `-2`（"请先在配置页填网关地址"），整个 ECS 网关客户端从未成功发出过一次请求。
- **根因**：验证止步于编译通过（连单次端到端提交都没跑通就合并上线）。
- **建议**：让 `gw_cfg_load` 支持 `token == NULL` 时仅读 `host`，或拆分专用的 `gw_has_host()` 检查函数。
- **信心**：高（逐行核对过代码与全部调用链）

---

### [P0] `gateway_client` 状态机与调度三连断链：`gw_ping` 漏发信号量、工作线程永不退出 `GW_BUSY`、`s_job_gen` 恒为 0
- **类别**：代码缺陷
- **位置**：`gateway_client.c:103`、`gateway_client.c:1052`、`gateway_client.c:1196`、`gateway_client.c:1341`、`gateway_client.c:1400-1433`、`gateway_client.c:1481-1513`、`gateway_client.c:1625`、`gateway_client.c:1647`、`gateway_client.c:1670`
- **现象**：即使修复上一条 `gw_cfg_load` 缺陷，状态机与结果回传仍有三处致命断链：
  1. `gw_ping()` 只调 `__begin(GW_TASK_PING)` 将 `s_state` 置为 `GW_BUSY`，**忘记调用 `__gw_post()`**：
```c
// gateway_client.c:1512
return __begin(GW_TASK_PING);
```
  2. `__gw_thread()` 执行完四个 `__run_*` 后发送 `ui_notify_post`，但**整个文件没有任何代码将 `s_state` 从 `GW_BUSY` 改回 `GW_DONE` 或 `GW_ERROR`**（`s_state` 仅在 `__begin` 写 `GW_BUSY`、在 `gw_ack` 写 `GW_IDLE`）。
  3. `s_job_gen` 声明为 `0` 后**全文件从未赋值**；`__begin()` 只自增 `s_gen++`（1, 2, 3...）并由 `__gw_post()` 返回给调用方，而 `__run_tts`/`__run_asr`/`__run_ime` 全部把 `s_job_gen`（恒为 0）写进 `s_tts_gen`/`s_asr_gen`/`s_ime_gen`：
```c
// gateway_client.c:103, 1052, 1625
static uint32_t s_job_gen = 0;
...
s_tts_gen = gen; /* gen = s_job_gen，恒为 0 */
...
if (NULL != s_tts_buf && s_tts_gen == gen) { /* UI 传 1,2,... 永远不相等 */
```
  此外，`gw_asr()` 和 `gw_ime()` 接口甚至没有 `uint32_t *gen` 出参，导致 `ui_memo.c:806` 只能硬编码传 `0`，而 `ui_kbd.c:385,431` 自己维护递增的 `s_ime_gen`（1,2,...），双方契约完全错位。
- **用户后果**：调用 `gw_ping()` 会永久卡死在 `GW_BUSY`，后续全部网关功能报"网关忙"；任意单个任务完成后状态机也永不进入 `DONE`/`ERROR`，UI 轮询永远卡在"进行中"；即使强行进入 `DONE`，TTS 音频和 IME 候选词也会因 `gen` 不匹配永远取不到。
- **根因**：没设计就写 + 验证止步于编译通过 + 跨模块口径不一。
- **建议**：`gw_ping` 补调 `__gw_post()`；在 `__begin` 同步 `s_job_gen = s_gen`；在 `__gw_thread` 持锁将 `s_state` 更新为 `GW_DONE`/`GW_ERROR`；统一为 `gw_asr`/`gw_ime` 增加 `uint32_t *gen` 出参。
- **信心**：高（逐行核对过 `gateway_client.c` 及 `ui_memo.c`、`ui_kbd.c`、`ui_settings.c`）

---

### [P0] `gw_asr` 与 `ui_memo.c` 存在必然的 360KB PSRAM Use-After-Free（UAF）
- **类别**：代码缺陷 / 安全
- **位置**：`gateway_client.c:11-14`、`gateway_client.c:1143`、`gateway_client.c:1554-1556`；调用方 `ui_memo.c:402-404`
- **现象**：`gateway_client.c` 明确决定“不预拷贝”，仅保存裸指针 `s_job_wav = wav` 并唤醒后台线程；而同一位开发者在 `ui_memo.c` 中却假设 `gw_asr` 已经同步拷贝完成，立即调用 `tal_psram_free(wav)` 释放了这块内存：
```c
// gateway_client.c:1554-1556
s_job_wav = wav;
s_job_wav_len = len;
(void)__gw_post();
```
```c
// ui_memo.c:402-404
rt = gw_asr(wav, wlen);
/* gw_asr 已把 WAV 拷进自身 PSRAM body（同步返回后即消费完），本缓冲可还 */
tal_psram_free(wav);
```
- **用户后果**：一旦网关任务能够执行，后台线程 `__run_asr()` 在 `memcpy(body + bn, s_job_wav, s_job_wav_len)`（`gateway_client.c:1143`）时必然读取已释放的 PSRAM 内存，上传垃圾数据、泄露相邻堆内容（含其他语音/页面缓冲），或在无 MMU 的 RTOS 上触发堆损坏。
- **根因**：没规划接口所有权契约，写实现和写调用方时各自编造了相反的注释假设。
- **建议**：明确所有权移交（`gw_asr` 接管 PSRAM 指针并在 `__run_asr` 释放，或在 `gw_asr` 内拷贝），彻底消除“调用方保留至后台消费完”的隐式脆弱约定。
- **信心**：高（两侧代码与注释均已逐行核对）

---

### [P0] `http_dl` 下载线程分配的 8KB 缓冲未传入 `__do_job()`，收体传 `NULL` 致下载 100% 失败
- **类别**：代码缺陷
- **位置**：`http_dl.c:566`、`http_dl.c:768`、`http_dl.c:869-888`
- **现象**：`__dl_thread()` 每次从 PSRAM 申请 8KB `buf` 却没有传给 `__do_job()`；而 `__do_job()` 自己声明了一个同名的局部变量 `uint8_t *buf = NULL;`，从未分配内存，就直接传入 `__src_read(&src, buf, want)` 进而调用 `tal_net_recv(s->fd, NULL, want)`：
```c
// http_dl.c:877-887
buf = (uint8_t *)tal_psram_malloc(DL_BUF_SIZE);
...
__do_job();
tal_psram_free(buf);
```
```c
// http_dl.c:566, 768
uint8_t *buf = NULL;
...
r = __src_read(&src, buf, want);
```
- **用户后果**：SDK `tal_net_recv`（`src/tal_network/src/tal_network.c:470`）检查 `buf == NULL` 直接返回 `-3000 + fd`；`__src_read` 将其转成 `-1`，`__do_job` 立刻跳入 `__body_end` 报“连接中断，保留 .part”。**局域网文件下载在任何情况下都 100% 失败，只能留下 0 字节 `.part` 文件。**
- **根因**：重构缓冲生命周期（从静态/函数内迁到线程现取现还，见 `http_dl.h:45` G3 注释）时漏改函数签名，且未做任何真实下载验证。
- **建议**：将 `uint8_t *buf` 作为参数传给 `__do_job(uint8_t *buf)` 并删除 `__do_job` 内遮蔽的局部 `buf`。
- **信心**：高（逐行核对 `http_dl.c` 与 SDK `tal_net_recv`）

---

### [P0] `http_dl` URL 解析计算端口长度错用 `strlen`，带端口+路径（如 `:8000/file`）100% 拒收
- **类别**：代码缺陷
- **位置**：`http_dl.c:515-527`、`http_dl.c:535-543`
- **现象**：`__url_parse()` 在检测到 `colon < slash` 后，用 `strlen(colon + 1)` 而非 `(size_t)(slash - (colon + 1))` 来截取端口字符串：
```c
// http_dl.c:518-527
if (NULL != colon && (NULL == slash || colon < slash)) {
    size_t pn = 0;

    host_n = (size_t)(colon - p);
    pn = strlen(colon + 1);
    if (pn >= sizeof(port_buf)) {
        return -5;
    }
    snprintf(port_buf, sizeof(port_buf), "%s", colon + 1);
}
```
- **用户后果**：`http_dl.c` 的头注释明确说明核心场景是 `python3 -m http.server`（默认端口 8000，例如 `http://192.0.2.2:8000/demo.bin`）。此时 `colon + 1` 为 `"8000/demo.bin"`，长度 13 ≥ `sizeof(port_buf)`（8）直接返回 `-5`；即便路径短至 `/a`，`port_buf` 变成 `"8000/a"`，539 行 `strtoul` 检查 `'\0' != *end`（实际是 `'/'`）也会返回 `-7`。**所有带端口且带路径的 HTTP URL 100% 报“URL 不合法”。**
- **根因**：手写字符串解析未写单元测试，验证止步于编译通过。
- **建议**：`pn = (NULL != slash) ? (size_t)(slash - (colon + 1)) : strlen(colon + 1)`，并使用 `memcpy` 按 `pn` 拷贝再补 `'\0'`。
- **信心**：高（逐行核对代码逻辑）

---

### [P0] `gateway_client` HTTP 协议与 JSON 拼装四连坏：双斜杠 `//v1/*`、GET 缺头尾空行、IME JSON 非法双引号及下溢栈溢出
- **类别**：代码缺陷 / 安全
- **位置**：`gateway_client.c:271-272`、`gateway_client.c:806-824`、`gateway_client.c:1131-1135`、`gateway_client.c:1259-1269`
- **现象**：
  1. **双斜杠路径**：`__ep_parse()` 默认 `ep->path = "/"`，而 `__send_request()` 与 `__run_asr()` 拼装 `%s%s` / `%s/v1/asr`（传入 `"/v1/ping"` 等带前导 `/` 的路径），发出 `GET //v1/ping`、`POST //v1/tts`、`POST //v1/asr`、`POST //v1/ime`（FastAPI 严格路由匹配返回 404）。
  2. **GET 请求缺结尾空行**：`__send_request()` 822 行在无 body 时写入 `\r\n` 却**漏写 `hlen += 2`**，`__send_all(c, hdr, hlen, deadline)` 发出的请求头没有 `\r\n\r\n` 结束符：
```c
// gateway_client.c:821-825
} else {
    snprintf(hdr + hlen, sizeof(hdr) - (size_t)hlen, "\r\n");
}
if (!__send_all(c, hdr, hlen, deadline)) {
```
  3. **IME `ctx` JSON 语法错 + 栈下溢**：`__run_ime()` 1265 行在 `i > 0` 时格式串 `",\""` 与后面的 `\"%s\"` 叠加产出 `,""`（多出一个引号），非法 JSON 必被服务端拒收；且 1262 行只预留 2 字节（注释自己写收尾最长 11 字节），当 `snprintf` 返回值超过剩余空间时，`o += snprintf(...)` 使 `o > sizeof(body)`，下一轮 `sizeof(body) - o` 无符号下溢成接近 `SIZE_MAX`，引发栈缓冲区溢出：
```c
// gateway_client.c:1260-1268
for (i = 0; i < s_job_ctx_n; i++) {
    if (o >= sizeof(body) - 2) {
        break;
    }
    o += (size_t)snprintf(body + o, sizeof(body) - o, "%s\"%s\"",
                          (i > 0) ? ",\"" : "", s_job_ctx[i]);
}
o += (size_t)snprintf(body + o, sizeof(body) - o, "],\"max\":%d}", GW_IME_CAND_MAX);
```
- **用户后果**：`ping` 永远卡到服务端读头超时；四个接口全撞 404；带 ≥2 个上下文词的 IME 请求必产非法 JSON，且长上下文触发栈越界写崩溃。
- **根因**：拒绝使用树内已有的 `cJSON` 序列化，手工 `snprintf` 拼协议且零实测。
- **建议**：`ep->path` 统一剥尾 `/`；GET 分支补 `hlen += 2` 并校验余量；所有 JSON 请求体改用 `cJSON_CreateObject` + `cJSON_PrintUnformatted` 生成。
- **信心**：高（逐行核对客户端代码与 `gateway/app/main.py` 路由）

---

### [P0] 全部 3 个 TLS 客户端的 `__bio_recv` 在 BK7258 阻塞 socket 上无限挂起，可永久死锁 `tls_handshake_lock` 与全系统网络线程
- **类别**：性能稳定性 / 代码缺陷
- **位置**：`weather_client.c:405-415, 525, 532-564`、`llm_client.c:304-314, 426, 432-464`、`gateway_client.c:321-330, 430, 433-465`；SDK `platform/T5AI/tuyaos/tuyaos_adapter/src/system/tkl_network.c:438-451`
- **现象**：BK7258 平台实现 `tkl_net_recv` 对非 `O_NONBLOCK` 的 socket 会先调用 `select(fd + 1, &set, NULL, NULL, NULL)`（无限超时），`SO_RCVTIMEO` 对该 `select` 完全无效。上一位 AI 在 `http_dl.c:328` 和 `llm_client.c:496` 中已经发现此坑，却只给明文分支加了 `select` 门控，并声称“TLS 分支走 mbedtls 自身的超时语义，不动”。但三个 TLS 客户端的 `mbedtls_ssl_set_bio` 第 5 个参数 `f_recv_timeout` 全是 `NULL`，且未设置非阻塞 socket，其 `__bio_recv` 仍然直接调 `tal_net_recv`：
```c
// weather_client.c:405-415（llm_client.c:304、gateway_client.c:321 完全相同）
static int __bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    WEATHER_CONN_T *c = (WEATHER_CONN_T *)ctx;
    int n = tal_net_recv(c->fd, (void *)buf, (uint32_t)len);
    ...
    return (0 == n) ? MBEDTLS_ERR_SSL_WANT_READ : n;
}
```
- **用户后果**：在移动热点弱网、Wi-Fi 静默掉线无 RST 或服务端半开挂起时：
  - 若卡在 **TLS 握手阶段**：线程持有全局 `tls_handshake_lock()` 永久挂死，导致设备其余所有 TLS 模块（天气、大模型、网关）全部永久死锁在等锁上；
  - 若卡在 **读数据阶段**：天气线程持 `s_work_lock` 永久卡死（时钟/天气停更，若 UI 调 `weather_pin_text` 也连带死锁）；LLM 永久卡死且 `llm_cancel()` 失效；网关单队列永久瘫痪，只能重启板子。
- **根因**：打补丁不改根——只在明文分支局部打补丁，对 mbedtls BIO 的底层调用链想当然。
- **建议**：在公共 BIO 的 `__bio_recv` 内部统一使用 200ms `tal_net_select` 门控（超时返回 `MBEDTLS_ERR_SSL_WANT_READ`），或将 socket 设为非阻塞；并将阻塞 `tal_net_connect` 统一改为带超时的非阻塞 `connect + select`。
- **信心**：高（已直接读取 BK7258 `tkl_network.c:432-465` 验证）

---

### [P1] `llm_client` 与 `gateway_client` 明文 HTTP 分支将 TCP EOF 当超循环重试，读完响应必卡满总超时
- **类别**：代码缺陷 / 交互体验
- **位置**：`llm_client.c:516-526`、`gateway_client.c:513-522`
- **现象**：两处明文分支在 `tal_net_select` 报可读后调用 `tal_net_recv`，返回 `0`（对端优雅关闭 TCP EOF）时不返回 `0`，而是 `sleep(10); continue;` 陷入空转直到 `deadline` 到期返回 `-3`（超时）：
```c
// llm_client.c:516-526（gateway_client.c:513-522 同构）
int r = tal_net_recv(c->fd, buf, (uint32_t)len);
if (r < 0) {
    return -1;
}
if (0 == r) {
    tal_system_sleep(10);
    continue;
}
```
- **用户后果**：在局域网明文 HTTP 链路（设计重点场景：`http://IP:PORT` 连 ECS 网关或本地 Ollama/代理）：
  - `gateway_client` 的 `__read_body` 不解析 `Content-Length`，全靠 EOF 结束响应读取——因此每一次非 chunked 的明文 TTS / ASR / IME 请求读完所有字节后都会**强行空转卡满整个超时（IME 1.5s、ASR 12s、TTS 20s）**，若服务端返回 0 字节还会误报超时；
  - `llm_client` 明文 SSE 若服务端未发 `[DONE]` 而直接关连接，会一直挂起**整整 90 秒**才结束，且最终被 `__job_run:1064` 判为“等待回复超时”丢弃结果！
- **根因**：打补丁不改根 + 复制粘贴（`llm_client.c:522` 注释甚至自己写了“0 是对端优雅关闭（EOF），维持既有策略不动”，然后又原样抄进了 `gateway_client.c`）。
- **建议**：明文分支在 `select > 0` 且 `tal_net_recv == 0` 时直接 `return 0;`（与 `http_dl.c:374` 一致），并配合 `Content-Length` 解析。
- **信心**：高（逐行核对代码）

---

### [P1] TOFU + 哑 CA 链清空全部 X.509 校验位，叠加无锁/未加载指纹读及硬编码 KV 密钥
- **类别**：安全 / 代码缺陷
- **位置**：`weather_client.c:445-479, 508-516`、`llm_client.c:230-244, 333-371, 411-419`、`gateway_client.c:230-251, 346-377, 415-423`、`net_app.c:15-16`
- **现象**：
  1. 三个 TLS 客户端均挂空 `s_dummy_ca` 绕过 mbedtls 3.1.0 的 `-0x7680`（`MBEDTLS_ERR_SSL_CA_CHAIN_REQUIRED`），并在 `__verify_cb` 入口执行 `*flags = 0;` 无条件清空全部 X.509 校验位（`NOT_TRUSTED`、`CN_MISMATCH`、`EXPIRED`、`FUTURE`、`BAD_PK` 等），只对 `depth == 0` 叶子证书做 SHA-256 首次固定。因此 SNTP 未对时不会导致握手失败，但也彻底丧失了主机名匹配与过期时间校验。
  2. `gateway_client.c:230-251` 中 `gw_forget_pin()` 持 `s_lock` 清 `s_pin_hex`，但 `__pin_load()` / `__verify_cb()` 读写 `s_pin_hex`/`s_pin_note` **完全不持 `s_lock`**；且 `gw_pin_text()` 与 `llm_pin_text()` 返回未加锁的静态指针，开机后在首次请求发生前即便 KV 里已有指纹也显示“指纹未设置”或空串；`llm_forget_pin()`（`llm_client.c:239-244`）只删 KV 和改 `s_note`，漏清 `s_pin_hex`、`s_pin_mismatch`。
  3. `net_app.c:15-16` 将全机唯一的 `tal_kv` AES-128 加密种子与密钥硬编码在源码明文中：
```c
// net_app.c:15-16
#define NET_APP_KV_SEED "vmlkasdh93dlvlcy"
#define NET_APP_KV_KEY  "dflfuap134ddlduq"
```
- **用户后果**：首次连公共 Wi-Fi 或目标换主机时遭受中间人攻击会被静默永久固定假证书；配置页开机看不到已固定的指纹；提取固件镜像中的固定 KV 密钥即可解密 Flash 中存储的全部 Wi-Fi 密码、LLM API Key、Gateway Token。
- **根因**：安全策略妥协未做完整边界评审（SNTP 未对时靠 `*flags = 0` 一锅端），拷贝示例代码沿用默认 KV 密钥。
- **建议**：对公网固定域名（如 `api.open-meteo.com`、主流 LLM API）预置精简 CA 根证书并开启 CN/SAN 校验（仅在 SNTP 已对时才保留时间位，或显式放行 `EXPIRED/FUTURE` 而保留 `CN_MISMATCH`）；TOFU 场景（自签 ECS）在配置页展示完整指纹供人工核对，且开机即从 KV 预加载并统一加锁快照；KV 密钥改为由芯片唯一硬件 ID 派生。
- **信心**：高（已核实 mbedtls `ssl_tls.c:2270-2315` 与 `tal_kv.c:173-205`）

---

### [P1] `gateway_client` 与服务端契约多处脱节：IME `partial` 类型不匹配、`ping` 不解析能力位、`TTS` 字节/字上限与缓冲截断
- **类别**：架构割裂 / 代码缺陷
- **位置**：`gateway_client.c:892-918`、`gateway_client.c:932`、`gateway_client.c:968-984`、`gateway_client.c:1314, 1336-1340`、`gateway_client.c:1523`；对照 `gateway/app/main.py:154, 171`、`gateway/app/engines/ime_engine.py:147`
- **现象**：
  1. **IME `partial` 类型不匹配**：服务端返回 `"partial": list[str]`（JSON 数组），客户端却用 `cJSON_IsString(partial)` 解析，永远走 `else` 分支置空 `s_ime_partial`：
```c
// gateway_client.c:1336-1340
if (NULL != partial && cJSON_IsString(partial) && NULL != partial->valuestring) {
    snprintf(s_ime_partial, sizeof(s_ime_partial), "%s", partial->valuestring);
} else {
    s_ime_partial[0] = '\0';
}
```
  2. **`ping` 未解析响应体与能力位**：`gateway_client.h:52` 声称 `GW_TASK_PING` 负责“探测能力 + 刷新可用缓存”，但 `__run_ping()` 读完 HTTP 200 状态行后**直接丢弃响应体**，既不校验服务端 `_err()` 在 HTTP 200 里返回的 `{"code":非0}`，也不解析 `data.tts`/`data.asr`/`data.ime` 能力位。
  3. **TTS 60 字节误当 60 字 + `body` 缓冲截断**：`GW_TTS_TEXT_MAX` 为 60 字节（UTF-8 中文仅 20 个字），但注释和 `ui_memo.c` 都按“60 字”理解；同时 `__run_tts()` 中 `char body[GW_TTS_TEXT_MAX * 2 + 8]` 仅 **128 字节**，但 `esc` 最长 122 字节加上固定 JSON 包装 `{"text":"","voice":"","speed":1.0}`（35 字节）最高需 **157 字节**，含引号或接近 60 字节的文本会被 `snprintf` 静默截断成残缺 JSON。
- **用户后果**：IME 拼音提示栏永远为空；服务端部分引擎不可用或 200 业务报错时客户端仍误报“在线”；超过 20 个汉字的备忘录点击朗读即被静默拒绝或截断发非法 JSON。
- **根因**：文档、服务端与客户端各自为政，未对接口 JSON Schema 做联调核对。
- **建议**：对齐 `partial` 类型（数组取首项或服务端改串）；`__run_ping` 读取并解析 JSON `code` 及 `tts/asr/ime` 能力位；将 `GW_TTS_TEXT_MAX` 扩大至 180 字节（60 汉字）并扩大 `body` 缓冲或改用 `cJSON` 序列化。
- **信心**：高（已核对两端源码）

---

### [P1] `llm_client` 与 `gateway_client` 在 TLS 握手失败路径对未建立 SSL 调 `close_notify`，且初始化失败泄漏/误释放同步句柄
- **类别**：代码缺陷 / 性能稳定性
- **位置**：`llm_client.c:962-974, 1112-1121, 1167-1183`、`gateway_client.c:778-788, 837-850, 920, 1070, 1208, 1350, 1459-1465`
- **现象**：
  1. 两个模块都在进入 `__tls_handshake` 之前就设了 `c.tls = ep.tls`，而在清理段没有用 `tls_up` 门控 `mbedtls_ssl_close_notify()`（`gateway_client.c` 虽定义了 `bool tls_up` 参数，但四个 `__run_*` 在 `__done` 全部硬编码传 `true`！）。当 `mbedtls_ssl_config_defaults`、`mbedtls_ssl_setup` 或 `mbedtls_ssl_handshake` 失败时，清理代码仍对未就绪/已出错的 `c.ssl` 调用 `mbedtls_ssl_close_notify(&c.ssl)`（反观 `weather_client.c:898, 1025` 专门修过这一点却未同步回去）。
  2. `gateway_client.c:1462` 线程创建失败回滚时，把信号量句柄 `s_sem` 传给了互斥锁销毁函数 `tal_mutex_release(s_sem)`：
```c
// gateway_client.c:1461-1462
tal_mutex_release(s_lock);
tal_mutex_release(s_sem);
```
  3. `llm_client.c:1170-1183` 中 `__ensure_inited()` 在 `tal_semaphore_create_init` 或 `tal_thread_create_and_start` 失败时未回收已创建的 `s_lock` / `s_sem`，且多次重试将重复泄漏。
- **用户后果**：TLS 握手失败（如指纹不符、内存不足）时向已异常或未初始化 `bio` 的 SSL 上下文写 alert，可能空指针崩溃或错乱状态；线程创建失败路径误调 `tal_mutex_release(s_sem)` 触发未定义行为/RTOS 断言崩溃。
- **根因**：复制粘贴 + 单点修复不同步（在 `weather_client` 修了 `tls_up` 和 init 回滚，没回灌 `llm_client` 和 `gateway_client`）。
- **建议**：所有 TLS 清理严格区分 `tls_inited`（控制 `ssl_free`/`config_free`）与 `tls_up`（控制 `close_notify`）；将 `gateway_client.c:1462` 改为 `tal_semaphore_release(s_sem)`；补全 `llm_client` 失败回滚。
- **信心**：高（逐行核对代码）

---

### [P1] `llm_client` 无锁返回共享静态缓冲裸指针、SSE 单行超 600B 静默丢内容、1024 字节无 UTF-8 边界截断
- **类别**：代码缺陷 / 交互体验
- **位置**：`llm_client.c:622-641`、`llm_client.c:726-729`、`llm_client.c:1100-1104`、`llm_client.c:1137-1139`、`llm_client.c:1229-1237`
- **现象**：
  1. `llm_reply()` 与 `llm_error()` 直接返回内部全局数组 `s_reply`、`s_error` 的裸指针（不持 `s_lock`、不做拷贝）。在流式输出期间（`LLM_BUSY`），工作线程持锁向 `s_reply` 追加字节，LVGL 线程（`ui_chat.c:330`）却在无锁状态下直接遍历该字符串渲染。
  2. SSE 行缓冲仅 `char line[600]`（`llm_client.c:895`），遇到单行超过 599 字节的 chunk（例如含 `usage`/长推理字段/多 token 合并行），1103 行直接 `ln = 0;` 清零，将后半截 JSON 碎片继续塞进下一轮并被 `cJSON_Parse` 静默丢弃。
  3. `__reply_append()`（632-638 行）在达到 1024 **字节** 时按字节硬截断，不修 UTF-8 尾部边界，且 1138 行提示文案误写为“回复超过 1024 字已截断”（实际约 341 个汉字）；`__hist_push()`（726-729 行）按 220 字节硬截断历史对话，同样可能切碎汉字，下一轮送进 API 请求体造成非法 UTF-8。
- **用户后果**：AI 对话回复到 ~340 字即被截断且末尾出现乱码方块；部分兼容 OpenAI 的服务端返回长 SSE 行时回答凭空缺段；流式刷新时存在跨线程读写撕裂风险。
- **根因**：未采用项目中其他模块（`weather_client`/`http_dl`）的互斥快照拷贝模式，且将“字节”和“汉字字符数”混为一谈。
- **建议**：改为 `llm_reply_snapshot(char *out, size_t cap)` 持锁拷贝；增大 SSE 行缓冲至 2KB（走 PSRAM）并改超长行为“跳过至本行 `\n`”；复用 `http_dl.c` 的 UTF-8 尾部边界修正函数。
- **信心**：高（逐行核对 `llm_client.c` 与 `ui_chat.c:330,349`）

---

### [P1] `net_app` Wi-Fi 回调线程与 LVGL 1s 定时器无锁并发读写状态机，且 `disconnect` 异步事件与重连/忘记竞态
- **类别**：代码缺陷 / 性能稳定性
- **位置**：`net_app.c:20-50`、`net_app.c:83-142`、`net_app.c:359-384`、`net_app.c:386-440`、`net_app.c:608-621`
- **现象**：
  1. `__net_app_event_cb()` 在 SDK Wi-Fi 事件线程运行，`net_app_tick()` 在 LVGL 1s 定时器（`ui_app.c:142`）运行，`net_app_wifi_connect()` / `net_app_forget()` 在 LVGL 按钮回调运行。三方共同读写 `s_state`、`s_ip`、`s_ssid`、`s_pass`、`s_have_cfg`、`s_backoff_ms`、`s_next_ms`、`s_attempt_ms`、`s_down_ms`、`s_disc`，**全程无任何锁保护**，且除 `s_state` 外甚至连 `volatile` 都没有。
  2. `net_app_wifi_connect()` 360-362 行先调用 `tal_wifi_station_disconnect()`，再设 `s_state = NET_APP_CONNECTING` 并调 `tal_wifi_station_connect()`；`net_app_forget()` 617-618 行调 `tal_wifi_station_disconnect()` 后立刻设 `s_state = NET_APP_IDLE`。由 `disconnect()` 异步触发的 `WFE_DISCONNECTED` 事件（127-138 行）若稍晚到达，会把新发起的 `CONNECTING` 或忘记后的 `IDLE` 冲写成 `NET_APP_FAIL`，并触发多余的 2s 自动重连。
- **用户后果**：切换 Wi-Fi 热点时偶发立刻掉回“连接失败”或反复重连；点击“忘记 Wi-Fi”后状态栏短暂变成 `FAIL`；在 `s_ip` 正被 `snprintf` 改写时 UI 读取可能出现半截 IP 字符串。
- **根因**：以为加一个 `volatile` 就能代替并发控制，未对状态机加锁也未隔离“主动断开”产生的事件。
- **建议**：为 `net_app` 状态字段增加专用互斥锁（保护短临界区），引入连接代数/主动断开标志忽略旧连接产生的 `WFE_DISCONNECTED`，对外提供拷贝快照接口替代裸 `s_ip`/`s_ssid` 指针。
- **信心**：高（逐行核对 `net_app.c` 与 `ui_app.c:142`、`ui_settings.c:566,580`）

---

### [P1] `llm_client` 与 `gateway_client` 未校验凭据/Host 中的 CRLF 存在 HTTP Header 注入；手拼 JSON 漏转义且 `snprintf` 累加可下溢
- **类别**：安全 / 代码缺陷
- **位置**：`llm_client.c:189-214, 593-617, 755-782, 991-996`、`gateway_client.c:202-215, 806-812, 972-984, 1128-1139`
- **现象**：
  1. **HTTP Header 注入**：`llm_save_cfg()` / `gw_cfg_save()` 不拦截 `\r`、`\n` 或空白字符，且请求组装直接将 `cfg.key`、`token`、`ep.host`、`ep.path` 用 `snprintf` 拼进请求行与 `Authorization` / `X-T5-Token` / `Host` 头。若用户从剪贴板或 KV 写入含换行的 token/host，会直接破坏 HTTP 请求头甚至注入伪造头。
  2. **JSON 转义不全与 `snprintf` 下溢**：
     - `llm_client.c:756` 直接拼 `cfg->model` 未做任何 JSON 转义；755-780 行连续 `o += (size_t)snprintf(body + o, cap - o, ...)` 未检查截断，若 `o >= cap` 则 `cap - o` 无符号下溢导致堆越界写。
     - `gateway_client.c:972-981` 的 TTS 文本转义只处理 `"` 和 `\`，未转义 `\n`、`\r`、`\t` 等控制字符（备忘录文本天然常含换行！），一有换行就会发出非法 JSON 被服务端拒绝。
     - `llm_client.c:593-617` 的 `__json_escape` 未转义 `\x01..\x1f` 其余控制字符。
- **用户后果**：含换行的备忘录做 TTS 朗读必报 JSON 解析错误；含引号/换行的模型名或配置项导致请求畸形或堆越界写。
- **根因**：拒绝使用 `cJSON` 序列化请求，且未在配置入口统一做输入白名单校验（对比 `http_dl.c:508-512` 反而做了校验）。
- **建议**：配置保存与端点解析层统一拒绝 `\r`/`\n`/控制字符；所有 JSON 请求体改用 `cJSON` 构造序列化。
- **信心**：高（逐行核对代码）

---

### [P1] `weather_client` 生产代码残留全局 `mbedtls_debug_set_threshold(3)`，且 `weather_pin_text`/`forget_pin` 持 `s_work_lock` 可阻塞 LVGL 最长 50 秒
- **类别**：性能稳定性 / 工程卫生
- **位置**：`weather_client.c:518-519`、`weather_client.c:1286-1320`
- **现象**：
  1. `weather_client.c:519` 在每次天气 TLS 握手时调用 `mbedtls_debug_set_threshold(3);`，且 `app_default.config:9` 打开了 `CONFIG_ENABLE_MBEDTLS_DEBUG=y`。`mbedtls_debug_set_threshold` 修改的是 mbedtls 进程级静态全局阈值，会连带开启全机所有 mbedtls 连接的 3 级详细调试日志。
  2. `weather_pin_text()` 与 `weather_forget_pin()` 直接锁 `s_work_lock`，而 `s_work_lock` 在 `__work_tick()` 中横跨 SNTP（10s）+ DNS + TCP + TLS（12s）+ HTTP（20s）全程持有（作者在 1284 行注释里也承认“最坏 ~45s”）。同时 `weather_pin_text()` 解锁后返回内部数组裸指针，调用方在锁外读取期间仍可能被下次 `__pin_load()` 覆盖。
- **用户后果**：每次天气刷新都在串口狂刷数十~上百行 mbedtls 内部调试日志，拖慢握手并干扰串口日志排查；一旦配置页按设计接入天气指纹查看/重置按钮，在天气正在刷新时点击设置页将直接卡死 UI 界面最长 45~50 秒（叠加前述 TLS 阻塞坑甚至永久冻屏）。
- **根因**：调试代码未清理；用一把粗粒度网络工作锁同时保护内存配置字段，懒得拆分细粒度锁。
- **建议**：移除 `mbedtls_debug_set_threshold(3)` 及 `mbedtls_ssl_conf_dbg`（或由编译期 debug 开关控制）；将 `s_pin_hex` 的读写独立到短粒度 `s_lock` 下并改为快照拷贝出参。
- **信心**：高（逐行核对 `weather_client.c` 与 `app_default.config:9`）

---

### [P1] `tls_lock` 保护范围残缺：未覆盖 3 份独立 `entropy/drbg` 初始化与读写阶段，且与注释定位不符
- **类别**：性能稳定性 / 架构割裂
- **位置**：`tls_lock.h:3-13`、`tls_lock.c:18-58`、`weather_client.c:929-938`、`llm_client.c:926-937`、`gateway_client.c:881-890, 954-963, 1110-1119, 1243-1252`
- **现象**：`tls_lock` 建立的初衷是串行化 mbedtls 握手以防并发踩踏 RNG/entropy 与堆峰。但实际实现中：
  1. `weather_client`、`llm_client`、`gateway_client` 仍各自维护一份静态 `s_entropy` + `s_drbg` + `s_dummy_ca`，且三者在 `mbedtls_ctr_drbg_seed(&s_drbg, mbedtls_entropy_func, &s_entropy, ...)` 阶段（其中 `gateway_client.c` 竟然复制粘贴了 **4 遍**！）**完全没有拿 `tls_handshake_lock()`**；
  2. `mbedtls_ssl_setup()` 和 `mbedtls_ssl_conf_rng()` 也在锁外；
  3. 仅锁住 `mbedtls_ssl_handshake` 循环本身，锁的持有时间跨越网络 I/O（最长 12s，且受前述 `tkl_net_recv` 影响可能永久不释放），而 SDK 自身的 `tuya_tls.c` 与本锁完全无关。
- **用户后果**：开机后天气线程与网关/LLM 线程首次并发初始化熵源时仍无锁竞争硬件随机源 `tal_system_get_random`；同时三个模块各占一份 `entropy`+`drbg`+`dummy_ca` 静态内存且在 12s 握手期间把彼此完全串行卡住。
- **根因**：出了并发崩溃后急着加一把外挂互斥锁“打补丁”，没有把 TLS 初始化/RNG/握手收拢成共享公共层。
- **建议**：将全局唯一的 `entropy/drbg`（或依赖已启用的 `MBEDTLS_THREADING_C` + `MBEDTLS_THREADING_ALT` 验证其线程安全实现）与共享 TLS 连接封装收敛到一个 `t5_tls.c` 公共模块中。
- **信心**：高（已核查 `tuya_tls_config.h:2011, 3353` 与 `tuya_entropy_poll.c`）

---

### [P2] 5 套 HTTP/TLS 客户端完全复制粘贴、零公共抽象，超时/重试/错误码/日志口径四分五裂
- **类别**：架构割裂 / 工程卫生
- **位置**：`gateway_client.c`、`weather_client.c`、`llm_client.c`、`http_dl.c`、`net_app.c`
- **现象**：项目没有使用 SDK 树内自带的 `src/libhttp`（`coreHTTP` / `http_download.h`），也没有抽出一行公共 HTTP/TLS 代码，而是把 `__ep_parse`、`__bio_send`、`__bio_recv`、`__sha256_hex`、`__verify_cb`、`__tls_handshake`、`__net_read`、`__body_read`、`__send_all`、`__read_headers`、`__kv_str` 在 3~4 个文件间整段复制粘贴、各自微调，导致同一个 bug 在一处修了而在其余两三处继续存在。

#### 5 个网络客户端横向对比表

| 维度 | `gateway_client` | `weather_client` | `llm_client` | `http_dl` | `net_app` |
| --- | --- | --- | --- | --- | --- |
| **协议 / TLS** | HTTP + HTTPS (TOFU 哑CA) | HTTPS (TOFU 哑CA) + UDP SNTP | HTTP + HTTPS (TOFU 哑CA) | 仅明文 HTTP | Wi-Fi STA + TCP 探活 |
| **HTTP 实现** | 自研手拼 + 逐字节读头 | 自研手拼 + 逐字节读头 | 自研手拼 + 逐字节读头 | 自研手拼 + 逐字节读头 | 无 HTTP |
| **JSON** | 手拼请求 / cJSON 解析 | cJSON 解析 | 手拼请求 / cJSON 解析 | 无 | 无 |
| **recv 门控** | 明文 200ms select（EOF死循环）；TLS 无门控 | TLS 无门控（SNTP 靠 SO_RCVTIMEO） | 明文 200ms select（EOF死循环）；TLS 无门控 | 200ms select（正确处理 EOF） | `probe_tcp` 非阻塞 select |
| **connect** | 阻塞 `tal_net_connect` | 阻塞 `tal_net_connect` | 阻塞 `tal_net_connect` | 阻塞 `tal_net_connect` | 非阻塞 connect（漏查 `SO_ERROR`） |
| **联网前检查** | **无**（断网硬查 DNS） | 轮询 `net_app_state()` | **无**（断网硬查 DNS） | 查 `net_app_state()` | 状态机源头 |
| **超时口径** | PING 3s / IME 1.5s / TTS 12+20s / ASR **仅12s** | 连 12s / 读 8s / 总 20s / SNTP 5s | 连 12s / 读 8s / 总 90s | 断流 15s / 发送 5s / 总无上限 | 连接超时 30s |
| **重试与退避** | 无重试 | 失败 60s 固定重试 / 成功 30m；SNTP 60s/6h | 无重试 | 无重试 | 指数退避 2/4/8/16/32/60s |
| **线程模型** | 单常驻线程 + 信号量单队列 | 单常驻线程 500ms 轮询 | 单常驻线程 + 信号量单槽 | 单常驻线程 + 信号量单槽 | Wi-Fi 回调 + LVGL tick + 扫描线程 |
| **对外结果交付** | 快照锁（但状态机/gen 坏）+ `ui_notify` | 互斥拷贝快照 + `seq` | **无锁裸指针** `llm_reply()`/`llm_error()` | 互斥拷贝快照 + unseen 标志 | **无锁裸指针** `net_app_ip()`/`ssid()` |
| **返回值口径** | `0 / -1 / -2`（混用自定负数与 `OPRT_*`） | `0 / -1` / `bool` | `OPRT_OK / OPRT_INVALID_PARM / OPRT_COM_ERROR` 与 `0 / -1` 混用 | `OPRT_*` / `bool` | `OPRT_*` / `1/0/<0` / `>=0,-1,-2,-3` |
| **日志前缀** | `gw ...` / `gw tls:` | `weather:` / `weather tls:` / `weather sntp:` | `llm ...` / `llm tls:` | `DL ...` / `dl ...` | `wifi ...` / `net ...` / `kv ...` |
| **缓冲位置** | TTS 700KB + ASR 360KB PSRAM | body 8KB PSRAM | body 4KB PSRAM；reply 1KB SRAM | 8KB PSRAM（未传进 `__do_job`） | 静态数组 SRAM |

- **用户后果**：同样的底层网络问题（如 EOF 死等、TLS 阻塞死锁、`tls_up` 释放、Header 注入）在不同页面表现各异，修完一处另一处照样坏，维护成本成倍放大。
- **根因**：没规划就开工，每次加新功能直接复制上一个 `*_client.c` 魔改。
- **建议**：抽出一层统一的 `t5_http.c/.h`（承载 URL 解析、非阻塞连接、带 select 门控的明文/TLS 传输、标准 HTTP 头/chunked/Content-Length 解析与 TOFU/CA 校验），四个上层客户端只保留业务逻辑。
- **信心**：高（6 个模块全部逐行比对完成）

---

### [P2] 4 份自研 `chunked` 解码器均把非法十六进制行当 `0` 块正常结束，且响应体满 `WEATHER_BODY_CAP` 误报“响应为空”
- **类别**：代码缺陷
- **位置**：`gateway_client.c:561-565`、`weather_client.c:633-638, 993-1012`、`llm_client.c:569-574`、`http_dl.c:751-756`
- **现象**：
  1. 四个客户端解码 chunk size 时都只调 `strtoul(line, NULL, 16)` 而不检查 `endptr`：若收到损坏或错位的非十六进制内容（如 `"ERR"`），`strtoul` 返回 `0`，代码会当成合法的终结块 `0` 正常结束（其中 `http_dl` 还会把半截 `.part` 改名成正式完成文件！）。除 `http_dl` 外其余三处未剥 `;chunk-ext` 扩展，且四处均未校验 chunk 数据后的 `\r\n`。
  2. `weather_client.c:993-1012` 中，若服务端返回的 JSON 长度恰好 ≥ `WEATHER_BODY_CAP - 1`（8191B），`while (bn < WEATHER_BODY_CAP - 1)` 正常退出，不会进 `if (0 == r)` 分支，`got` 保持 `false`，随后 1009 行误报 `"响应为空"`。
- **用户后果**：异常分块流被静默当作“下载成功”落盘损坏文件；Open-Meteo 若未来增加字段使响应超过 8KB，时钟页会反复误报“响应为空”。
- **根因**：手写 HTTP 协议解析漏处理边界条件且四处复制粘贴。
- **建议**：校验 `strtoul(line, &end, 16)` 必须至少消费 1 个十六进制字符（`end != line`）且后续仅允许 `\r`/`;`/空白；`weather_client` 超过容量上限应显式报“响应过大”。
- **信心**：高（逐行核对 4 处实现）

---

### [P2] `net_app` 无条件裁剪 Wi-Fi 密码首尾空格破坏合法密码；`net_app_probe_tcp` 重复声明且 `select` 写就绪未查 `SO_ERROR`
- **类别**：代码缺陷 / 工程卫生
- **位置**：`net_app.c:347-350, 505-508, 654-663`、`net_app.h:87, 140`
- **现象**：
  1. `net_app_wifi_connect()` 与 `net_app_save_cfg()` 对 `pass` 无条件执行 `__trim()` 去掉首尾空格（WPA2/WPA3 标准允许 ASCII 0x20 空格作为密码任意位置字符）。
  2. `net_app_probe_tcp()` 在 `net_app.h` 的第 87 行和第 140 行完全重复声明了两次（且全仓零调用，属死代码）；实现中非阻塞 `connect` 后仅凭 `tal_net_select(..., &wfds, ...)` 返回 `> 0` 就判定连接成功，**未调用 `getsockopt(fd, SOL_SOCKET, SO_ERROR, ...)` 检查异步连接错误**：
```c
// net_app.c:657-661
rt = tal_net_select(fd + 1, NULL, &wfds, NULL, 200);
if (rt > 0) {
    tal_net_close(fd);
    return waited;
}
```
- **用户后果**：密码首尾带空格的 Wi-Fi 热点永远无法连接且无任何提示；若将来启用 `net_app_probe_tcp`，目标端口拒绝连接（RST / `ECONNREFUSED`）也会被误判为“端口可达、耗时 0ms”。
- **根因**：为修软键盘误触空格问题在底层网络库硬裁剪密码（治标伤及合法输入）；复制粘贴导致头文件重复声明。
- **建议**：把防尾随空格提示放在 UI 输入框层而非底层静默修改密码；删除 `net_app.h:140` 重复声明，并在 `net_app_probe_tcp` 中补充 `SO_ERROR` 校验（或移除未用死代码）。
- **信心**：高（逐行核对代码）

---

### [P2] `gateway_client` 缺任务取消能力、ASR 双倍 PSRAM 峰值且 `hdr[192]` 易溢出、`__parse_err` 存在 off-by-one 越界隐患
- **类别**：代码缺陷 / 性能稳定性
- **位置**：`gateway_client.c:713-719`、`gateway_client.c:1010`、`gateway_client.c:1122-1144`、`gateway_client.c:1146`、`gateway_client.c:1726-1729`
- **现象**：
  1. 无单任务取消接口，`gw_client_stop()` 仅将 `s_quit = true` 且永不复位，一旦调用整个网关线程永久停摆。
  2. `__run_asr()` 在 PSRAM 额外分配 `GW_ASR_WAV_MAX + 256`（~360KB）把请求头和整个 WAV 拼成一个连续缓冲再发，叠加调用方 `ui_memo.c` 的 360KB WAV 形成 **720KB 峰值**（其实只需先 `__send_all` 发头，再直接发 WAV 即可省去 360KB 分配与拷贝）；其请求头栈缓冲仅 `char hdr[192]`（1128 行），面对 `ep.path`(96)+`ep.host`(96)+`token`(64)+固定头(~130) 极易超 192B 报“请求头过长”，且 `Host` 头漏了非标准端口，同时 1146 行把建链+上传 360KB+服务端转写+读响应全塞进 12s `GW_CONNECT_TIMEOUT_MS`（未用 20s `GW_TOTAL_TIMEOUT_MS`）。
  3. `__run_tts()` 无论文本多短都先无条件 `tal_psram_malloc(700 * 1024)`，收完后用 `memmove` 整块前移 44 字节剥 WAV 头。
  4. `__parse_err()` 714-717 行中 `char tmp[GW_BODY_MAX]; memcpy(tmp, body, blen); tmp[blen] = '\0';` 未钳制 `blen < GW_BODY_MAX`，若传入 `blen >= GW_BODY_MAX` 会越界写入栈内存。
- **用户后果**：用户切出备忘录/输入法页面无法中断在途 20s 网关任务，阻塞后续 IME/TTS；使用长域名+长 token 调 ASR 直接报“请求头过长”；长录音上传+转写超 12s 即提前超时。
- **根因**：四个 `__run_*` 各自手搓，未复用 `__send_request` 也未控制内存与超时边界。
- **建议**：增加单任务 `gw_cancel()`（用独立 `s_abort` 而非 `s_quit`）；ASR 改为分开发头与流式发 WAV，复用 `__send_request` 并用 `GW_TOTAL_TIMEOUT_MS`；`__parse_err` 限制拷贝上限为 `sizeof(tmp) - 1`。
- **信心**：高（逐行核对代码）

---

### [P2] `weather_client` 坐标白名单接受 `"..."`/`"99999"`、SNTP 忽略 `LI`/`stratum`/`mode` 且使用弱 nonce、cJSON 深递归对 8KB 栈有爆栈风险
- **类别**：代码缺陷 / 安全
- **位置**：`weather_client.c:155-176`、`weather_client.c:328-375`、`weather_client.c:774`；SDK `src/libcjson/cJSON/cJSON.h:137`
- **现象**：
  1. `__coord_ok()` 仅检查字符属于 `[0-9.]` 且长度 1..15，会放行 `"..."`、`"-1.2.3"`、`"99999"` 等无效坐标，导致 Open-Meteo 返回 400 错误且无法回退北京默认坐标。
  2. `__sntp_once()` 发送前取 `nonce = (uint32_t)tal_time_get_posix() + 2208988800U` 且小数部分填 0，未对时前每次开机发出的 nonce 高度可预测；收到响应后未校验 `pkt[0]` 的 `LI != 3`（时钟未同步）、`mode == 4`（server）、`pkt[1]`（`stratum != 0`，排除 Kiss-o'-Death 限流包，KoD 包里 transmit timestamp 为 0 或无效）。
  3. 三个客户端工作线程栈均为 **8KB**（`WEATHER_THREAD_STACK` / `LLM_THREAD_STACK` / `GW_THREAD_STACK`），且线程里嵌套了 `hdr[1280]`/`req[512]`/`c` 等栈变量，而 SDK 的 `cJSON` 默认 `CJSON_NESTING_LIMIT = 1000`。若遇到恶意或异常的深层嵌套 JSON（如 `weather_client` 8KB 响应体可容纳数千层 `[`），递归调用 `parse_value`/`parse_array` 约百余层即可耗尽剩余栈空间导致 Cortex-M33 硬错重启。
- **用户后果**：KV 误存非法坐标格式后天气永久 400 失效；NTP 服务器返回未同步/KoD 包可能引起异常对时或误报；恶意/畸形深层 JSON 响应可导致 RTOS 任务栈溢出崩溃。
- **根因**：简化实现跳过合法性校验，未评估 `cJSON` 默认递归深度与嵌入式 8KB 栈的匹配度。
- **建议**：坐标解析改用 `strtod` 校验 `-90..90` / `-180..180`；SNTP 补随机 nonce（`tal_system_get_random`）并校验 `LI`/`mode`/`stratum`；编译选项降低 `CJSON_NESTING_LIMIT`（如 32）或在解析前做深度预检。
- **信心**：中（代码逻辑确认，深嵌套爆栈需特定恶意响应触发）

---

### [P2] `http_dl` 的 `Content-Disposition` 遇分号参数污染文件名、非 80 端口 `Host` 头缺端口、`.part` 永不清理且忙态判定存在窗口期
- **类别**：代码缺陷 / 交互体验
- **位置**：`http_dl.c:255-260`、`http_dl.c:608-610`、`http_dl.c:688-692`、`http_dl.c:950-957`、`http_dl.c:1005-1014`
- **现象**：
  1. `__name_from_disposition()`（255 行）仅以 `\r`/`\n`/`"` 终止文件名，未以 `;` 终止：当服务器返回不带引号的参数如 `attachment; filename=a.zip; size=100` 时，会把 `; size=100` 拼进落盘文件名（变为 `a.zip;_size=100`）；也不支持 RFC 5987 `filename*=UTF-8''...`。
  2. `__do_job()` 608 行构造 `Host: %s` 仅写 `host` 不带 `:port`，部分按虚拟主机校验 `Host` 头的服务（如反向代理或非 80 端口 Nginx）会拒收。
  3. 每次中断都保留 `.part` 且重下时 `__name_unique()` 自动顺延为 `_1`..`_99`，既不支持断点续传也不提示清理，重复失败 100 次后报“重名次数超限”且占用 TF 卡空间。
  4. `http_dl_start()` 提交时置 `s_job_pending = true` 后唤醒线程，在 worker 跑进 `__st(HTTP_DL_CONNECT, ...)` 之前存在时间窗：此期间 `http_dl_busy()` 返回 `false`（因为 `s_st.state` 还是 `IDLE`/`DONE`），但再调 `http_dl_start()` 又因 `s_job_pending == true` 返回忙；且 `s_job_pending` 读写未在 `s_lock` 内保护。
- **用户后果**：部分 HTTP 服务器下载后文件名带尾部垃圾参数；虚拟主机非 80 端口下载失败；多次中断堆积大量 `.part` 垃圾文件。
- **根因**：按 `python3 -m http.server` 单一行为裁剪实现，缺少完整 HTTP 规范与并发窗口推演。
- **建议**：不带引号的 `filename=` 增加 `;` 终止符；非 80 端口拼 `Host: host:port`；`http_dl_start()` 在 `s_lock` 内原子校验 `s_job_pending` 并立刻置 `HTTP_DL_CONNECT`。
- **信心**：高（逐行核对代码）

---

### [P2] LVGL 线程上存在同步 Flash KV 读写（含键盘每次按键触发的 `gw_ime`）与 Wi-Fi 驱动启停调用
- **类别**：性能稳定性 / 交互体验
- **位置**：见下表完整调用链
- **现象**：逐条追踪全部 6 个模块从 UI/LVGL 线程到网络/驱动/Flash 的调用链如下：

| 入口（LVGL 线程） | 调用链 | 阻塞点与风险 | 结论 |
| --- | --- | --- | --- |
| `ui_app.c:142` `__ui_1s_cb` | `net_app_tick()` → `tal_wifi_station_connect()` → `bk_wifi_sta_set_config()` + `bk_wifi_sta_start()` | Wi-Fi 断线重连周期在 LVGL 线程直接启停 Wi-Fi 驱动 | 中等卡顿风险 |
| `ui_settings.c:566` / `ui_wifi.c:171` | `net_app_wifi_connect()` → `tal_wifi_station_disconnect()` + `tal_wifi_station_connect()` | 同步执行 `bk_wifi_sta_stop` / `bk_wifi_sta_start` | 点击瞬间卡顿 |
| `ui_settings.c:580` | `net_app_forget()` → `tal_kv_get` + `tal_kv_del` + `tal_wifi_station_disconnect()` | Flash LittleFS 擦写 + 停 Wi-Fi 在 LVGL 线程 | 点击瞬间卡顿 |
| `ui_kbd.c:383,783`（高频按键） | `gw_ime()` → `gw_cfg_load()` → `tal_kv_get()` | 每次拼音击键都在 LVGL 线程做一次 Flash KV 解密读取 | 高频 I/O 抖动 |
| `ui_settings.c:724` / `ui_memo.c:402,449` / `ui_chat.c:284` | `gw_ping`/`gw_tts`/`gw_asr`/`llm_send` → `tal_kv_get()` | 提交瞬间在 LVGL 线程读 Flash KV | 轻微卡顿 |
| `ui_settings.c:819` / `ui_chat.c:130` | `gw_forget_pin()` / `llm_forget_pin()` → `tal_kv_del()` | Flash 擦写（另 `gw_forget_pin` 短持 `s_lock`） | 轻微卡顿 |
| 未接 UI 的隐藏炸弹 | `weather_pin_text()` / `weather_forget_pin()` → `tal_mutex_lock(s_work_lock)` | 若从 LVGL 调，与 45~50s 网络请求抢同一把锁 | **严重冻屏炸弹** |
| `ui_app.c:1288`（非 LVGL） | 独立自测线程（已 `lv_vendor_disp_unlock`）→ `ui_weather_selftest()` → `weather_selftest_probe()` | 正确隔离在独立线程 | 安全 |
| 未调用死代码 | `net_app_probe_tcp()` → `tal_net_gethostbyname` + `select` 循环 | 若误从 LVGL 调会阻塞数秒 | 当前未调用 |

- **用户后果**：Wi-Fi 不稳自动重连期间界面周期性掉帧卡顿；云输入法每打一个字母就读一次 Flash KV，拖慢触摸键盘响应；未来接入天气指纹设置将直接冻屏。
- **根因**：把“不阻塞 LVGL”狭义理解成“不直接在 LVGL 调 `recv`”，忽视了 Flash KV 解密读写、Wi-Fi 驱动重启与粗粒度工作锁的阻塞效应。
- **建议**：将 `gw_host`/`gw_token`/`llm_key` 在内存做只读缓存（仅 `save_cfg` 时刷新），避免每次 `gw_ime`/`llm_send` 读 Flash；将 Wi-Fi 重连触发交给独立网络线程；拆分 `weather_client` 指纹锁。
- **信心**：高（已核对全部 UI 调用点及 `tkl_wifi.c:1311-1365`）

---

### [P3] 死代码、资源泄漏尾巴与口径漂移
- **类别**：工程卫生
- **位置**：`llm_client.c:1026, 1045`、`net_app.c:179-184`、`tls_lock.h:3, 12`、`http_dl.c:87-95, 797-802`
- **现象**：
  1. `llm_client.c:1026, 1045` 遗留完全未用的局部变量 `char prefix[24]; (void)prefix;`。
  2. `net_app.c:179-184` 的 Wi-Fi 扫描 worker 创建若中途失败（如线程创建失败但 `s_scan_sem` 已建好），未释放已创建的 `s_scan_lock`/`s_scan_sem` 且不置 `NULL`，后续 `net_app_scan_start()` 看到 `s_scan_sem != NULL` 会放行并永久卡在 `s_scan_state = 1`（扫描中）。
  3. `tls_lock.h:3, 12` 与 `tls_lock.c:3, 6` 注释仍写“weather_client 与 llm_client 共用”，未更新已接入的 `gateway_client`。
  4. `http_dl.c:797-802` 仅在耗时 ≥ 1000ms 时采样速率，小于 1 秒完成的小文件全程 `rate_bps == 0`，且任务结束后未清零 `rate_bps`。
- **用户后果**：扫描初始化异常时界面卡死在“扫描中”；小文件下载进度条速率恒显示 `0 B/s`。
- **根因**：仓促迭代留下的死变量、不对称错误处理与过期注释。
- **建议**：清理死变量、补全 `net_app_init` 扫描失败回滚并将 `s_scan_sem` 置空、更新注释并在下载完成时结算平均速率。
- **信心**：高（逐行核对代码）

---

### 附：代码“补丁痕迹”逐条审计清单

| 位置与补丁标记 | 内容摘要 | 判定：根治 / 绕过 | 评价 |
| --- | --- | --- | --- |
| `weather_client.c:509`、`llm_client.c:412`、`gateway_client.c:416` (`fix(-0x7680)`) | 挂空 `s_dummy_ca` 满足 mbedtls `ca_chain != NULL` 前置检查，靠 `__verify_cb` 清 `*flags = 0` | **绕过** | 虽解决 `-0x7680` 报错，但顺手把 CN/SAN、有效期、公钥算法等校验一并清零，且三份代码各复制了一份 `s_dummy_ca` |
| `http_dl.c:326` (`F1` select 门控) | 针对 BK7258 `tkl_net_recv` 对阻塞 socket 调 `select(NULL)`，在 `recv` 前加 200ms `tal_net_select` | **局部根治** | 在 `http_dl.c` 里逻辑完整（含 EOF 正确返回 0），可惜没抽成公共层 |
| `llm_client.c:496`、`gateway_client.c:496` (`明文分支修复` select 门控) | 给明文分支抄了 200ms select 门控，却故意放过 TLS 分支且把 EOF 保留为 `continue` 死等 | **糟糕的绕过** | TLS 分支照样会永久死锁 `tls_handshake_lock`，明文分支读完 EOF 卡满 1.5s~90s |
| `http_dl.c:100, 156, 195, 258` (`F2`/`G4` 文件名黑名单 + `S1` UTF-8 尾修) | URL `%XX` 解码与 `Content-Disposition` 共用字符黑名单、拦 `.`/`..`、修截断 UTF-8 边界 | **基本根治** | 思路正确且扎实，仅剩不带引号的 `filename=a.zip; size=1` 分号尾巴未截断 |
| `http_dl.h:45` (`G3`) / `http_dl.c:393` (`G1`) / `http_dl.c:696,839` (`G5`) | 改缓冲为任务内现取现还、透传错误码、区分拔卡与卡满 | **半截补丁引入 P0** | G3 把缓冲搬进 `__dl_thread` 却忘传给 `__do_job()`，直接把整个下载功能改坏成 100% 失败 |
| `weather_client.c:9`、`http_dl.c:9` (`僵尸线程教训 while(1) 永不 return`) | 线程函数永不返回，用 `s_quit` 空转替代退出 | **绕过** | 规避了 SDK 线程回收问题，但停止后线程及 8KB 栈永久滞留，且 `gw_client_stop` 无恢复路径 |
| `weather_client.c:84`、`llm_client.c:75` (`tal_thread_create 不接受 NULL handle`) | 增加静态 `s_thrd` 接返回值 | **根治** | 符合 SDK API 契约 |
| `tls_lock.c:33` (`__ensure` 懒初始化) | 启动时 `tls_handshake_lock_init()`，加非线程安全懒建兜底 | **绕过** | 保护面漏掉 `entropy/drbg` 初始化与读写阶段，注释过度乐观 |
| `weather_client.c:519` (`mbedtls_debug_set_threshold(3)`) | 排查 `-0x7680` 时打开的 mbedtls 调试阈值 | **调试残留** | 忘删，全局污染全设备所有 TLS 连接日志 |
| `net_app.c:299, 345` (`__trim` 裁剪密码首尾空格) | 绕过触摸键盘易误敲尾空格导致 Wi-Fi 认证失败 | **绕过** | 应修键盘或 UI 提示，在网络底层静默裁密码导致合法含空格密码永久失效 |

---

## 2. 系统性反模式

1. **“写完能编就交差”——完全缺乏基本路径实测，造成多个 100% 必现的 P0 死胎功能**
   - 例证 1：`gateway_client.c:1509,1526,1548,1579` 四个入口全部传 `token=NULL` 给要求 `token!=NULL` 的 `gw_cfg_load()`，整条网关链路连一次入队都过不去。
   - 例证 2：`gateway_client.c` 里 `gw_ping()` 漏调 `__gw_post()`、工作线程永不把 `s_state` 置回 `DONE`/`ERROR`、`s_job_gen` 永不赋值、GET 漏算 `\r\n`、`//v1/*` 双斜杠，说明 `gateway_client` 从未在板子或桩服务上真正跑过一遍。
   - 例证 3：`http_dl.c:566,768,877` 重构缓冲时忘把 `buf` 传给 `__do_job()` 致 100% 空指针读失败，且 `__url_parse()` 对所有 `:port/path` URL 100% 拒收。

2. **无抽象复制粘贴，修一处漏三处，旧 Bug 在新模块里不断“复活”**
   - 例证 1：TOFU + 哑 CA + `__bio_recv` + `__body_read` + `__read_headers` 在 `llm_client.c` → `weather_client.c` → `gateway_client.c` 连抄三遍，总计重复上千行。
   - 例证 2：`weather_client.c` 专门修了 `tls_up` 门控 `close_notify` 和初始化失败锁回滚，但 `llm_client.c` 和后来抄写的 `gateway_client.c` 仍保留了握手失败调 `close_notify` 的缺陷，甚至 `gateway_client.c:1462` 回滚还写成了 `tal_mutex_release(s_sem)`。
   - 例证 3：`http_dl.c` 修好了明文 `select` 门控 + `recv==0` 返回 EOF，但 `llm_client.c` 与 `gateway_client.c` 的明文门控又把 EOF 写回死循环，且全部 3 个 TLS 模块的 `__bio_recv` 都漏修。

3. **靠注释自我安慰代替真实契约与并发保护**
   - 例证 1：`gateway_client.c:11-14` 注释声称“调用方保证 WAV 缓冲在后台消费前不释放”，而 `ui_memo.c:403` 注释声称“`gw_asr` 已同步拷进自身 PSRAM，本缓冲可还”，两边注释写得都很自信，合起来是 100% 必然 UAF。
   - 例证 2：`llm_client.c:500` 注释声称“TLS 分支走 mbedtls 自身的超时语义，不动”，实际 `mbedtls_ssl_set_bio` 传的 `f_recv_timeout` 是 `NULL`，底层仍是无限阻塞的 `tkl_net_recv`。
   - 例证 3：`net_app.c:19` 注释写“统一加 volatile”却只给 `s_state` 加了 `volatile`，且对 `s_ip`/`s_backoff_ms`/`s_next_ms` 等多变量状态机完全无锁保护；`weather_client.c:1284` 注释明知 `weather_pin_text` 会阻塞 45s 却甩锅给“UI 侧在空闲时机调用”。

4. **手拼 JSON / HTTP 协议而放着树内现成库不用**
   - 例证 1：`gateway_client.c:1265` 手拼 IME JSON 拼出 `,""` 非法双引号加 `sizeof(body) - o` 下溢。
   - 例证 2：`gateway_client.c:972-983` 手拼 TTS JSON 漏转义 `\n`/`\r` 且 128B 缓冲不够放 157B 负载。
   - 例证 3：`llm_client.c:755-782` 手拼对话 JSON 漏转义 `cfg->model` 且 `snprintf` 连续累加无截断防下溢检查。

---

## 3. 做得对的地方

1. **线程不直接碰 LVGL 的大方向基本守住**：`weather_client`、`http_dl`、`gateway_client`、`llm_client` 均将网络耗时操作放入独立 PSRAM 栈（8KB）后台工作线程，不在工作线程直接操作 LVGL 对象；自测探针 `weather_selftest_probe` 在 `ui_app.c:1288` 正确地放在了 `lv_vendor_disp_unlock()` 之后的独立线程里。
2. **PSRAM 内存分级意识明确**：大缓冲（`weather` 8KB body、`llm` 4KB body、`http_dl` 8KB 缓冲、`gateway` 360KB/700KB 音视频缓冲及所有网络线程 8KB 栈）都走 `tal_psram_malloc` / `psram_mode = 1`，避免挤爆紧缺的内部 SRAM。
3. **`http_dl` 的文件名安全清洗（F2/G4/S1）设计扎实**：对 URL `%XX` 解码前后的字符统一走黑名单拦截 `/ \ : * ? " < > |` 与控制字符，单独拦截 `.` / `..`，并且实现了正确的 UTF-8 尾部多字节序列边界修复（不会误删完整汉字末字节）。
4. **`weather_client` 的核心主链路完整度最高**：唯一做到了 `tls_up` 门控 `close_notify`、无条件 `ssl_free`/`config_free` 防握手失败泄漏 20KB 内部堆、init 失败逐级回滚释放锁、SNTP 源 IP+端口+originate 校验以及 `s_data` 整体互斥快照拷贝；且无硬编码 API Key（Open-Meteo 免费源）。
5. **安全底线意识**：整层均为纯出站客户端，无任何监听端口；凭据不直接打印进 `PR_NOTICE` 日志，落盘走 `tal_kv`（而非明文文件）。

---

## 4. 未覆盖 / 需真机验证的疑点

1. **BK7258 lwIP 阻塞 `tal_net_connect()` 的实际超时表现**：4 个 HTTP/TLS 客户端均使用阻塞 `tal_net_connect()`，虽前置了 `tal_net_set_timeout(..., TRANS_SEND)`，但在 lwIP 中 `SO_SNDTIMEO` 通常不控制 TCP SYN 建链超时，真机面对黑洞 IP 可能阻塞 15~75 秒以上（远超 `GW_IME_TIMEOUT_MS` 1.5s 与 `GW_PING_TIMEOUT_MS` 3s），需真机抓时间点验证并统一改非阻塞 `connect + select`。
2. **`MBEDTLS_THREADING_C` / `MBEDTLS_THREADING_ALT` 的平台锁实现**：`tuya_tls_config.h:2011, 3353` 显示已启用 mbedtls 线程安全宏，需确认平台层是否已为 `mbedtls_threading_set_alt` 注册互斥锁以及 `tal_system_get_random` 在 BK7258 硬件 TRNG 上是否本身线程安全——这决定了 `tls_lock` 是否还有存在必要或只需控制并发峰值堆内存。
3. **`tal_net_recvfrom` 在未 `bind` 的 UDP socket 上的行为**：`weather_client.c:310-339` 直接 `sendto` 后 `recvfrom`，主流 lwIP 会在 `sendto` 时自动分配临时端口，需确认 BK7258 适配层无特殊限制；另外 `ntp.aliyun.com` 在不同运营商网络下是否全部严格回带 8 字节 `originate` 时间戳需真机确认。
4. **4 个常驻网络线程 + Wi-Fi 扫描线程的 PSRAM 栈水位**：`weather_cli`、`llm_cli`、`gw_cli`、`http_dl` 均为 8KB PSRAM 栈，但 `cJSON_Parse` + `mbedtls_ssl_handshake` + 大局部变量（如 `hdr[1280]`/`hdr[1536]`、`line[600]`、`body[GW_BODY_MAX]`）叠加后的真实高水位需在真机用 `uxTaskGetStackHighWaterMark` 实测。
5. **范围外疑点（交由其他审计员跟进）**：
   - `ui_memo.c:402-404` 存在与 `gateway_client.c` 对冲的 UAF，且 `ui_memo.c:806` 传 `gen = 0`、`ui_kbd.c:385` 自维护 `s_ime_gen`，两页需随 `gateway_client` 同步改造。
   - `tuya_main.c` 与 `app_default.config:9` 生产配置开启了 `CONFIG_ENABLE_MBEDTLS_DEBUG=y`，增加了 Flash 体积和日志开销。

---

## 5. 给总审的最重要结论

1. **两个核心网络模块在当前仓库状态下 100% 不可用**：`gateway_client` 因 `gw_cfg_load(..., NULL, 0)` 必返 `-2` 叠加 `gw_ping` 漏 post、状态机永不离 `GW_BUSY`、`s_job_gen` 恒 0、双斜杠 `//v1/*`、GET 缺头尾空行、IME 非法 JSON 和 `gw_asr` 必然 UAF，处于彻底瘫痪状态；`http_dl` 因 `__dl_thread` 漏传 8KB 缓冲（收体传 `NULL`）和 `__url_parse` 端口截断错误，同样 100% 无法完成任何下载。
2. **全部 3 个 TLS 客户端存在系统级死锁隐患**：BK7258 `tkl_net_recv` 对阻塞 socket 执行无超时 `select(NULL)`，而 `weather_client`/`llm_client`/`gateway_client` 的 TLS `__bio_recv` 均直接调用阻塞 `tal_net_recv` 且未设 `f_recv_timeout`——一旦弱网半开连接发生在握手期，将永久死锁全局 `tls_handshake_lock`，拖垮整机所有 HTTPS 功能。
3. **明文 HTTP 分支与并发安全漏洞普遍存在**：`llm_client` 和 `gateway_client` 的明文分支把 TCP EOF 当超时空转（最高白卡 90s/20s）；`net_app` 状态机与 `llm_reply()`/`gw_pin_text()` 存在无锁跨线程读写；`llm_client` 和 `gateway_client` 允许 CRLF 注入 HTTP 头且手拼 JSON 存在漏转义与栈/堆下溢。
4. **TLS 安全模型与 KV 加密流于表面**：三个 HTTPS 客户端靠“哑 CA + `*flags = 0`”清空了全部 X.509 校验（含主机名与过期时间），叠加 `net_app.c` 中明文硬编码的全机 KV AES 密钥，且 `weather_client` 在生产代码中残留 `mbedtls_debug_set_threshold(3)` 全局污染全机 TLS 日志。
5. **根本病因是“复制粘贴 + 零公共层 + 编译即交付”**：5 个网络客户端放着 SDK `libhttp` 不用却各自手抄上千行重复骨架，修完一个模块从未回灌其余模块，也从未走完一次真实联调，建议立即收敛为单一公共 `t5_http`/`t5_tls` 传输层并全面改用 `cJSON` 序列化后再逐一修复上层业务。
