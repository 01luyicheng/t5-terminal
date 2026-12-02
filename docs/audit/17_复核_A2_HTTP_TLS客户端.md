# 复核报告：A2 HTTP/TLS 客户端层（02）

## 0. 复核范围与方法

- **复核对象**：`docs/audit/02_HTTP_TLS客户端层.md` 的全部 P0（7 条）与 P1（9 条），共 16 条。
- **取证基准**：一律以真实构建源 `/home/luyicheng/Documents/projects/t5-board/src/TuyaOpen/apps/t5_terminal/src/` 为准。已逐一 `diff` 核对：`gateway_client.c/.h`、`http_dl.c`、`llm_client.c`、`weather_client.c`、`net_app.c`、`tls_lock.c`、`ui_memo.c`、`ui_kbd.c`、`ui_settings.c` 与 git 镜像 `src/t5_terminal/` **完全一致**（4 个已知差异文件不涉及本层），故本层结论不受镜像漂移影响。
- **自己读过的证据**（不采信 02 的转述）：
  - 应用层：`gateway_client.c` 全 1729 行逐行；`http_dl.c` 300-960；`llm_client.c` 180-520、590-1130、1160-1257；`weather_client.c` 395-565、1240-1320；`net_app.c` 1-180、300-680；`tls_lock.c` 全文；`ui_memo.c` 370-460、760-850；`ui_kbd.c` 40-60、330-440、750-870；`ui_settings.c` 700-846、1015-1048。
  - SDK/平台层：`src/tal_network/src/tal_network.c`（`tal_net_recv` 入参校验）、`platform/T5AI/tuyaos/tuyaos_adapter/src/system/tkl_network.c`（`tkl_net_recv`/`tkl_net_set_timeout`/`tkl_net_socket_create`、`tkl_mutex_release`/`tkl_semaphore_release` 在 `tkl_mutex.c`/`tkl_semaphore.c`）、`src/libtls/mbedtls-3.1.0/library/ssl_tls.c`（CA_CHAIN_REQUIRED、`ssl_parse_certificate_verify`）、`ssl_msg.c`（`mbedtls_ssl_close_notify`）、`x509_crt.c`（`x509_crt_merge_flags_with_cb`）、`src/tal_kv/src/tal_kv.c`（init/encrypt）、`src/libtls/port/tuya_tls_config.h`、`compile_commands.json`（确认 libhttp/mbedtls 实际编译范围）。
  - 服务端契约：`gateway/app/main.py`（路由 `/v1/ping`、`/v1/tts`、`/v1/asr`、`/v1/ime`，`_read_json` 吞异常、`_err()` 用 HTTP 200 带 `code`）、`gateway/app/engines/ime_engine.py`（`partial` 为 `list[str]`）、`docker-compose.yml`（8443 单端口、无 TLS 终结）。
  - 历史证据：`git -C src/t5_terminal log --stat` 与 `README.md`、`docs/manual_test_plan.md`；`git status` 确认 `gateway_client.c/.h`、`ui_ime.c` 至今 **未被 git 跟踪**（v0.13 未提交工作区）。
- **边界**：板子离线，本节所有"需真机/需抓包"的点均显式标注；未做构建、烧录、串口、联网。未修改仓库任何已有文件。
- **去重**：与 13_Gateway服务端、11_安全、08_架构与割裂感总审、07_UI页面_内容仪表会话类、05_UI框架与基础设施交叉比对（只做去重与佐证，不复核这些报告本身）。

---

## 1. 逐条判决表

| 编号 | 原级别 | 原标题（缩写） | 判决 | 复核后级别 | 一句话理由 | 去重合并到 |
|---|---|---|---|---|---|---|
| 02-P0-1 | P0 | `gw_cfg_load(...,NULL,0)` 必返 -2，四个提交入口全死 | ✅ 确认 | P0 | 190 行 `token==NULL` 直接 `return -1`，1509/1526/1548/1579 四处全传 `NULL`，与配置无关、先于一切逻辑 | 独立（02 主） |
| 02-P0-2 | P0 | `gw_ping` 漏 post + 状态机永不离 BUSY + `s_job_gen` 恒 0 | ✅ 确认 | P0 | 三处均逐行确认；补正：ASR 取数因 `s_asr_gen==0==gen` 反而"侥幸可用"，受害的是 TTS/IME | 13 佐证（13 的 `s_job_gen` P1）、07 佐证（其 ASR 结论相反，见 §4.1） |
| 02-P0-3 | P0 | `gw_asr` 与 `ui_memo` 必然 360KB PSRAM UAF | ✅ 确认 | **P1（降级）** | 所有权契约确凿对冲，但当前 `gw_asr` 在 `gw_cfg_load` 处先返 -2，指针从未保存；属"修完 P0-1 即 100% 触发"的潜伏 P0 | 07 佐证（07 另列 P0）；与 02-P0-1 同批修 |
| 02-P0-4 | P0 | `http_dl` 8KB 缓冲未传入 `__do_job`，收体传 NULL | ✅ 确认 | P0 | 869-887 分配后丢弃，`__do_job` 566 行自有 `buf=NULL` 并在 768 行使用；任何 200 响应都在收体第一步失败 | 独立 |
| 02-P0-5 | P0 | `http_dl` 端口长度用 `strlen`，`:port/path` 100% 拒收 | ✅ 确认 | P0 | 522 行 `strlen(colon+1)` 把路径算进端口，>=8 返 -5、短路径返 -7；文档主场景 `:8000/xxx` 必拒 | 独立 |
| 02-P0-6 | P0 | `//v1/*` 双斜杠 + GET 缺头尾空行 + IME JSON 非法（含栈下溢） | 🔶 部分成立 | P0 | 前三项确认（13 已实测 404）；"IME 长上下文栈下溢"**不成立**：容量宏上限使 `o` 最大约 220 < 512 | 13 佐证（双斜杠 P0）；栈下溢为误判 |
| 02-P0-7 | P0 | TLS `__bio_recv` 无超时 → 永久死锁 `tls_handshake_lock` | ✅ 确认 | **P1（降级）** | 机制与 SDK 实现完全确认；但需"半开连接/对端静默"条件，非"必然"，且只拖死 3 个 TLS 客户端（明文 http_dl/ssh/vnc、LVGL 不受影响） | 08 佐证（案例 4/5） |
| 02-P1-1 | P1 | llm/gateway 明文分支把 TCP EOF 当超时空转 | ✅ 确认 | P1 | `llm_client.c:521-526`、`gateway_client.c:518-522` 逐字确认；gateway 每次明文请求必空转到 deadline（可传数据），llm 无 `[DONE]` 时 90s 后丢结果 | 08 佐证（案例 5） |
| 02-P1-2 | P1 | 哑 CA + `*flags=0` 清空全部 X.509 校验 + 无锁指纹 + 硬编码 KV 密钥 | 🔶 部分成立 | P1 | CA 清零与 KV 密钥确认（11 已在固件 bin 复现常量）；"无锁"属实但 `forget_pin` 漏清无实际后果（下次 `__pin_load` 重置） | 11 主/合并（11 的 P1 密钥 + P2 TOFU） |
| 02-P1-3 | P1 | 与服务端契约脱节：`partial` 类型、ping 能力位、TTS 60 字节 | 🔶 部分成立 | P1 | `partial` 为 list、ping 丢响应体均确认；TTS "60 字节"上限确认；但"接近 60 字节即截断 body"、"静默拒绝"两处描述不准确 | 13 佐证（partial/能力位/TTS 截断） |
| 02-P1-4 | P1 | 握手失败对未建立 SSL 调 `close_notify` + 误释放同步句柄 | 🔶 部分成立 | **P2（降级）** | `close_notify` 有 NULL 保护且非 HANDSHAKE_OVER 时是 no-op；`tal_mutex_release(sem)` 在本平台同样落到 `vSemaphoreDelete`，无 UB；只有 llm init 失败泄漏成立 | 独立 |
| 02-P1-5 | P1 | llm 无锁裸指针 + SSE 600B 丢行 + 1024 字节硬截断 | 🔶 部分成立 | **P2（降级）** | 三项代码事实均属实，但后果限于显示撕裂/既定上限（1024 是设计值，错在文案"字"）；无内存破坏 | 独立 |
| 02-P1-6 | P1 | `net_app` 三方无锁读写状态机 + 忘记/重连竞态 | ✅ 确认 | **P2（降级）** | 无锁与异步 `WFE_DISCONNECTED` 竞态确认；32 位对齐写原子，后果为短暂状态抖动/多余重连，数秒自愈 | 独立（05/09 仅零散提及） |
| 02-P1-7 | P1 | 凭据/Host CRLF 注入 + 手拼 JSON 漏转义 + `snprintf` 下溢 | 🔶 部分成立 | **P2（降级）** | CRLF 在设备侧**不可达**（全部相关输入是 one-line textarea，LVGL 过滤 `\n/\r`，无剪贴板）；"下溢堆越界写"不成立，真实后果是越界**读**发送 | 11 同题但定级 P3 |
| 02-P1-8 | P1 | `mbedtls_debug_set_threshold(3)` + `weather_pin_text` 阻塞 LVGL | 🔶 部分成立 | **P2（降级）** | 调试残留确认；但"全局污染全机 TLS 日志"错误（只有 weather 设了 `conf_dbg`），且两个 pin API 当前零调用，冻屏是假设 | 11 同题定级 P2 |
| 02-P1-9 | P1 | `tls_lock` 未覆盖 entropy/drbg 初始化与读写阶段 | ✅ 确认 | **P2（降级）** | 代码事实全对；但"竞争硬件随机源"无证据（mbedtls 线程锁已由 key_app 注册），实际后果只是串行化，非功能错误 | 08 佐证（案例 4 隐患） |

