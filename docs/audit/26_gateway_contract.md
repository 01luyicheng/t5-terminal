# 网关 HTTP 契约 v1（设备端 ↔ 服务端，机器可查）

> 权威来源：本文是 `gateway_client.c/.h` 与 `gateway/app/main.py` 报文的**唯一**约定。
> 2026-12-02 定稿，修正前两端各自脑补（17 号 §4.9 的三处争议 + 02/13 号审计
> 的 6 条独立原因）。任何一端改动报文必须先改本文。
>
> 对应审计：00_总报告 / 17_复核_A2 / 18_复核_A3。配套修复报告：27_修复_gateway.md。

## 0. 全局约定

| 项 | 约定 |
|---|---|
| 传输层 | 设备端两种链路：① 公网 `https://IP:8443`（默认，TOFU 指纹固定，哑 CA 链 + verify_cb）；② 局域网 `http://IP:PORT`（明文）。服务端应用进程**只监听明文 HTTP**（Dockerfile CMD uvicorn 无 TLS 终结）。**TLS 终结点不在本仓库交付物内**：公网 TLS 由边缘代理（frps/caddy，部署计划 §9）终止并反代到容器 8443；直连容器 IP 的 `https://` 握手必然失败（见 §6）。 |
| 端口 | 单一端口 **8443**（compose `ports: 8443:8443`）；`/healthz` 免 token。 |
| 认证 | 每请求（除 `/healthz`）头 `X-T5-Token: <token>`（设备 KV `gw_token`，服务端 `T5_GW_TOKEN`）。缺失/不符 → 中间件 401。**注意大小写**：设备发送 `X-T5-Token`（camel），服务端按 `x-t5-token` 取（HTTP 头大小写不敏感，一致）。 |
| 限流 | 中间件先于认证：每 IP 30 req/min 滑动窗口，超限 **429** `{code:429,msg:"请求过于频繁，请稍后再试"}`。IP 取 `X-Forwarded-For` 首值（frp 场景见 §7）。 |
| 请求头格式 | HTTP/1.1 请求行 + 头，头与体之间**必须**有空行（`\r\n\r\n` 终止头）。无体请求（GET/ping）同样以 `\r\n` 终止。 |
| 成功响应体 | 成功 JSON：`{"code":0,"data":{...}}`。 |
| 错误响应体 | **HTTP 状态码 200** + body `{"code":<非0>,"msg":"人话错误"}`（业务错误）；中间件级 401/429/500 为**真 HTTP 状态码** + 同结构 body。设备端 `__parse_err` 两种都兜（先读 code/msg，HTTP 状态码仅用于"请求被拒"默认文案）。 |
| 连接语义 | 请求头带 `Connection: close`，服务端不 keep-alive。 |

## 1. `GET /v1/ping`

### 请求
| 项 | 值 |
|---|---|
| 方法/路径 | `GET /v1/ping` |
| 请求头 | `Host`、`User-Agent: t5-gateway/<ver>`、`X-T5-Token`、`Connection: close`，以 `\r\n` 终止。**无体、无 Content-Length。** |
| URL 拼接 | 请求行 = `GET {base_path}/v1/ping`。`base_path` 为配置 URL 中 host:port 之后的**前缀**，缺省为 `""`（**空串，不带尾斜杠**），允许 `http://host/base` 形前缀 → `/base/v1/ping`。设备端 `ep->path` 存前缀且永不带尾 `/`。 |

### 响应
- 200，`Content-Type: application/json`：
```json
{"code": 0,
 "data": {"ver": "1.0", "tts": true, "asr": true, "ime": true,
          "tts_engine": "piper"}}
```
- 能力位语义：`tts`/`asr`/`ime` 为各服务当前就绪状态（模型未加载时 false，见 §3/§2/§4）；`tts_engine` 为后端名。**v1 设备端仅把 ping 成功/失败用于 `gw_available()`，不解析 `data` 内容**（能力位为 v1.1 展示项）。错误：200+`{"code":401,...}` / 200+`{"code":429,...}`。
- 设备端超时 3s（`GW_PING_TIMEOUT_MS`）。

## 2. `POST /v1/tts`

### 请求
| 项 | 值 |
|---|---|
| 方法/路径 | `POST {base_path}/v1/tts` |
| 请求头 | 同 §1 + `Content-Type: application/json`、`Content-Length` |
| 请求体 | JSON，`Content-Type` 由服务端强制解析（`_read_json`）： |