---

## 2. 判决为 🔶 / ❌ 的条目详述

> 本轮 **无整条 ❌**（没有凭空捏造的发现）；但有 3 条子命题被判为 ❌，均在下列条目中点名。编号沿用 02。

### 2.1 02-P0-6（🔶）：三项协议/拼装错误确认，"IME 栈下溢"是误判

**原说法**：`__ep_parse` 默认 `/` 导致 `//v1/*`；GET 分支漏 `hlen += 2`；IME `ctx` 拼出 `,""` 且 `sizeof(body) - o` 无符号下溢导致栈缓冲区溢出。

**读到的代码**：
- 双斜杠：`gateway_client.c:270-272` 设 `ep->path[0]='/'`；`806-809` 拼 `"%s %s%s"`（method / `ep->path` / `path`），传入 `"/v1/ping"` → `GET //v1/ping`。`1131-1135` 的 ASR 独立拼装 `POST %s/v1/asr` 同病。服务端 `gateway/app/main.py:52` 只注册 `/v1/ping`；13 报告已用 ASGI scope 实测 `path='//v1/ping'` → 404，可信。
- GET 缺空行：`821-823` 把 `"\r\n"` 写进 `hdr+hlen`，但**没有 `hlen += 2`**，`825` 只发送 `hlen` 字节。此前格式串以 `Connection: close\r\n` 结尾，故请求头确实没有终止空行。仅影响无体请求（即 `ping`）。
- IME JSON：`1265-1266` 中 `(i > 0) ? ",\"" : ""` 与 `\"%s\"` 叠加，i=1 时产出 `,""bar""`。`s_ime_ctx_n` 由 `ui_kbd.c:338-346` 累积（上限 8），用户在同一键盘会话里上屏 ≥2 个词后，后续所有 IME 请求体都是非法 JSON；服务端 `main.py:_read_json` 捕获异常返回 `{}`，于是 `py=""`、候选为空——是**静默失效**而非 400。
- 栈下溢：`body` 为 `char body[GW_BODY_MAX]`（512B，`1220`）。但 `GW_IME_PY_MAX=40`、`GW_IME_CTX_MAX=8`、`GW_IME_WORD_MAX=16`（`gateway_client.h:44-47`），每项最多 `,"…"` ≈19B。最坏 `o ≈ 18+40+8*19 = 210`，再加收尾 10B 也不到 220。第 1262 行的 `if (o >= sizeof(body)-2) break` 永远成立不了；`sizeof(body)-o` 恒为正。**该 P0 子项（栈越界写崩溃）不成立**。

**修正后的准确说法**：`//v1/*`（让四接口全 404）、ping 缺终止空行（让 ping 必超时）、IME `ctx≥2` 产非法 JSON（让 IME 静默失效）三者独立成立，足以支撑本条 P0；"长上下文栈溢出"删除。另需注意：一旦修好 02-P0-1，IME 会先撞上 05 号报告的 P0（`ui_kbd.c:383/783` 把 `char[8][16]` 强转 `const char *const *` 传给 `gw_ime`，见 §7.2），比非法 JSON 更早触发。

---

### 2.2 02-P1-2（🔶）：CA 清零与 KV 密钥成立，"无锁/漏清"无实际后果

**原说法**：三客户端哑 CA + `*flags=0` 清空全部 X.509 校验；`gw_forget_pin` 持锁而 `__pin_load`/`__verify_cb` 不持锁；`llm_forget_pin` 漏清 `s_pin_hex`；KV AES 密钥硬编码。

**读到的代码与语义**：
- mbedtls 3.1.0 的校验回调在 `x509_crt.c:3062-3080`（`x509_crt_merge_flags_with_cb`）里**逐证书**调用，传入的正是该证书算出的 `cur_flags`；回调返回后 `*flags |= cur_flags`。主机名不匹配（`x509_crt_verify_name`）与有效期（`x509_crt_check_cert_time`）都落在同一组 flags 里，因此 `__verify_cb` 里的 `*flags = 0`（`weather_client.c:450`、`llm_client.c:338`、`gateway_client.c:352`）确实等于**忽略链信任、CN/SAN、有效期、公钥算法**。哑 CA 只为满足 `ssl_tls.c:2284-2288` 的 `have_ca_chain == 0 && VERIFY_REQUIRED` 检查（`have_ca_chain` 只看指针非 NULL），前提成立。
- 但**不能理解为"全部证书检查都关了"**：`ssl_parse_certificate_verify` 在回调之后还有两项不可清零的二级检查——EC 曲线强度（`ssl_tls.c:2246-2261`）与证书用途/EKU（`mbedtls_ssl_check_cert_usage`），失败仍会让握手失败。
- `gw_forget_pin`（`gateway_client.c:235-251`）确实持 `s_lock`，而 `__pin_load`（379-402）/`__verify_cb`（346-377）不持；这是真实的不对称。但 `llm_forget_pin`（`llm_client.c:239-244`）"漏清 `s_pin_hex`"**没有实际后果**：每次请求 `__job_run:924` 都会先 `__pin_load()`，它无条件 `s_pin_hex[0]='\0'` 并把 `s_pin_mismatch=false`，所以忘记后下一次请求必然回到 TOFU 首连态。
- KV 密钥：`net_app.c:15-16` 宏 → `74` 行 `tal_kv_init(.seed, .key)`；`tal_kv.c:238-242` 对 seed/key 各做 SHA-256 取 16B，`kv_encrypt`（169-183）用 **seed 派生值当固定 IV**、key 派生值当 AES-128 密钥。11 号报告还从固件 bin 里 strings 出了这两个常量，可互证。

**修正后的准确说法**：保留"主机名/有效期/链信任全部被清零，只靠 TOFU 指纹"和"KV 密钥+固定 IV 是混淆级、物理接触即可全解"两条；删除"忘记指纹后内存态残留"的暗示。`gw_pin_text` 无任何调用、`llm_pin_text` 仅在 AI 配置弹窗显示，故"开机看不到已固定指纹"只影响 llm 弹窗的展示文案，不是安全后果。

---

### 2.3 02-P1-3（🔶）：两条契约错误确认，TTS 截断条件写错

**原说法**：`partial` 类型不匹配；ping 不解析能力位；TTS `GW_TTS_TEXT_MAX=60` 被当 60 字，且 `body[128]` 对接近 60 字节文本就会截断。

**读到的代码**：
- `ime_engine.py:147` 返回 `partials: list[str]`；`gateway_client.c:1336` 用 `cJSON_IsString(partial)`，永远走 else 置空。确认。
- `/v1/ping`（`main.py:52-64`）返回 `code=0,data.tts/asr/ime`；`__run_ping`（`855-921`）只取状态码，`200` 即 `s_last_ok_ms=now`，响应体不读。确认。
- `GW_TTS_TEXT_MAX=60` 是**字节**，而 `gateway_client.h:41` 的注释"约 15s ≈ 480KB < 700KB"是按 **60 个汉字**估的（16k/16bit/mono ≈32KB/s，480KB≈15s；60 汉字按 4~5 字/s 也正好 12~15s）。宏按字节实现后，中文只能放 20 字（约 4~5s 音频）。`ui_memo.c:418` 注释写"前 60 字"，`gw_tts` 用 `strlen(text) > 60` 拒绝；`ui_memo.c:459` 的提示是"文本过长或网关忙"（**不是静默**，但文案误导）。
- 但 `body[GW_TTS_TEXT_MAX*2+8]`=128B：无转义时 60B 文本 + 35B 固定包装 = 95B，**不截断**；只有文本里 `"`/`\` 占比很高、`esc` 超过约 93B 时才会截。报告"接近 60 字节的文本会被截断"不成立。

**修正后的准确说法**：IME `partial` 恒空（提示栏功能死亡）、ping 不解析能力位（`gw_available` 只看 ping 成功）、TTS 上限实为 60 字节（20 汉字）且错误文案不对，三条保留；"body 128B 对常见文本截断"改为"仅在大量引号/反斜杠时截断"，严重度由"必现"降为"边界"。

---

### 2.4 02-P1-4（🔶）：clean_notify 与句柄误释放都不会崩

**原说法**：握手失败仍对未就绪 SSL 调 `mbedtls_ssl_close_notify`，可能空指针崩溃；`tal_mutex_release(s_sem)` 触发未定义行为/RTOS 断言；llm init 失败泄漏。

**读到的代码**：
- `mbedtls_ssl_close_notify`（`src/libtls/mbedtls-3.1.0/library/ssl_msg.c:5431-5459`）第一句就是 `if (ssl == NULL || ssl->conf == NULL) return MBEDTLS_ERR_SSL_BAD_INPUT_DATA;`，随后 `if (ssl->state == MBEDTLS_SSL_HANDSHAKE_OVER)` 才真正发 alert，否则直接 `return 0`。所以握手失败/未 setup 时调用是**安全 no-op**，不会空指针崩溃，也不会写坏状态。
- `tkl_mutex_release`（`tkl_mutex.c:149-158`）与 `tkl_semaphore_release`（`tkl_semaphore.c:131-140`）在本平台**都只做** `if(!handle) return; vSemaphoreDelete(handle);`。FreeRTOS 的互斥量/计数信号量句柄同为 `SemaphoreHandle_t`，`vSemaphoreDelete` 对两者都合法。`gateway_client.c:1462` 传错 API 仍是代码味道，但不是 UB，不会断言。
- llm 的 `__ensure_inited`（`llm_client.c:1167-1183`）在 sem/thread 创建失败时不释放已建的 `s_lock`，且 `s_inited` 仍为 false，下次重试再建一份 → 确为泄漏。gateway 的对应路径（`1444-1466`）反而做了回滚。

**修正后的准确说法**：唯一实质缺陷是 llm 初始化失败路径的资源回滚缺失，且触发条件是信号量/线程创建失败（内存耗尽级事件），概率低、影响为一次句柄泄漏。`tls_up` 硬编码 true 只是没必要的调用，不是崩溃源。级别 P2。

---

### 2.5 02-P1-5（🔶）：三项事实成立，但无内存安全问题

**原说法**：`llm_reply()` 无锁返回裸指针（UI 流式渲染撕裂）；SSE `line[600]` 超长丢弃；`__reply_append` 1024 字节硬截断且文案写"1024 字"。

**读到的代码**：
- `llm_reply`（`1229-1232`）直接 `return s_reply;`；`ui_chat.c:327-345` 在 `LLM_BUSY` 期间每 100ms `lv_label_set_text(s_stream_lbl, r)`。写侧 `__reply_append`（`622-641`）持 `s_lock` 且先 `memcpy` 后补 `'\0'`。读侧无锁 → 读者可能在 `memcpy` 过程中读到"新字节已写、终止符未写"的中间态，`strlen` 会越过当前新增段直到静态数组里原有的 0。**不会越界写，也不会越界读超过数组**，最坏是显示一帧残缺 UTF-8。确认是数据竞争，但后果是渲染层。
- `line[600]`（895）与 `ln=0`（1100-1104）确认：单行 ≥599B 时前半截丢失，后半截当新行。OpenAI 兼容流通常每行很短，但确有服务端一次推长 delta 的情况。
- `LLM_REPLY_MAX=1024`（`llm_client.h:23`），`add = 1024 - cur` 按字节截，可能切断汉字；`1138` 文案"回复超过 1024 字已截断"（实际约 341 汉字）。上限本身是设计值，错的是文案与截断边界。

**修正后的准确说法**：保留三条代码事实，但定性为"显示/健壮性缺陷"，不构成内存破坏，降 P2。

---

### 2.6 02-P1-7（🔶）：CRLF 在设备 UI 上不可达；下溢方向写反

**原说法**：token/host/key 可含 CRLF 造成 HTTP 头注入；`llm_client.c:755-780` 连续 `snprintf` 不检查截断，`o>=cap` 时 `cap-o` 下溢导致**堆越界写**。

**读到的代码**：
- 所有相关输入都来自 one-line 输入框：`ui_settings.c:1027-1037`（网关 host/token）、`ui_chat.c:101`/`467`（key/host/model/对话输入）均 `lv_textarea_set_one_line(true)`。LVGL 9 在 `lv_textarea_add_char` 里显式过滤：`if(ta->one_line && (c=='\n'||c=='\r')) return;`（`src/liblvgl/v9/lvgl/src/widgets/textarea/lv_textarea.c:108-111`）。键盘的 ENTER 虽然会 `lv_textarea_add_text(s_ta,"\n")`（`ui_kbd.c:858-861`），但会被 one-line 过滤掉。设备无剪贴板/无文件导入配置（`ext.conf` 只填 wifi/vnc）。⇒ **当前交付形态下 CRLF 注入不可达**，只有在"KV 被其它手段写入脏值"时才成立。
- 真正可达的是"模型名里敲一个双引号"：`__build_body`（`755-756`）把 `cfg->model` 原样塞进 JSON，符号键盘可以输入 `"`，服务端 `_read_json` 会解析失败返回 `{}` → 表现为对话空回复。同理 TTS 的 `esc` 只转义 `"`/`\`（`gateway_client.c:975-981`），源文本是 ASR 转写文件，若服务端返回含换行的文本，JSON 会非法。
- 下溢方向：`__build_body` 的历史循环有 `o + LLM_TURN_MAX*2 + 64 < cap` 守卫，循环退出时 `o < cap-504`。**唯一无守卫的是循环之后的最后一句** `snprintf(body+o, cap-o, ",{...user...}]}", esc)`（780），它写完后函数即返回，不存在"下一轮 `cap-o` 下溢再写"的机会。若 `o` 越界，只是 `blen` 大于 4096，随后 `__send_all(&c, body, blen)` 会**多读**一段 PSRAM 相邻内容发给服务端（数据外泄/报文畸形），**不会越界写**。且要触发需连续 3 轮上下文都接近 220B 且大量转义，实际很难满足。

**修正后的准确说法**：CRLF 注入降为"防御纵深缺失，当前不可达"；"堆越界写"改为"理论上可造成堆越界**读**并外发"。可达的实缺陷是 model/文本未做完整 JSON 转义。降 P2（与 11 号的 P3 定级接近）。

---

### 2.7 02-P1-8（🔶）：阈值是全局的，但只有 weather 会真正输出

**原说法**：`mbedtls_debug_set_threshold(3)` 会"连带开启全机所有 mbedtls 连接的 3 级详细调试日志"；`weather_pin_text` 持 `s_work_lock` 可冻 UI 45-50s。

**读到的代码**：
- `weather_client.c:518-519`：`mbedtls_ssl_conf_dbg(&c->conf, __mbedtls_dbg, NULL); mbedtls_debug_set_threshold(3);`。`app_default.config:9` 确有 `CONFIG_ENABLE_MBEDTLS_DEBUG=y`（另外 `:10` `CONFIG_MBEDTLS_DEBUG_LEVEL=3`）。
- 但 mbedtls 的调试输出宏在 `ssl->conf->f_dbg == NULL` 时**直接返回**；llm/gateway 都没有设置 `conf_dbg`，因此不会被"污染"。全局阈值的唯一效果是 weather 自己的握手日志变详细。
- `weather_pin_text`（1286-1298）/`weather_forget_pin`（1300-1320）在全仓 **零调用**（`grep` 仅命中声明与注释；`ui_settings` 只用 `gw_forget_pin`）。注释自己也写了"本批尚未接 UI"。

**修正后的准确说法**：调试残留成立（噪声+握手开销，生产配置里应移除），但"污染全机 TLS 日志"不成立；"冻屏"是尚未接线的假设。降 P2。

---

## 3. 判决为 ✅ 的条目：补充的触发路径 / 影响面 / 证据（只写增量）

### 3.1 02-P0-1（`gw_cfg_load` 恒 -2）
- 逐点核过四个入口与唯一调用方：`gw_ping`←`ui_settings.c:724`；`gw_tts`←`ui_memo.c:449`；`gw_asr`←`ui_memo.c:402`；`gw_ime`←`ui_kbd.c:383,783`。没有第二个 `gw_cfg_load` 定义，也没有绕过 `gw_*` 的提交路径。
- **影响面比报告更广**：`gw_available()` 只在 `__run_ping` 成功时置 `s_last_ok_ms`（`914`），因此它**永远为 false**；`ui_memo.c:380/426` 的"转写/朗读"按钮据此**永久灰置**，用户根本点不到 `-2` 提示；设置页点"测连"拿到的是 `rt=-2`，却走 else 分支显示"**网关忙，请稍后再试**"（`ui_settings.c:732-733`）——错误文案与真实原因（未配置/参数错）不符。云输入法则直接 `s_ime_degraded=true` 并静默回退英文。
- 触发条件：无。与 host/token 是否填、scheme、端口全部无关。

### 3.2 02-P0-2（状态机三连断）
- `s_state` 的全部写点（grep）：`83` 初始化 IDLE、`1492` 置 BUSY、`1608` 在 `GW_DONE/GW_ERROR` 时置 IDLE。`GW_DONE/GW_ERROR` 在全文件**无任何赋值**，所以 `gw_ack()`（1605-1610）是死分支。UI 三处轮询（`ui_settings.c:747`、`ui_memo.c:781`、`ui_kbd.c:409`）都以 `GW_BUSY` 早退 → 永久"进行中"。
- `s_job_gen` 只在 103 行声明，全文无赋值；`s_tts_gen`/`s_ime_gen`/`s_asr_gen` 因此恒 0。**修正**：`ui_memo.c:806` 传的 `0` 与 `s_asr_gen` 恰好相等，ASR 取数在 gen 维度是"侥幸可用"；`ui_memo.c:826` 的 `g_gen` 来自 `gw_tts` 回填的 `s_gen≥1`，TTS 必败；`ui_kbd.c:385/786` 的 `s_ime_gen` 从 0 自增到 1 起，IME 必败。
- 补充后果：`gw_ping` 漏 post 使 ping 连"执行"都不会发生（修完 P0-1 后），而 `ui_settings` 的 500ms 轮询会永远停在"探测中"且按钮被禁用。
- 这一条与 07 号的 P1 结论冲突：07 认为 `ui_memo` 传 0 导致 ASR 必败，但 07 的前提"`s_job_gen` 会等于 `s_gen`"不成立（`s_job_gen` 从未赋值），故 **07 的 ASR 结论错误、13 的"ASR 侥幸可用"正确**。修复时若只给 `s_job_gen` 补赋值而不给 `gw_asr` 加 `gen` 出参，ASR 会从"侥幸可用"瞬间变成 100% 失败——这是修复顺序陷阱，建议同批改。

### 3.3 02-P0-3（gw_asr UAF）
- 两侧代码与注释确实对冲：`gateway_client.c:11-14` 注释"提交方在 post 前保持缓冲有效"；`ui_memo.c:403` 注释"已把 WAV 拷进自身 PSRAM…本缓冲可还"；实际 `gw_asr` 只存裸指针（1554-1555），`ui_memo` 在 402 返回后立刻 `tal_psram_free(wav)`（404）。
- 当前不可达的原因已在上表说明（`gw_asr` 在 1548 行先返回 -2，`s_job_wav` 未赋值，释放是安全的）。因此它是"与 P0-1 同批修复时必须一起改"的潜伏 P0，而非现在就在发生的崩溃。
- 影响面：`__run_asr` 的 `memcpy(body+bn, s_job_wav, len)`（1143）在 PSRAM 上读已释放块；无 MMU，但 360KB 块被释放后可能被下一次 TTS 的 700KB 分配复用 → 上传内容串台（可能是别的录音/图片数据）。这比"只是崩溃"更隐蔽。

### 3.4 02-P0-4 / P0-5（http_dl 双 P0）
- P0-4：`869-888` 的 `buf` 分配后只用于 `free`；`__do_job`（559）签名无参，`566` 行自带 `uint8_t *buf = NULL`；`768` 行 `__src_read(&src, buf, want)`；`__src_read:369` `tal_net_recv(s->fd, buf, want)`；`tal_network.c:470-473` 对 `buf==NULL` 返回 `-3000+fd`；`__src_read:377` 归为 `-1`；`__do_job:770` 置 `body_ret=3` → `846` "连接中断，保留 .part"。**任何 2xx 响应都走这条路**，包括 `Content-Length: 0`（循环体先做 recv 再判断收满）。
- P0-5：`__url_parse` 只收 `http://`（501），`colon` 取 `strchr(p, ':')`；`522` `pn = strlen(colon + 1)` 是**从冒号到 URL 末尾**，含路径与查询串。`http://192.0.2.2:8000/demo.bin` → `pn=13 ≥ 8` → -5；`http://h:8000/a` → `port_buf="8000/a"` → `strtoul` 的 end 指向 `/` → -7。
- **增量证据（历史）**：`git show 7a2ee0e:src/t5_terminal/http_dl.c` 里这两处**从 v0.10 首次集成时就存在**（`:553-560` 的 `uint8_t *buf = NULL`、`:516` 的 `strlen(colon+1)`），不是后来重构引入的。也就是说这个功能**自诞生起就没有一次能成功下载**。