| 字段 | 类型 | 必填 | 约束 |
|---|---|---|---|
| `text` | string | 是 | 非空；服务端上限 **200 字符**（`T5_GW_TTS_MAX_TEXT`），超 200 → `code=1` |
| `voice` | string | 否 | 空串=默认音色（`zh-CN-XiaoxiaoNeural` 或 piper 默认） |
| `speed` | float | 否 | 默认 1.0；v1 设备端固定发 1.0（未做变速 UI）。服务端 float 直通，<1 或 >2 为未定义行为，**设备端禁止发越界值** |

设备端请求体模板：`{"text":"<esc>","voice":"","speed":1.0}`。`text` 仅转义 `"` 与 `\`（设备端 `esc`），UTF-8 原样透传。

### 响应
- **200 + `Content-Type: audio/wav`**：body 为 WAV 字节流（16k/16bit/mono，见 §5）。头含 `X-T5-Engine`、`Content-Length`。
- **200 + `Content-Type: application/json`**：`{"code":<非0>,"msg":"..."}`（空文本/文本过长/引擎不可用等）。
- 设备端按 Content-Type 含 `audio/wav` 分叉，其余按 JSON 错误。设备端上限：拒绝 >60 字节的提交（`GW_TTS_TEXT_MAX`，≈20 汉字），响应 PCM >700KB 视为异常（服务端上限 700KB，设备端缓冲同值）。
- 设备端超时：连接 12s + 体读取 20s（`GW_TOTAL_TIMEOUT_MS`）。

## 3. `POST /v1/asr`

### 请求
| 项 | 值 |
|---|---|
| 方法/路径 | `POST {base_path}/v1/asr` |
| 请求头 | `Content-Type: audio/wav`，其余同 §1 |
| 请求体 | WAV 原始字节（**完整 WAV 头 + PCM**，≤360KB）。服务端 `parse_wav` 校验 RIFF/WAVE 魔数、16kHz/16bit/mono；不满足 → `code=10`。 |

### 响应
- 200 JSON：
```json
{"code": 0,
 "data": {"text": "…≤500字", "dur_ms": 10000, "engine": "paraformer"}}
```
- 设备端取 `data.text`（string，≤512B 静态缓冲）。错误码 10/11/12/13/14（见 `errors.py`）。
- 设备端超时：连接 12s + 响应体 20s；**上传 360KB 在 12s 连接预算内**。
- 设备端 `gw_asr` 在提交时把 WAV **拷贝**进模块自有 PSRAM（调用方 `ui_memo` 返回后即释放原缓冲，不得持有调用方裸指针）。

## 4. `POST /v1/ime`

### 请求
| 项 | 值 |
|---|---|
| 方法/路径 | `POST {base_path}/v1/ime` |
| 请求头/体 | JSON 请求体字段： |

| 字段 | 类型 | 必填 | 约束 |
|---|---|---|---|
| `py` | string | 是 | 只含 `a-z`（服务端 `_PY_RE` 校验）；≤40 字符（`IME_PY_TOO_LONG=21`）；空串→空候选 |
| `ctx` | array[string] | 否 | 最近上屏词（联想上下文），≤8 项，每项 ≤16 字节 UTF-8；缺省时服务端按 `[]` 处理 |
| `max` | int | 否 | 候选数上限，1..9；缺省 9；设备端固定发 9 |

**`offset` / 翻页**：**v1 服务端不支持**。`ime_engine.py` 无 offset/page 参数，词库固定按词频取前 `max` 个；候选栏翻页为 v2 议题（设计文档 §5.3 勾选"翻页"但未落协议）。**设备端 v1 禁止发 `offset` 字段**（发了也不被识别，静默忽略）。v1 每次按键/500ms 静默周期都带**完整** py 重新查询，不依赖翻页。

### 响应
- 200 JSON：
```json
{"code": 0,
 "data": {"cands": ["你好", "拟好", ...], "partial": ["ni", "nihao"], "id": "nihao"}}