### 3.5 02-P0-7（TLS 阻塞死锁）
- 平台实现逐行确认：`tkl_network.c:432-456`——非 `O_NONBLOCK` 时 `select(fd+1,&set,NULL,NULL,NULL)`（无限），随后 `recv`；`SO_RCVTIMEO` 由 `tkl_net_set_timeout` 只 `setsockopt(SO_RCVTIMEO)`（`618-632`），管不到 select。`tkl_net_socket_create`（230-245）不设非阻塞。`mbedtls_ssl_set_bio(..., __bio_recv, NULL)` 的 `f_recv_timeout` 为 NULL（`weather_client.c:525`、`llm_client.c:426`、`gateway_client.c:430`）⇒ mbedtls 只用 `__bio_recv`。
- 锁作用域：`weather_client.c:532-565`、`llm_client.c:432-464`、`gateway_client.c:433-465` 都是先 `tls_handshake_lock()` 再进 `for(;;) mbedtls_ssl_handshake()`，解锁只在该函数返回路径。握手内层一旦卡住，**锁不释放**；另外两个 TLS 客户端在 `tls_lock.c:50 tal_mutex_lock(l)` 无限等。
- **影响面修正**：受影响的是 weather/llm/gateway 三条 TLS 线程（其中 gateway 已因 P0-1 死掉，llm 可用，weather 是当前唯一真机跑通的 HTTPS 功能）；`http_dl` 是明文、ssh/vnc 用各自的连接、LVGL 主线程不碰这些锁，因此不是"全系统网络线程"。weather 还额外持 `s_work_lock`（`1250-1276`），但该锁的消费者 `weather_pin_text/forget_pin` 目前零调用。
- 触发条件（需真机才能定量）：对端在握手/读阶段静默（移动热点 NAT 超时、服务端半开、防火墙黑洞），本地无任何数据/关闭报文 → select 永久等待。有 Wi-Fi 掉线事件时通常会以 socket 错误退出，故不是 100%。

### 3.6 02-P1-1（明文 EOF 空转）
- gateway：`__net_read` 在 `select>0 && recv==0` 时 `sleep(10); continue`（518-521）。`__read_body`（687-703）在 `n<cap` 时反复调用，故读完 `Content-Length` 全部字节后仍在 EOF 上循环到 deadline；随后 `694-695` 因 `n>0` **返回 n** —— 数据能拿到，但每次明文请求固定多等：
  - ping 3s（且 ping 本身还缺终止空行，等不到 200）；
  - IME 1.5s（`1272` 的整个 connect+send+headers+body 都在这 1.5s 内，TLS 握手稍慢就变成"响应为空"）；
  - TTS 20s（`1015` 的 total_deadline）；
  - ASR 用 `deadline`（`1146` 的 12s 连接预算）读体（`1169`），**上传 360KB+服务端转写一旦超过 12s，body 读在入口就返回 -3、n=0 → 直接报"响应为空"**，比报告写的更糟。
- llm：`__job_run:1055-1106` 的 SSE 循环只有在 `[DONE]`（`1092-1095`）或 TLS close_notify（`886`）时才正常结束；明文对端直接关连接时 `__net_read` 空转到 `total_deadline`（`1054` = 90s），返回 -3 → `1064-1066` 报"等待回复超时"并 `goto __cleanup`，已收到的 `s_reply` 因为 `body_ok=false`（`1074` 只在 `n<0` 时置位，-3 走的是 1064 分支）被判 ERROR 丢弃。

### 3.7 02-P1-6（net_app 并发）
- 写侧：SDK 的 BK 事件中调 `__notify_wifi_event`（`tkl_wifi.c:1165-1176`、`1208-1222`）→ 用户回调 `__net_app_event_cb`（`net_app.c:83-142`），运行在 BK 事件线程；读/写侧：`net_app_tick` 来自 LVGL 1s 定时器（`ui_app.c:142`），`net_app_wifi_connect/forget` 来自按钮（`ui_settings.c:566`、`580`）。`s_ip/s_ssid/s_pass/s_have_cfg/s_backoff_ms/s_next_ms/s_attempt_ms/s_down_ms/s_disc` 全无锁、无 volatile。
- `net_app_wifi_connect` 在 360-362 只在 CONNECTING/ONLINE 时 `tal_wifi_station_disconnect()`（`tkl_wifi_station_disconnect` 只是 `bk_wifi_sta_stop()`，事件异步回来），然后 370 置 CONNECTING；晚到的 `WFE_DISCONNECTED` 会把它改成 FAIL（`124-138`）并排 2s 重连。`net_app_forget` 同理。确认。
- **降级理由**：Cortex-M33 上对齐 32 位写是原子的，撕裂只可能发生在 `s_ip` 字符串（最长 20B）；竞态后果是"状态栏短暂 FAIL/多一次重连"，最迟 2s 后自愈，无凭据丢失（`forget` 已先把 `s_have_cfg=false`，tick 不会再连）。

### 3.8 02-P1-9（tls_lock 覆盖）
- 逐点确认：`weather_client.c:929-938`、`llm_client.c:926-937`、`gateway_client.c` 的**四份** `881-890/954-963/1110-1119/1243-1252` 都在连接前做 `mbedtls_entropy_init/ctr_drbg_seed`，不在锁内；`mbedtls_ssl_setup/conf_rng` 也在锁外；锁只包 `handshake` 循环。
- **增量**：本工程已由 `key_app.c:88-101 __crypto_env_init()` 调用 `mbedtls_threading_set_alt(...)`（否则 `MBEDTLS_THREADING_ALT` 下 ecp/mpi 会返回 -0x1C），说明 mbedtls 内部锁是装好的；三个模块又各用自己的 `drbg` 上下文。故"并发初始化会踩坏全局 RNG"的假设缺乏证据，实际可观测后果只是三模块握手互相串行（最长被 12s deadline 卡住）。

---

## 4. 特别点名问题的回答

### 4.1 问题 1：`gateway_client` 是否真的"任何配置、任何路径都不可用"？

**结论：是。**"不可用"这一结论成立，且比报告的表述更绝对——因为第一道门与配置完全无关，且在所有路径之前。逐原因验证如下：