```
| 字段 | 类型 | 语义 |
|---|---|---|
| `cands` | array[string] | 候选词，≤ `max` 项，每项 ≤16 字节；空数组合法（无候选） |
| `partial` | **array[string]** | py 的所有**合法前缀音节**（如 py=`nihao` → `["ni","nihao"]`），无空格拼接。用于候选栏上方拼音提示。空数组合法。**不是**翻页 offset，**不是**流式 TTS 片段（与 TTS 无关）。 |
| `id` | string | `py` 原样回显（设备端当前不消费） |

- 错误码 20/21/22（`errors.py`：非法拼音/超长/内部）。
- 设备端解析：`partial` 按 **string 数组**取（`cJSON_IsArray` + 逐项 `cJSON_IsString`），多元素以**空格**拼接成提示串（旧 `cJSON_IsString` 恒 false 的写法作废）。设备端超时 1.5s（`GW_IME_TIMEOUT_MS`）。
- `ctx` 语义修正：设备端必须传 `const char *` 指针数组（`s_ime_ctx` 二维数组不可强转）。服务端 `suggest` 当前未消费 ctx（v1），但字段名与数组语义以本契约为准。

## 5. TTS 响应 WAV 格式（两端争议裁定）

**实际实现**：piper/edge-tts 输出经 ffmpeg 重采样（`-ar 16000 -ac 1 -sample_fmt s16 -f wav`）。ffmpeg 默认 WAV muxer **不写 44 字节标准头**：会在 `fmt ` 之后追加 `LIST/INFOISFT` 元数据 chunk，实测 `data` 块偏移 **78 字节**（18_复核 §4.9 已复现）。标准 44 字节头（仅 RIFF/fmt/data）是 ffmpeg 的**例外**而非默认，不能作为两端共识。

**契约**：WAV = RIFF 容器，`fmt ` 声明 **16kHz / 16bit / mono**，data 块位置不定（44~N 字节）。**设备端 MUST 按 RIFF chunk 序列解析**（跳过非 `data` chunk，取 `data` 块字节），不得硬编码 `skip=44`。两端解析一致，服务端无需改动（ffmpeg 行为即契约）。

## 6. TLS 默认链路（两端争议裁定）

- 设备端 `gw_host` **无 scheme 前缀时默认 `https://` + 端口 8443 + TOFU**（公网链路为默认）。
- 服务端应用**只监听明文 HTTP**（`uvicorn --host 0.0.0.0 --port 8443`，无 TLS）。设计文档 §9 声称公网经 frps/caddy 终结 TLS，但**该终止组件未在本仓库交付**。
- **裁定**：公网部署 = 边缘 TLS 代理（frps/caddy，仓库外）→ 反代到容器明文 8443。设备 TOFU 固定的是**代理证书**；代理后到容器段为明文内网段。局域网直连必须用 `http://IP:8443`（明文 + token）。
- **v1 代码不改动两端默认值**（设备默认 HTTPS 不变，服务端监听不变）。风险登记：公网 TLS 代理配置缺失属部署清单缺口，非客户端代码缺陷；修复报告与部署提醒同步登记（见 27_修复_gateway.md §服务端/部署）。
- 设备端指纹存储 `gw_pin` 键为 `host|sha256(证书 DER)`；换代理/换 IP 后需配置页"指纹重置"重固定。

## 7. 限流键与 XFF（记录，非本批改动）

中间件取 `X-Forwarded-For` 首值作 IP。frp 默认不注入 XFF（经 frp 的攻击者自带 XFF 会透传）→ 限流对伪造者失效（13-P1-5，本批不改）。设备端无需关心。

## 8. 端点清单（机器摘要）

```
GET  {base}/v1/ping   → 200 JSON {code:0,data:{ver,tts,asr,ime,tts_engine}} | 业务错误 200+{code,msg}
POST {base}/v1/tts    → 200 audio/wav (RIFF,16k/16bit/mono,data 块偏移不定) | 200 JSON {code,msg}
POST {base}/v1/asr    → req audio/wav ≤360KB; 200 JSON {code:0,data:{text≤500,dur_ms,engine}} | 200 {code,msg}
POST {base}/v1/ime    → req JSON {py≤40 a-z, ctx≤8×16B, max 1..9}; 200 JSON {code:0,data:{cands≤9×16B, partial:string[], id}} | 200 {code,msg}
所有 /v1/* 需 X-T5-Token; 中间件错误 401/429/500 (真 HTTP 状态) + {code,msg}
base = 配置 host:port 后的前缀, 缺省 "" (无尾斜杠); ep.path 永不带尾 '/'
```

## 9. 设备端状态机（客户端内部契约）

`gw_*` 提交后状态 `IDLE→BUSY`，工作线程执行完置 `DONE` 或 `ERROR`，UI 经快照消费后调 `gw_ack()` 回 `IDLE`（与 `ui_settings`/`ui_memo`/`ui_kbd` 三处轮询的既有惯例一致）。**每次任务完成时 `s_job_gen` 必须回填**为本次任务 gen（TTS/IME 出参过滤依赖；ASR v1 用 `gw_asr(&gen)` 出参）。