| # | 原因 | 单独是否成立 | 触发条件 | 作用范围 | 备注 |
|---|---|---|---|---|---|
| 1 | `gw_cfg_load(...,NULL,0)` 必返 -1 → 四入口返 -2 | ✅ 成立 | 无条件 | 全部 4 个提交入口 | `190` 行判空即返；**这是唯一的"第一道门"，与 host/token/scheme/端口无关** |
| 2 | `gw_ping` 漏 `__gw_post()` | ✅ 成立 | 修复 #1 后调用 ping | 仅 ping | `1512` 直接 `return __begin(...)`，无 post；工作线程永不醒，`s_state` 停在 BUSY |
| 3 | `s_state` 永不离 `GW_BUSY` | ✅ 成立 | 任一任务被受理后 | 全部后续提交 | `GW_DONE/GW_ERROR` 全文件零赋值；`gw_ack()` 是死分支 |
| 4 | `s_job_gen` 恒 0 | ✅ 成立 | TTS/IME 完成时 | TTS、IME 取数 | TTS 的 `g_gen≥1`、IME 的 `s_ime_gen≥1` 永远取不到；**ASR 传 0 反而匹配**，不受此条影响 |
| 5 | 双斜杠 `//v1/*` | ✅ 成立 | 任何 host（默认 path="/"） | 4 个接口全部 | 13 号用 ASGI scope 实测 404；`http://h:8000/api` 这种填法会变成 `/api/v1/...` 也 404 |
| 6 | GET 缺终止空行 | ✅ 成立 | 仅无体请求 | 仅 ping | `822` 写 `\r\n` 不入 `hlen`；服务端读头等到超时 |
| 7 | IME `ctx` 非法 JSON | ✅ 成立 | `s_ime_ctx_n ≥ 2`（同会话上屏 2 个词后） | 仅 IME | 服务端 `_read_json` 吞异常 → `{}` → 空候选，静默失效 |
| 8 | IME 栈下溢 | ❌ 不成立 | — | — | 容量宏封死 `o≈220 < 512`（见 §2.1） |
| 9 | `gw_asr` 必然 UAF | ✅ 结构成立 | 修复 #1 后 | 仅 ASR | 当前 #1 阻断，指针未存，UAF 不触发 |

**有没有绕过路径？**
- **配置从别处加载**：没有。`gw_cfg_load` 是唯一读 `gw_host/gw_token` 的入口，四个提交函数各自先调它；`ui_settings.c:836` 也用它只为回显。
- **走明文 HTTP 分支**：不可达。分支判断在 `__connect`（778）里，而四个入口在更早的 `gw_cfg_load` 就返回了。即便强行走到，明文分支也受 #6（ping）、#1（其余）影响；且 `//v1/*` (#5) 对明文同样成立。
- **URL 不带端口**：不影响 #1。修掉 #1 之后，不带 scheme 的 `IP` 会按 HTTPS+8443 处理（`269-271`），而服务端 `docker-compose.yml` 只在 8443 上跑**明文 HTTP**（无 TLS 终结），握手必然失败（13 号 P1 同题）。设备侧唯一可能连通的填法是显式 `http://IP:8443`。
- **额外独立阻断（02 未列，06/09 已报）**：`ui_settings.c:844` 加载配置时把 token 输入框填成字面量 `"********"`；随后点"保存网关"（806）或"测连"（722）会把 KV 里的真 token 覆盖成 8 个星号 → 即使前 8 条全修好，用户进过一次设置页也会把自己变成 401。
- **额外独立阻断（05 号已报 P0）**：`ui_kbd.c:383/783` 把 `char[8][16]` 强转 `const char *const *` 传给 `gw_ime`；修掉 #1 后，只要 `s_ime_ctx_n≥1`，`gw_ime:1590-1592` 解引用 `ctx[k]` 就是把拼音字节当指针 → 100% HardFault。02 完全没提这一条。

**总评**：报告列举的 7 条原因里 6 条成立、1 条（栈下溢）不成立；"100% 不可用"的结论**不但成立，还低估了**——另有两个 02 未列的独立阻断（token 自毁、IME 强转崩溃），修复时必须一并处理，否则"修好 P0-1 就算通了"会导致 HardFault。

### 4.2 问题 2：`http_dl` 是否"100% 下不了任何文件"？为什么之前真机测试没发现？

**结论：是，100%。**两条成因都独立充分：
- 收体缓冲传 NULL（`http_dl.c:566/768`）→ `tal_net_recv` 直接返回错误；对**任何 HTTP 200**都成立，包括零长度文件（循环体先 recv 再判收满）。唯一"成功"的场景是没有响应体且状态码非 2xx —— 那本来就算失败。
- 端口解析（`515-543`）→ 所有 `:port/path` URL 在解析阶段就被拒。v0.10 头注释的主场景 `python3 -m http.server`（8000 端口）正好命中。

**为什么没发现（历史证据链）**：
1. v0.10 首次集成（commit `7a2ee0e`）提交说明是"**编译就绪待烧录**…硬件恢复后烧录验证"，即当次没有上板；`git show 7a2ee0e:src/t5_terminal/http_dl.c` 证明这两个 bug 当时就已存在。
2. 后续 burn 的是 v0.11/v0.12 镜像（`05ae48e`、`9af5e0a`），验证项集中在"weather/llm TLS 首次打通""7 项真机交互修复"，**没有任何一条下载成功记录**。
3. README 自述："**TF 卡判死，存储功能整体受阻：录音落盘 / 文件管理 / 下载 / 番茄钟统计等依赖 `/sdcard` 的功能在真机上暂不可用（代码与自测链路已就绪，换卡即验证）**"；`manual_test_plan.md:168` 的下载用例标注"**无服务器时 [可跳]**"。
4. 唯一自动化的 P8/W2 自测只验证 `http_dl_init()` 幂等、`http_dl_status()` 可读、注册表/红点（`ui_app.c:960-1010`、`1304-1420`），**从不发起一次真实 HTTP 请求**。
5. TF 存储的底层问题直到 `7edad46`（v0.12.1）才修好，此后唯一的真机批次（`9621c96`）测的是自测崩溃与启动，下载仍未上机。

**结论**：不是"报告漏了什么"，而是这个功能**从 v0.10 起就没有被端到端测过一次**；README 的"v0.10 集成"只代表代码合入与编译通过。这一点与 02 的"验证止步于编译通过"判断一致，且证据比 02 引用的更硬（有 commit 与 README 原文）。

### 4.3 问题 3：哑 CA + `*flags = 0` 是否等于忽略所有证书错误（含主机名、有效期）？

**结论：是，但只覆盖"链/主机名/时间/公钥算法"这一类，不覆盖证书用途与曲线强度。**
- 回调链路：`ssl_tls.c:2196-2215` 把 `ssl->hostname` 作为 CN 传入 `mbedtls_x509_crt_verify_restartable`；`x509_crt.c:3062-3080` 对链上每张证书取 `cur_flags` 调 `f_vrfy(p_vrfy, crt, depth, &cur_flags)`，返回后 `*flags |= cur_flags`。`x509_crt_verify_name`（`x509_crt.c:3035-3050`）把 CN_MISMATCH 并入 `ee_flags` → `ver_chain.items[0].flags`，同样送进 depth=0 的回调。
- 因此回调里的 `*flags = 0`（三个客户端写法一致）确实把 NOT_TRUSTED / CN_MISMATCH / EXPIRED / FUTURE / BAD_PK / BAD_KEY 全部抹掉；`VERIFY_REQUIRED` 下最终 `ret=0`，握手通过。
- 不经回调的两项仍在：EC 曲线检查（`ssl_tls.c:2246-2261`）与 `mbedtls_ssl_check_cert_usage`（EKU/密钥用途）；这两项失败会覆盖 `ret`，导致握手失败。所以严格说不是"全部校验清零"，而是"信任锚+身份+时间清零，用途仍校验"。
- 安全后果成立：首次连接（KV 无 pin）时中间人只要提供一张用途合规的证书即可被静默固定，之后主机的 CN/过期变化都不再有效；首连 MITM 可拿到 LLM 的 `Authorization: Bearer` 与全部对话明文。

### 4.4 问题 4：TLS recv 无超时是"系统级死锁"还是"单个连接卡住"？

**结论：从"单连接卡住"升级为"3 个 TLS 客户端跨模块串行死锁"，但不是"全系统"。**
- 单个连接：`tkl_net_recv` 对阻塞 socket 先 `select(...,NULL)`（`tkl_network.c:438-451`），`SO_RCVTIMEO` 不作用于它；三客户端的 `f_recv_timeout` 都是 NULL；握手期 `deadline` 检查只在 `mbedtls_ssl_handshake` **返回 WANT_READ 之后**才执行，卡在 recv 里时永远轮不到。⇒ 该连接永久卡住，`llm_cancel`/`s_quit` 均失效。
- 跨模块：握手函数在 `mbedtls_ssl_handshake` 外层持全局 `tls_handshake_lock`（`tls_lock.c:43-51`，`tal_mutex_lock` 无超时）。任一模块握手卡死 → 另外两个模块的 TLS 请求全部卡在等锁，weather 还额外持 `s_work_lock`。
- 不受影响：`http_dl`（明文，自带 200ms select 门控 + 15s 断流判定）、ssh/vnc（独立连接，不拿此锁）、LVGL 主线程（UI 只读快照；唯一会阻塞的 `weather_pin_text` 零调用）。所以"全系统网络线程"是夸大，准确说法是"**所有 HTTPS 业务（天气/AI/网关）一起永久瘫痪，需重启**"。
- 定级：机制确认，但依赖弱网半开这一条件，不满足"必然"，故 P0→P1。若产品定位是随身 4G/热点环境，实际发生率不低，建议按"发布阻断项"处理。

### 4.5 问题 5：`net_app.c` 明文硬编码全机 KV AES 密钥

确认。`net_app.c:15-16`（`NET_APP_KV_SEED "vmlk…"`、`NET_APP_KV_KEY "dflf…"`，此处只给前 4 位）→ `__net_app_kv_init:74` 传给 `tal_kv_init`。`tal_kv.c:239-242` 对两者做 SHA-256 取前 16B，分别当 **IV** 与 **AES-128-CBC key**；`kv_encrypt:169-183` 对每个条目用**同一个固定 IV**。影响对象是 KV 里的一切：Wi-Fi 密码、网关 token、LLM API Key、SSH 私钥（DER）、VNC 密码。`git grep tal_kv_init` 确认 t5_terminal 内只有这一处初始化（`ssh_client.c:2321` 明确依赖它），所以这确实是全机唯一密钥，不是"示例未生效"。11 号报告已从固件 bin 中 strings 出常量，可交叉印证。

### 4.6 问题 6：`weather_client` 生产残留 `mbedtls_debug_set_threshold(3)`

确认调用位置 `weather_client.c:519`，且同一函数 518 行设了 `mbedtls_ssl_conf_dbg`。是否在交付路径：`app_default.config:9-10` 为 `CONFIG_ENABLE_MBEDTLS_DEBUG=y` + `CONFIG_MBEDTLS_DEBUG_LEVEL=3`，且 `05ae48e` 提交说明明确"保留 MBEDTLS_DEBUG=y/LEVEL=3（weather 握手期诊断需要）"，v0.12.1 交付镜像就是按这份 config 构建的 ⇒ **在交付路径上**。但要注意两点修正：①阈值是进程级的，真正决定"是否输出"的是各 `ssl_config` 的 `f_dbg`，而只有 weather 设了，所以不会污染 llm/gateway 的日志（§2.7）；②weather 30 分钟才握手一次，性能影响可忽略，主要是日志噪声与"调试代码未清理"的工程卫生问题。

### 4.7 问题 7：llm/gateway 明文分支"把 TCP EOF 当超时空转 90s/20s"

确认循环逻辑：`llm_client.c:515-527` 与 `gateway_client.c:512-523`，`select>0` 后 `tal_net_recv` 返回 0 时 `tal_system_sleep(10); continue;`。EOF 是**电平持续**的，所以 select 每次立刻返回可读 → 每 10ms 空转一次直到 deadline。
- gateway：`__read_body` 在 `n>0` 时**仍返回数据**（694-695），故不是"结果丢失"，而是每次明文请求都白等到 deadline：ping 3s / IME 1.5s / TTS 20s / ASR 12s（ASR 还可能直接变"响应为空"，见 §3.6）。
- llm：SSE 循环把 -3 当致命错误（1064-1066），`body_ok` 未置位（1074 只处理 `n<0` 的其他错误），**已收到的回复被丢弃**，90s 后报"等待回复超时"。报告所述准确。
- 量化修正：报告说"最高白卡 90s/20s"，实际 ASR 的 12s 与 IME 的 1.5s 同样受影响，且 IME 的 1.5s 预算包含 TLS 握手，弱网下更易变成"响应为空"。

### 4.8 问题 8：CRLF 注入 HTTP 头

**输入来源不是用户可控（在设备 UI 上），且无过滤这一点属实。**
- 无过滤：`gw_cfg_save`（198-220）/`llm_save_cfg`（183-219）对 `\r\n` 不做任何校验；`__send_request`（806-809）把 `token` 直接拼进 `X-T5-Token:`，`__build_body`/`__run_tts` 直接拼 JSON。
- 但所有入口都是 **one-line** `lv_textarea`（`ui_settings.c:1027-1037`、`ui_chat.c:101/467`），LVGL 在 `lv_textarea.c:108-111` 显式丢弃 `\n/\r`，键盘 ENTER 插入的 `\n` 也会被丢弃；设备没有剪贴板，TF 上的 `ext.conf` 只写 wifi/vnc 凭据。⇒ **当前固件上构造不出含 CRLF 的 token/host/key**。
- 可达的同类问题：model 名可输入 `"`（符号键盘），直接产出非法 JSON；TTS 源文本若含换行（ASR 服务端返回）也只转义了 `"`/`\`。定性应为"输入白名单缺失 + 自拼 JSON 不健壮"，P2。

### 4.9 问题 9：5 个客户端各自手抄 TLS/HTTP 骨架；重复行数是否靠谱；SDK 有无现成替代

- **骨架确为复制**：`__bio_send/__bio_recv/__sha256_hex/__verify_cb/__pin_load/__tls_handshake/__net_read/__body_read/__send_all/__read_headers/__ep_parse/__kv_str` 在 weather/llm/gateway 三份逐字同构（gateway 文件头 5 行自述"骨架抄 llm_client.c / weather_client.c"）；`http_dl` 又抄了 select 门控与逐字节读头。抽两处对比：`__tls_handshake`（weather 497-565 / llm 400-464 / gateway 404-466）除注释与 host 参数外几乎一致，`__net_read` 除 TLS/明文分支外一致。
- **行数量级**：我把去注释后的非平凡行做集合比对，llm 与 gateway 有 212 行逐字相同，三 TLS 客户端共同相同 155 行。若按"整段函数 × 份数"计（单份骨架约 400-500 行 × 3 份），"重复上千行"**量级成立**；但要说清它是**累计拷贝行数**，去重后的独立代码只有 150-210 行。报告表述不算错，容易误读为"1000 行重复逻辑"。
- **SDK 有现成库且已编进固件**：树内 `src/libhttp` 含 coreHTTP、`http_download.c`、`http_session.c`，接口 `http_client_interface.h` 直接支持 `cacert/cacert_len`、`tls_no_verify`、`timeout_ms`；`compile_commands.json` 里 libhttp 有 8 个编译单元（含 `core_http_client.c`、`http_download.c`），**已经在镜像里占着 flash**。t5_terminal 的 `CMakeLists.txt` 只用 `aux_source_directory(src)` + include `src/`，完全没有引用它。所以"放着现成库不用"属实，甚至比报告说的更浪费（链接了却不用）。

---

## 5. 根因归因复核

| 02 的根因表述 | 复核意见 | 证据 |
|---|---|---|
| "验证止步于编译通过"（gateway/http_dl 多条） | **成立且证据充分** | `gateway_client.c/.h`、`ui_ime.c` 至今未被 git 跟踪（v0.13 工作区）；`7a2ee0e` 自述"编译就绪待烧录…硬件恢复后烧录验证"；README 明说下载等存储功能"在真机上暂不可用"；P8/W2 自测只验初始化不发起请求 |
| "没设计就写 / 跨模块口径不一"（P0-2、P1-3） | **成立** | `gw_asr` 无 gen 出参而 `gw_tts` 有；`s_job_gen` 声明后从未赋值；IME `partial` 两端类型相反；两套注释互相甩锅（UAF） |
| "拷贝示例代码沿用默认 KV 密钥"（P1-2） | **部分成立，需修正归因** | SDK 的其它示例（`apps/tuya.ai/*/tuya_main.c`）确实用同样写法 `tal_kv_init(seed,key)`，属"SDK 例程级不安全性"而非本项目独有；但"用固定 seed 当 IV"是 SDK `tal_kv.c` 的实现，不是上一位 AI 的发明。应归为"平台/例程限制 + 未做安全边界评审" |
| "打补丁不改根 / 只给明文分支加 select"（P0-7、P1-1） | **成立，但触发面被夸大** | `llm_client.c:496-500` 注释自承"TLS 分支走 mbedtls 自身的超时语义，不动"，而 `f_recv_timeout=NULL`；`http_dl` 的 `__src_read` 注释精确描述了 `tkl_net_recv` 的 select(NULL) 坑，说明作者知道却只修一半 |
| "用一把粗粒度锁代替内存配置锁"（P1-8） | **成立** | `__work_tick` 在 SNTP+DNS+TLS+HTTP 全程持 `s_work_lock`（1250-1276），作者注释自认"最坏 ~45s" |
| "出了并发崩溃后急着加外挂互斥锁"（P1-9） | **部分成立** | `tls_lock.c:3-13` 注释与 08 号记录的 commit `ea4b948` 对得上；但"并发踩踏"的原始崩溃记录未在仓库中留下日志，无法证实；且 mbedtls 线程锁已在 `key_app.c:88-101` 注册，"必须串行化"的前提本身存疑 |

**总评**：02 把根因归为"上一位 AI 的工作方式"（编译即交付、复制粘贴、注释代替契约）在**本层基本站得住**，尤其是 gateway/http_dl 两条"100% 死胎"有 git/README 硬证据。需要打折扣的是：①KV 密钥与固定 IV 是 SDK 例程级问题，不是本层作者的独立发明；②TLS 无超时是平台 `tkl_net_recv` 的实现缺陷叠加应用未设 `f_recv_timeout`，责任应五五开；③"并发踩踏"的具体崩溃无法复现/无日志，"必须靠 tls_lock"这一前提只有注释自述。不建议在总报告里把本层全部归为"AI 态度问题"，应保留"SDK 平台坑"和"安全模型取舍"两类归因。

---

## 6. 统计

- 复核 **16** 条：✅ 确认 **9** / 🔶 部分成立 **7** / ❌ 误报 **0** / 🧪 需真机 **0**
- 级别变动：**0 升 / 8 降 / 8 维持**
  - 降级：02-P0-3（→P1，当前不可达的潜伏 UAF）、02-P0-7（→P1，条件触发）、02-P1-4（→P2）、02-P1-5（→P2）、02-P1-6（→P2）、02-P1-7（→P2）、02-P1-8（→P2）、02-P1-9（→P2）
  - 维持：02-P0-1、02-P0-2、02-P0-4、02-P0-5、02-P0-6（🔶但维持 P0）、02-P1-1、02-P1-2、02-P1-3
- 被否定的子命题（整条未推翻，但结论需改写）：IME 栈下溢（02-P0-6）、`close_notify` 空指针崩溃与 `tal_mutex_release(sem)` UB（02-P1-4）、堆越界写（02-P1-7）、mbedtls 调试日志"污染全机"（02-P1-8）、"接近 60 字节即截断 body"（02-P1-3）、ASR 因 gen 必败（07 号，非 02）

---

## 7. 复核中顺带发现、第一轮没列的同类问题

1. `gateway_client.c:1702-1709` + `1489-1494`、`1416`、`1423-1430`：`gw_status()` 持 `s_lock` 读，但 `s_state/s_type/s_result/s_elapsed_ms/s_err_*` 的写侧大多**不持锁**（只有 `__set_error` 持），快照锁只对 `s_tts_buf/s_*_gen` 真正生效——UI 可能读到跨任务的字段组合。
2. `ui_kbd.c:383,783` → `gateway_client.c:1590-1592`：`char s_ime_ctx[8][16]` 被强转 `const char *const *`，`gw_ime` 里 `ctx[k]` 会把前 4 字节拼音当指针解引用；修好 02-P0-1 后、`ctx_n≥1` 即 HardFault（05 号已作为 P0 报出，02 漏列，建议总报告合并到 05）。
3. `net_app.c:74` + `src/tal_kv/src/tal_kv.c:229-249`：`tal_kv_init` **没有幂等保护**，重复调用会重置 seed/key 并再建一个 `lfs_mutex`（旧句柄泄漏）；`net_app.c:71-73` 注释却假设"SDK 可能已初始化，重复 init 要容忍"——若真发生过，旧 KV 数据会因换密钥而永久不可解密。当前 t5_terminal 未调 tuya cloud，故尚未触发；一旦引入云服务即为启动期凭据全丢。
4. `gateway_client.c:1586-1595`：`gw_ime` 对 `ctx[k]==NULL` 只跳过写入、仍把 `s_job_ctx_n` 设为 `n`，上一轮的旧联想词会残留在请求里（与 `ctx_n≥2` 的非法 JSON 叠加）。
5. `llm_client.c:1114` / `gateway_client.c:841`：`mbedtls_ssl_close_notify` 在 `tal_net_close` 之前调用，对端已 RST 时其 `f_send` 会走 `tkl_net_send`（`tkl_network.c:389-396` 直接 `send()`，无 select）；有 `SO_SNDTIMEO=5s` 兜底故非无限，但与 recv 一样完全不看 mbedtls 的 deadline——属 02-P0-7 的**发送侧**同类隐患，报告只写了 recv。
