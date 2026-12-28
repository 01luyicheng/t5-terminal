# T5 ECS 服务网关 · README（v0.20）

板子纯客户端出站，ECS 提供 **TTS / ASR / IME / AI 转发（chat/completions）**。
FastAPI 单进程单端口（默认 8443，uvicorn 直接带 TLS），目标机无 docker、2 核 /
1.7GB 内存；部署方式为 **venv + systemd + uvicorn**（见第 3 节）。

完整协议/设计背景见仓库 `docs/ecs_gateway_design.md`；本 README 是服务端与设备端
对齐的唯一契约口径（含错误码表、鉴权矩阵、IME 候选约束）。

---

## 1. 目录结构

```
gateway/
├─ app/
│  ├─ config.py          # 环境变量配置（每次 load_settings() 读取，无硬编码 token）
│  ├─ errors.py          # 统一业务错误码（表见 README §7）
│  ├─ middleware.py      # 纯 ASGI：按端点限流 / 鉴权 / 请求体上限 / 访问日志
│  ├─ main.py            # FastAPI 工厂：路由、并发信号量、超时、状态装配
│  ├─ chat.py            # /v1/chat/completions 转发（OpenAI 同构 + SSE 透传 + 记账）
│  └─ engines/
│     ├─ tts_engine.py   # piper 主 + edge-tts 可选
│     ├─ tts_service.py  # 文本/字节校验、能力位
│     ├─ asr_engine.py   # funasr 占位 + mock（测试用；本次不接 ASR 模型）
│     ├─ asr_service.py  # WAV 头校验
│     ├─ ime_engine.py   # 纯 Python 拼音引擎：DP 组句 + 词频 + 简拼 + ctx 重排
│     └─ __init__.py     # build_app_state
├─ scripts/
│  ├─ install.sh         # 目标机一键安装（venv/systemd/自签证书/自检），幂等
│  ├─ uninstall.sh       # 卸载（systemd/程序/配置/用户；KEEP_DATA=1 保留数据）
│  ├─ build_ime_lexicon.py # 重建 data/ime_lexicon.bin（构建期，需 pypinyin+opencc）
│  ├─ build_ime_dict.py  # [遗留] 旧 387 条玩具词库脚本，运行时不再使用
│  ├─ ime_seed.py        # [遗留] 旧种子词表
│  └─ smoke.sh           # 对运行中服务做接口冒烟
├─ data/
│  ├─ ime_lexicon.bin    # 预编译输入法词典（8.2MB，运行时唯一依赖）
│  └─ ime_dict.json      # [遗留] 旧 387 条玩具词库，不再使用
├─ models/               # piper 模型（gitignore；部署时放到 <INSTALL_DIR>/models/）
├─ tests/                # pytest（IME 用真实引擎；TTS/ASR mock + piper 可选真测）
├─ requirements.txt
├─ pyproject.toml
├─ Dockerfile / docker-compose.yml  # 可选（见 §13；目标机不支持 docker）
└─ README.md
```

---

## 2. 环境变量速查（完整表见 §5）

- 必填：`T5_GW_TOKEN`（**未配置服务拒绝启动**，脚本负责生成 `openssl rand -hex 32`）
- 常改：`T5_GW_PORT`、`UPSTREAM_BASE_URL`、`UPSTREAM_API_KEY`、`UPSTREAM_MODEL`
- 不要提交到仓库：真实 `T5_GW_TOKEN`、`UPSTREAM_API_KEY`

---

## 3. 部署（目标机：venv + systemd + uvicorn TLS，不使用 docker）

### 3.1 前置条件

目标机（Ubuntu/Debian 系 systemd 主机）需要：

- `python3` >= 3.10，且 `python3-venv` 可用（`apt-get install -y python3-venv`）
- `ffmpeg`（piper 22.05k -> 16k/16bit/mono 重采样）
- `openssl`（生成 10 年自签证书、随机 token）
- `systemd`
- 可访问 PyPI（`pip install` 装依赖）

**不需要 docker，也不需要 `apt install librime1`**：IME 是纯 Python 引擎，词典已
预编译在 `data/ime_lexicon.bin`（见 §10 路线选择）。

### 3.2 拷贝代码与模型

把整个 `gateway/` 目录放到目标机（例如 `/tmp/t5-gateway-src/gateway`），确保包含：

- `app/`、`scripts/`、`requirements.txt`
- `data/ime_lexicon.bin`
- `models/zh_CN-huayan-medium.onnx` 与 `.onnx.json`（piper 模型约 63MB；缺失则
  `tts=false`，安装脚本会提示但不阻止启动）

如模型缺失，在**目标机**执行（构建期下载，运行时不联网）：

```bash
mkdir -p gateway/models
curl -L -o gateway/models/zh_CN-huayan-medium.onnx \
  https://huggingface.co/rhasspy/piper-voices/resolve/main/zh/zh_CN/huayan/medium/zh_CN-huayan-medium.onnx
curl -L -o gateway/models/zh_CN-huayan-medium.onnx.json \
  https://huggingface.co/rhasspy/piper-voices/resolve/main/zh/zh_CN/huayan/medium/zh_CN-huayan-medium.onnx.json
```

### 3.3 一键安装

```bash
cd /tmp/t5-gateway-src/gateway
sudo T5_GW_SAN_IP=<服务器公网IP> bash scripts/install.sh
```

`install.sh` 做的事（幂等，任何一步失败立即停止并打印原因）：

1. 检查 python3>=3.10、python3-venv、openssl、ffmpeg、systemd；
2. 若旧 `t5-gateway` 服务在运行，先停止；**然后检测 `T5_GW_PORT`（默认 8443）
   是否被其它进程占用，占用则明确报错退出（不自动换端口）**；
3. 创建系统用户 `t5gw`，把 `app/ data/ models/ scripts/ requirements.txt`
   复制到 `/opt/t5-gateway`；
4. 在 `/opt/t5-gateway/.venv` 创建 venv 并 `pip install -r requirements.txt`；
5. 首次生成随机网关 token（`openssl rand -hex 32`）写入
   `/etc/t5-gateway/gateway.env`（权限 0640 root:t5gw）；已有 env 文件则保留
   用户填的 token / `UPSTREAM_*`，只补缺失项；
6. 生成 **10 年自签证书**（SAN 含 IP），命令等价于：

   ```bash
   openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \
     -keyout /etc/t5-gateway/tls/key.pem \
     -out /etc/t5-gateway/tls/cert.pem \
     -subj "/CN=t5-gateway" \
     -addext "subjectAltName=IP:<服务器IP>,IP:127.0.0.1"
   ```

   默认取 `hostname -I` 第一个 IP，可用 `T5_GW_SAN_IP` 指定；证书已存在则跳过
   （换 IP 后删除 `/etc/t5-gateway/tls/` 再重跑即可）；
7. 写 `/etc/systemd/system/t5-gateway.service` 并 `enable`：
   - `ExecStart=.../uvicorn app.main:create_app --factory --ssl-certfile ... --ssl-keyfile ... --no-access-log`
   - `Restart=always`、`RestartSec=3`
   - `MemoryAccounting=yes`、`MemoryMax=450M`（服务实测常驻约 210~240MB，见 §12）
   - 输出走 journald（`journalctl -u t5-gateway`）
   - `NoNewPrivileges`/`ProtectSystem=strict`/`PrivateTmp`，仅 `/var/lib/t5-gateway` 可写；
8. `systemctl restart t5-gateway`，轮询 `https://127.0.0.1:<port>/healthz` 自检；
   失败会打印 `journalctl` 最近日志并退出非 0。最后打印证书 SHA256 指纹（设备钉扎用）。

安装完成后：

```bash
sudo systemctl status t5-gateway
sudo journalctl -u t5-gateway -f
sudo cat /etc/t5-gateway/gateway.env       # 读 T5_GW_TOKEN（不要晒到日志/仓库）
```

### 3.4 自签证书与设备端钉扎

- 不做域名/CA 校验；设备端按 **证书 SHA256 指纹（或 SPKI 公钥指纹）钉扎**。
  安装脚本最后会打印 `SHA256 Fingerprint=...`；也可在服务器上复核：

  ```bash
  openssl x509 -in /etc/t5-gateway/tls/cert.pem -noout -fingerprint -sha256
  ```

- 设备端流程：首次连接受信任后把指纹存本地，后续每次握手比对该指纹；
  换证（重签/换 IP）需要同步更新设备端钉扎值（无自动轮换）。
- 2048-bit RSA、有效期 3650 天、SAN 仅放 IP（不依赖域名）。**没有 mTLS**：
  鉴权是共享 token / bearer，见 §6。

### 3.5 卸载

```bash
sudo bash scripts/uninstall.sh                # 删服务/程序/配置/证书/数据/用户
sudo KEEP_DATA=1 bash -E scripts/uninstall.sh # 保留 /etc/t5-gateway 与 /var/lib/t5-gateway
```

---

## 4. 本地运行与测试

```bash
cd gateway
python3 -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt

export T5_GW_TOKEN=$(openssl rand -hex 32)   # 必填，否则拒绝启动
export T5_GW_TTS_ENGINE=piper                # 无模型时可用 none / 测试用 mock
export T5_GW_ASR_ENGINE=mock                 # 本次不接 ASR 引擎
# 本地非 TLS 启动（生产由 systemd 传 --ssl-certfile/--ssl-keyfile）
uvicorn app.main:create_app --factory --host 127.0.0.1 --port 8443
```

测试：

```bash
cd gateway && source .venv/bin/activate
pytest -q
# 真实 piper 可选测试：模型在 models/ 就执行，缺失自动 skip
pytest -q tests/test_tts_real.py
# 冒烟（运行中的服务；HTTPS 自签时可按需给 curl 加 -k）
BASE=http://127.0.0.1:8443 TOKEN=<token> bash scripts/smoke.sh
# 仓库根：密钥扫描（必须 0 失败）
/usr/bin/python3 tools/secret_scan.py --all
```

---

## 5. 环境变量表

所有 `T5_GW_*` 均可在 systemd `EnvironmentFile=/etc/t5-gateway/gateway.env` 中设置。

| 变量 | 默认 | 说明 |
|---|---|---|
| `T5_GW_TOKEN` | **无（必填）** | 网关访问令牌；未设置/空串时服务拒绝启动并打印中文提示。安装脚本自动生成 64 位 hex |
| `T5_GW_HOST` | `0.0.0.0` | 监听地址（仅安装脚本写入 systemd/环境文件时使用；uvicorn 参数由 systemd 给） |
| `T5_GW_PORT` | `8443` | 监听端口（安装脚本检测占用并生成 unit；运行时不读） |
| `T5_GW_TRUSTED_PROXIES` | 空 | 可信反代 IP/CIDR，逗号分隔；只有直接对端在此列表时才采信 `X-Forwarded-For` |
| `T5_GW_RATE_LIMIT_IME` | `600` | `/v1/ime` 每客户端 IP 每分钟请求上限 |
| `T5_GW_RATE_LIMIT_TTS` | `30` | `/v1/tts` 上限 |
| `T5_GW_RATE_LIMIT_ASR` | `20` | `/v1/asr` 上限 |
| `T5_GW_RATE_LIMIT_PING` | `60` | `/v1/ping` 上限 |
| `T5_GW_RATE_LIMIT_CHAT` | `60` | `/v1/chat/completions` 上限 |
| `T5_GW_RATE_LIMIT` | `60` | 未列出的路径的默认上限（兼容旧配置） |
| `T5_GW_RATE_MAX_KEYS` | `4096` | 限流计数字典上限；超限清理过期项/淘汰最旧项 |
| `T5_GW_MAX_BODY_IME` | `8192` | `/v1/ime` 请求体上限（字节），超限 HTTP 413 |
| `T5_GW_MAX_BODY_TTS` | `8192` | `/v1/tts` 上限 |
| `T5_GW_MAX_BODY_ASR` | `409600` | `/v1/asr` 上限（业务层另有 360KB 限制，返回业务码 11） |
| `T5_GW_MAX_BODY_CHAT` | `524288` | `/v1/chat/completions` 上限 |
| `T5_GW_MAX_BODY_PING` | `4096` | `/v1/ping` 上限 |
| `T5_GW_MAX_BODY_DEFAULT` | `65536` | 其它路径默认上限 |
| `T5_GW_TTS_ENGINE` | `piper` | `piper` / `edge` / `none` |
| `T5_GW_PIPER_MODEL` | `models/zh_CN-huayan-medium.onnx` | piper 模型路径 |
| `T5_GW_PIPER_CONFIG` | `models/zh_CN-huayan-medium.onnx.json` | piper 配置 |
| `T5_GW_TTS_MAX_TEXT` | `200` | TTS 文本最大字符数（超限 code=1） |
| `T5_GW_TTS_MAX_BYTES` | `716800` | TTS 输出 WAV 最大字节数（超限 code=4） |
| `T5_GW_TTS_TIMEOUT` | `15.0` | TTS 推理超时（秒），超时返回 code=5 |
| `T5_GW_ASR_ENGINE` | `paraformer` | `paraformer` / `mock` / `none`（本次不接 ASR 引擎） |
| `T5_GW_ASR_MODEL_DIR` | `models/funasr` | funasr 模型目录（未下载则 asr=false） |
| `T5_GW_ASR_MAX_BYTES` | `368640` | ASR 输入音频上限（360KB），超限 code=11 |
| `T5_GW_ASR_TIMEOUT` | `30.0` | ASR 推理超时（秒），超时返回 code=15 |
| `T5_GW_IME_LEXICON` | `data/ime_lexicon.bin` | IME 预编译词典 |
| `T5_GW_IME_TIMEOUT` | `1.0` | IME 查询超时（秒），超时返回 code=23 |
| `T5_GW_INFER_CONCURRENCY` | `1` | TTS/ASR 推理并发度（共享信号量） |
| `T5_GW_CHAT_USAGE_FILE` | `data/chat_usage.json` | AI 转发按天记账 JSON（安装脚本设为 `/var/lib/t5-gateway/chat_usage.json`） |
| `T5_GW_LOG_LEVEL` | `INFO` | 日志级别 |
| `UPSTREAM_BASE_URL` | 空 | AI 转发上游基址（如 `https://api.example.com/v1`；追加 `/chat/completions`） |
| `UPSTREAM_API_KEY` | 空 | 服务端上游密钥。**配置后**用服务端密钥转发；**不配置**则透传设备 `Authorization` |
| `UPSTREAM_MODEL` | 空 | 非空时覆盖请求体里的 `model` |
| `UPSTREAM_SYSTEM_PROMPT` | 空 | 可选服务端 system 提示；设备已带 system 时不重复插入 |
| `UPSTREAM_CONNECT_TIMEOUT` | `5.0` | 连上游超时（秒） |
| `UPSTREAM_TIMEOUT` | `60.0` | 上游总超时（秒；流式按整体 deadline 控制） |

---

## 6. 接口契约（设备侧对齐）

### 6.1 鉴权

**普通端点**（`/v1/ping`、`/v1/tts`、`/v1/asr`、`/v1/ime`）二选一：

- `X-T5-Token: <T5_GW_TOKEN>`，或
- `Authorization: Bearer <T5_GW_TOKEN>`

不匹配/缺失：HTTP **401** + `{"code":401,"msg":"访问令牌无效"}`。
`/healthz` 免鉴权、免限流（探针）。

**`/v1/chat/completions` 单独规则**（避免把设备自带的上游密钥当网关 token 误拒）：

| 服务端 `UPSTREAM_API_KEY` | 设备请求头 | 网关行为 |
|---|---|---|
| 已配置 | `X-T5-Token: <网关token>` | 通过；上游用 **服务端密钥**（可覆盖 model） |
| 已配置 | `Authorization: Bearer <网关token>` | 通过；上游用服务端密钥 |
| 已配置 | 只有 `Authorization: Bearer <设备上游key>` | **401**（它既不是网关 token，服务端也有自己的 key） |
| 未配置（透传模式） | `Authorization: Bearer <设备上游key>` | 通过；**原样转发**给上游（可同时带/不带 `X-T5-Token`） |
| 未配置 | 只有 `X-T5-Token`，没有 `Authorization` | 网关鉴权通过，但业务层返回 401 `error.message=缺少上游 API Key` |

> 设备现有 `llm_client.c` 只发 `Authorization: Bearer <key>`：接网关时，
> 服务端配了 `UPSTREAM_API_KEY` → 设备 key 栏填**网关 token**；服务端没配 →
> 设备 key 栏填**上游 API key**。详见 §9。

### 6.2 端点一览

| 接口 | 请求 | 成功响应 |
|---|---|---|
| `GET /healthz` | 无 | `{"ok":true}`（免 token） |
| `GET /v1/ping` | 无 | `{"code":0,"data":{"ver":"1.0","tts":bool,"asr":bool,"ime":bool,"tts_engine":"..."}}` |
| `POST /v1/tts` | JSON `{"text","voice","speed"}` | body=WAV 16k/16bit/mono，`Content-Type: audio/wav`；失败走 HTTP 200 `{code,msg}` |
| `POST /v1/asr` | body=WAV 原始字节（16k/16bit/mono，≤360KB） | `{"code":0,"data":{"text","dur_ms","engine"}}`；**当前引擎未接，返回 503/业务错误** |
| `POST /v1/ime` | JSON `{"py","ctx"?,"page"?,"max"?}` | `{"code":0,"data":{"cands":[...],"partial":[...],"more":bool,"id":"<回显>"}}` |
| `POST /v1/chat/completions` | OpenAI chat/completions JSON（可 `stream:true`） | 与 OpenAI 同构；流式为 SSE（`text/event-stream`），**逐块透传** |

### 6.3 IME 接口（扩展后）

请求：

```json
{"py": "nihao", "ctx": ["我"], "page": 0, "max": 9}
```

- `py`：小写 `a-z`，长度 ≤40；空虚返回空候选。
- `ctx`：已上屏的上文（字符串数组，兼容设备现有 `cmd`，最多 8 项）；用于轻量重排。
- `page`：从 0 起的页码；默认 0。
- `max`：每页候选数，默认 9，服务端上限 9。

响应：

```json
{"code": 0, "data": {
  "cands": ["你好", "妳好", "逆号"],
  "partial": ["ni"],
  "more": true,
  "id": "nihao"
}}
```

- `cands` 每页 ≤9 项；每项 **不含空白、≤20 个 UTF-8 字节（60B）**（设备每候选
  64B 缓冲，留 1B 给 NUL）；超长候选按完整字符截断，不会出现半截多字节字符。
- `more`：是否还有下一页（`page` 翻页用）。
- `partial`：按合法音节切出的前缀拼音数组（提示用，如 `nihao` → `["ni"]`）。
- `id`：回显 `py`（兼容旧设备）。
- **重要限制**：候选上限 20 个汉字（60B），超过 5 个汉字的整句候选可完整上屏；
  如还要放宽，设备侧把 `GW_IME_WORD_MAX` 调大后同步 `MAX_CAND_BYTES`。

### 6.4 chat/completions 接口

- 请求体与 OpenAI 完全同构（`model/stream/messages/...`），网关只做两件改写：
  `UPSTREAM_MODEL` 非空时覆盖 `model`；`UPSTREAM_SYSTEM_PROMPT` 非空且请求
  `messages` 里**没有** `role=="system"` 时在最前插入一条 system。
- 其余字段（temperature/max_tokens/stream_options 等）原样转发。
- 非流式：原样返回上游状态码、Content-Type、响应体。
- 流式：`stream:true` 时返回 `text/event-stream`，上游每来一块立即 `yield`，
  **不缓冲到结束**；总超时 `UPSTREAM_TIMEOUT`。
- 上游 4xx/5xx：**状态码和错误体原样透传**（设备靠 400/413 区分上下文过长）。
- 网关自身错误（未配置上游/连不上/超时）返回 OpenAI 风格
  `{"error":{"message":"...","type":"gateway_..."}}`：
  - 503：未配置 `UPSTREAM_BASE_URL`
  - 502：连上游失败
  - 504：上游超时
  - 401：透传模式缺上游 key
  - 400：请求体非法 JSON/非对象

---

## 7. 错误码表（设备端文案对齐）

**HTTP 层**（非 200）：

| HTTP | body `code` | `msg` / 形状 | 场景 |
|---|---|---|---|
| 401 | 401 | `访问令牌无效` | 所有受保护端点 token 缺失/错误；chat 的鉴权规则见 §6.1 |
| 413 | 413 | `请求体过大` | 请求体超过端点上限（Content-Length 预检或读取累计超限） |
| 429 | 429 | `请求过于频繁，请稍后再试` | 端点限流（每客户端 IP 每分钟） |
| 500 | 500 | `服务内部错误` | 未捕获异常兜底 |
| 401/400/413/429/5xx | 上游原样 | 上游响应体 | `/v1/chat/completions` 透传上游错误（非网关生成） |
| 502/503/504 | — | `{"error":{"message":"...","type":"gateway_*"}}` | chat 网关自身错误（见 §6.4） |

**业务层**（HTTP 200，body 为 `{"code":<非0>,"msg":"人话"}`）：

| code | 端点 | `msg`（示例） | 含义 |
|---|---|---|---|
| 0 | 全部 | — | 成功 |
| 400 | TTS/IME | `请求体不是合法 JSON` / `参数错误：…` | JSON 非法、字段类型错误（如 `ctx` 非数组） |
| 401 | chat 透传 | （OpenAI error 形状） | 透传模式缺 `Authorization: Bearer <上游key>` |
| 1 | TTS | `文本不能为空` / `文本过长（超过 200 字）` | 文本空或超过 `T5_GW_TTS_MAX_TEXT` |
| 2 | TTS | `TTS 服务暂不可用` | 引擎不可用 |
| 3 | TTS | `语音合成失败` / `音频重采样失败` | piper/ffmpeg 合成失败 |
| 4 | TTS | `合成音频过大，文本过长` | 输出 WAV > `T5_GW_TTS_MAX_BYTES`（700KB） |
| 5 | TTS | `语音合成超时` | 推理超过 `T5_GW_TTS_TIMEOUT`（默认 15s） |
| 10 | ASR | `不支持的音频格式（需要 16k/16bit/mono WAV）` | WAV 头/采样率/位深/声道不符 |
| 11 | ASR | `音频文件过大` | 输入 > 360KB |
| 12 | ASR | `语音转写服务暂不可用` | ASR 引擎不可用（未接模型） |
| 13 | ASR | `音频内容为空` | PCM 长度为 0 |
| 14 | ASR | `语音转写失败` | 引擎异常 |
| 15 | ASR | `语音转写超时` | 超过 `T5_GW_ASR_TIMEOUT`（默认 30s） |
| 20 | IME | `拼音仅支持小写字母 a-z` | 含非字母/大写（服务端会先转小写，仅非 a-z 拒绝） |
| 21 | IME | `拼音串过长（不超过 40 字符）` | `py` 长度 >40 |
| 22 | IME | `输入法查询失败` | 引擎内部异常 |
| 23 | IME | `输入法查询超时` | 超过 `T5_GW_IME_TIMEOUT`（默认 1s） |
| 503 | TTS/ASR/IME | `…暂不可用` | 能力未就绪（模型缺失/词典未加载；对应 `/v1/ping` 能力位为 false） |

> 约定：设备按 HTTP status 处理 401/413/429/5xx；HTTP 200 时按 body 内 `code`
> 判定是否成功，非 0 直接显示 `msg`。

---

## 8. 限流、请求体上限与超时

- **按端点限流**（每客户端 IP 每分钟，默认）：`ime 600`、`tts 30`、`asr 20`、
  `ping 60`、`chat 60`；未列出路径 60。互不共享计数。超限 HTTP 429。
- 计数结构：`(端点, 客户端)` 滑动窗口；每 30s 或超过 `T5_GW_RATE_MAX_KEYS`
  清理过期项；仍超上限淘汰最久未访问项（内存有界）。
- 限流先于鉴权（防刷 token）；`/healthz` 跳过。
- **`X-Forwarded-For`**：默认完全不信任；只有直连的 `request.client.host`
  匹配 `T5_GW_TRUSTED_PROXIES`（IP 或 CIDR 列表）时才取 XFF 首个合法 IP，
  否则回退到对端 IP。
- **请求体上限**：按端点（见 §5），HTTP 413；`Content-Length` 预检 + 读取时
  累计超限（chunked 也拦截）。
- **推理超时**：TTS/ASR/IME 用 `asyncio.wait_for(asyncio.to_thread(...))`；
  超时返回业务码 5/15/23。注意 Python 线程无法强杀，超时后工作线程可能仍在
  后台跑完当前调用，这是 CPython 限制（见 §12）。

---

## 9. AI 转发（chat/completions）细节

- 上游 URL：`UPSTREAM_BASE_URL` 去掉末尾 `/`，若已以 `/chat/completions` 结尾
  则直接使用，否则追加 `/chat/completions`。例：`https://api.example.com/v1` →
  `https://api.example.com/v1/chat/completions`。
- 两种密钥模式：
  1. **服务端密钥模式**（推荐，`UPSTREAM_API_KEY` 已配置）：上游
     `Authorization: Bearer <UPSTREAM_API_KEY>`；设备用网关 token 鉴权；
     `UPSTREAM_MODEL` 可统一换模型。
  2. **透传模式**（不配置 `UPSTREAM_API_KEY`）：设备 `Authorization: Bearer <key>`
     原样转发；服务器不保存长期上游密钥。此模式下 chat 端点靠上游校 key +
     网关限流，**不在网关校验网关 token**（设备只带 Authorization 上游 key 即可）。
- 系统提示：`UPSTREAM_SYSTEM_PROMPT` 默认为空；设备请求已带任意
  `role=="system"` 时不插入。
- 上游错误透传：状态码 + 响应体（含 Content-Type）原样返回设备。
- **日志**：只记录 `method/path/status/耗时/模型名`；不记录密钥、
  `Authorization`、对话正文、网关 token（访问日志也不打 query/body）。
- **记账**：按本地日期在 `T5_GW_CHAT_USAGE_FILE` 落 JSON（不含正文）：

  ```json
  {"2026-12-27": {"total": 13, "failed": 2}}
  ```

  `total` 为到达转发层的请求数，`failed` 为上游非 2xx、连接失败、超时、非法
  请求或流式中断的次数。原子写（`.tmp` + rename），单进程内存+文件。

---

## 10. 输入法（IME）引擎：路线选择与许可证

### 10.1 路线：纯 Python 引擎 + 预编译开源词典（未选 librime）

**选型结论**：自研纯 Python 拼音引擎（DP 组句 + 词频 + 简拼 + 轻量 ctx 重排），
词典在构建期由开源词频/词表生成，运行时只加载 `data/ime_lexicon.bin`。

**为什么不用 librime + Python 绑定**：
- 目标机没有 docker、不能保证能装编译工具链/系统包；Debian/Ubuntu 包名存在
  `librime1`（22.04）与 `librime1t64`（24.04）差异，部署脚本要绑定发行版；
- PyPI 上可用的 `pyrime` 是给 `ptpython` 终端按键绑定用的 alpha 包（GPLv3），
  不是稳定的输入法引擎 Python 绑定；librime 官方也没有维护的 PyPI wheel，
  通常需要自编译 C++ + 处理 rime schema 部署（`rime_deployer`）；
- librime + 雾凇/luna 词典 + 二元模型常驻内存与启动时间对 1.7GB 小机器不够可控，
  且需要额外数据文件格式转换；
- 纯 Python 方案运行时**只依赖标准库**、无外网、无编译步骤，内存/延迟实测见 §12。

**为什么不用 387 条旧玩具词库**：覆盖不足（`build_ime_dict.py --extra` 还恒返回
空拼音键），无法满足整句/词组需求；已由新词典替代（旧脚本/旧 JSON 仅保留未删）。

### 10.2 词库与引擎数据来源

| 数据/工具 | 用途 | 许可证 |
|---|---|---|
| `rime-essay` 的 `essay.txt`（Debian `rime-essay` 包，上游 `github.com/rime/rime-essay`） | 词频（繁体，构建时 OpenCC t2s 转简体） | **LGPL-3.0** |
| `jieba` 的 `dict.txt`（`github.com/fxsjy/jieba`） | 简体词表 + 词频补充 | **MIT** |
| `pypinyin`（`github.com/mozillazg/python-pinyin`） | 注音（含多音字/词组） | **MIT** |
| `OpenCC` | 构建期繁→简转换（命令行工具） | **Apache-2.0** |

- 本项目为 `GPL-3.0-or-later`，上述 LGPL-3.0 / MIT / Apache-2.0 数据与工具均
  兼容；词典数据在 `gateway/README.md`、`THIRD_PARTY_NOTICES.md` 记录来源。
- 生成结果 `data/ime_lexicon.bin` 为**衍生数据**（含 528,656 词、约 534k 拼音
  条目、约 112k 简拼条目），发布时保留 LGPL-3.0 署名/许可证声明（见
  `THIRD_PARTY_NOTICES.md`）。运行时不需要 pypinyin/opencc/语料文件。

### 10.3 引擎行为

- 构建：按词频取词；单字主读音全权重、多音字次要读音降权（1%），避免生僻
  读音抢首位；词按 UTF-8 字节序存储以支持 ctx 词表二分查找。
- 查询：
  1. 整串精确匹配（整词/单字，按词频降序，支持翻页）；
  2. 词图 k-best DP 做整句组句（打分 `Σ(log(freq+1) − penalty)`）；
  3. 整串无法完整匹配时：整串前缀补全（`nih`→`你好`）、最长已匹配前缀 +
     单字补全、简拼索引（`nh`→`你会/你好…`、`zg`→`这个/中国…`）与多词
     简拼 DP（`jttq`→`今天天气` 等）；
  4. `ctx` 重排：若“上一词末字 + 候选前 1/2 字”在词典中能组成词，按词频加分
     （如 `ctx=["吃"]` + `fan` → 首选“饭”；无 ctx 时“反/饭”接近）。
- 候选清洗：去空白/控制字符、去重、按 UTF-8 字节 ≤15 在完整字符边界截断。
- **ctx 局限**：没有完整二元/三元语言模型（那需要几百 MB 语料模型，超预算）；
  只在词表搭配层面做启发式，长句上下文消歧有限。能做到的已做到，未做到如实说明。
- partial 为 greedy 最长音节切分的前缀数组；对不完整输入/简拼可能为空。

### 10.4 重建词典（一般不需要）

```bash
cd gateway
# 需要：pypinyin（pip install pypinyin）、opencc 命令、两份源文件（见上表）
python3 scripts/build_ime_lexicon.py \
  --essay /usr/share/rime-data/essay.txt \
  --jieba-dict /path/to/jieba/dict.txt \
  --out data/ime_lexicon.bin
```

---

## 11. 第三方依赖与许可证

| 组件 | 用途 | 许可证 |
|---|---|---|
| FastAPI / Starlette / Pydantic | HTTP 框架 | MIT / BSD-3-Clause / MIT |
| Uvicorn | ASGI 服务器（systemd 直接 TLS） | BSD-3-Clause |
| httpx | AI 转发客户端、测试 | BSD-3-Clause |
| piper-tts | 本地 TTS | **GPL-3.0-or-later** |
| onnxruntime | piper 推理后端 | MIT |
| numpy | piper 音频数组 | BSD-3-Clause |
| ffmpeg（系统命令） | 音频重采样 | LGPL/GPL（按发行版编译选项） |
| pytest | 测试 | MIT |
| 输入法词典（rime-essay / jieba / pypinyin） | IME 词表/词频/注音 | LGPL-3.0 / MIT / MIT（见 §10.2） |

本项目许可证为 GPL-3.0-or-later；上述均为兼容许可证，无 GPL 不兼容依赖。

---

## 12. 实测数据（本机，2026-12-27）

| 指标 | 实测 |
|---|---|
| IME 词典加载 | 0.18s（8.2MB 压缩文件，528,656 词） |
| 服务启动常驻 RSS（piper + IME 已加载） | **约 208MB**（VmHWM 约 232MB） |
| 一次 TTS 请求后 RSS | 约 236MB（VmHWM 约 236MB，仍远低于 350MB 预算） |
| IME HTTP 端到端延迟（300 次混合输入） | p50 **1.73ms**、p95 **3.17ms**、p99 5.39ms、max 8.32ms（远低于 50ms 要求） |
| IME 引擎内部延迟 | 单条约 0.2~1.2ms |
| TTS 一次合成（“你好世界”） | 约 190ms，输出 37KB WAV（16k/16bit/mono） |

> 端口 8443/systemd 下的常驻内存由 `/proc/<pid>/status` VmRSS 读取；不含内核页缓存。


---

## 13. 语音识别（sherpa-onnx + paraformer-zh-small int8）

### 13.1 部署与模型准备

引擎：sherpa-onnx（Apache-2.0，https://github.com/k2-fsa/sherpa-onnx）+
paraformer-zh-small int8（2024-03-09，阿里巴巴 DAMO/FunASR，Apache-2.0，ONNX 导出 via
crazyant/sherpa-onnx），可选中文标点模型
`punct-ct-transformer-zh-en-vocab272727-2024-04-12-int8`（Apache-2.0）。

模型不放入仓库。安装脚本默认尝试从 GitHub Releases 下载并校验 sha256；国内服务器
请在本机下载后解压，用 `ASR_MODEL_DIR=<两个模型目录的父目录>` 重新运行安装脚本；
目录需含
`sherpa-onnx-paraformer-zh-small-2024-03-09/{model.int8.onnx,tokens.txt}` 与
`punct-int8/model.int8.onnx`。也可 `ASR_SKIP_MODEL=1` 跳过（`/v1/ping` 的 `asr=false`，
服务照常启动）。

识别模型运行在**独立常驻子进程**（并发=1、启动即预热），与 Web/TTS 不共进程，
内存峰值约 350MB。

### 13.2 配置项（默认值）

| 环境变量 | 默认值 | 含义 |
|---|---|---|
| `T5_GW_ASR_MODEL_DIR` | `models/sherpa-onnx-paraformer-zh-small-2024-03-09` | 识别模型目录 |
| `T5_GW_ASR_PUNCT` | `1` | 是否开启中文标点模型 |
| `T5_GW_ASR_PUNCT_DIR` | `models/punct-int8` | 标点模型目录 |
| `T5_GW_ASR_THREADS` | `2` | sherpa-onnx 推理线程数 |
| `T5_GW_ASR_TIMEOUT` | `8.0` | 单次识别超时，超时杀并重启 worker |
| `T5_GW_ASR_START_TIMEOUT` | `60.0` | worker 启动就绪超时 |
| `T5_GW_ASR_QUEUE_MAX` | `2` | 排队上限，超限立刻拒绝 |
| `T5_GW_ASR_MAX_BYTES` | `716800` | 请求体上限（700KB） |
| `T5_GW_ASR_MAX_DUR_MS` | `20000` | 音频最长 20 秒 |

### 13.3 错误码

| code | 含义 |
|---|---|
| 10 | WAV 格式/采样率/位深/声道不符 |
| 11 | 请求体过大（>700KB） |
| 13 | 空音频 |
| 14 | 识别失败 |
| 15 | 超时 |
| 16 | 语音识别未就绪（模型缺失/加载失败/worker 正在重启） |
| 17 | 语音识别繁忙，请稍后重试（并发+排队已满） |
| 18 | 录音过长（最长 20 秒） |

### 13.4 内存与耗时实测（2 核 Xeon）

| 指标 | 实测 |
|---|---|
| 冷启动到 ready | 约 2.1s（含加载模型与静音预热） |
| worker 常驻 RSS | 约 288–298MB（VmHWM） |
| 推理峰值 RSS | 约 348–350MB |
| 10.76s 音频端到端 | 约 0.33–0.38s（含 IPC） |
| 整个网关常驻 RSS（Web+TTS~184MB+ASR worker） | 控制在 800M `MemoryMax` 内 |

### 13.5 许可证与署名

引擎 sherpa-onnx（Apache-2.0）；识别模型 Paraformer（阿里巴巴 DAMO/FunASR，
Apache-2.0，ONNX 导出 via crazyant/sherpa-onnx）；标点模型
iic/punc_ct-transformer_zh-cn-common-vocab272727（Apache-2.0）。部署包内应保留上述
署名。

---

## 14. 已知限制

1. **无时间戳/分句**：原生不输出标点，分句需依赖可选标点模型。
2. **模型目录缺失时**：服务照常启动，但 `/v1/asr` 返回错误码 16。
3. **超时后 worker 重启**：约 1–2s，期间请求返回 16。
4. **单进程单并发**：一次只做一个识别；超限返回 17。
5. **ASR 未在目标机部署测试**：需按 §3 运行安装脚本并在目标机上做真机识别验收。

---

## 15. Docker（可选，目标机不支持）
2. **无 mTLS**：单共享 token / bearer；服务端无法区分具体设备，限流按 IP 计数
   （反代/多设备同出口会共享配额；可用 `T5_GW_TRUSTED_PROXIES` 还原客户端 IP）。
3. **自签证书**：不做域名/CA 校验；设备端必须按证书 SHA256 指纹钉扎。换 IP 或
   重签证书后需更新设备钉扎值；无自动轮换。
4. **IME 候选 60 字节上限 vs 20 字整句**：见 §6.3。`jintiantianqibucuo` 的
   6 字=18B 在设备 64B 候选缓冲内，可完整上屏 `今天天气不错`；设备侧若改
   `GW_IME_WORD_MAX`，同步 `app/engines/ime_engine.py:MAX_CAND_BYTES` 即可。
5. **IME ctx 仅启发式词表搭配**：无完整 n-gram 语言模型（内存/数据约束），长句
   上下文消歧有限；部分不完整输入（如 `woyaoch`）的首选可能是前缀词而非整句。
6. **推理超时无法取消线程**：超时后返回错误码，但 `asyncio.to_thread` 里的
   piper/funasr 调用会跑完当前一次；并发信号量已释放，极端情况下下一次推理会
   与残留线程重叠（并发=1 的语义在超时边界略有松动）。
7. **浅层限流**：单进程内存计数，重启清零；只防单 IP 刷接口，不防分布式。
8. **chat 透传模式的鉴权**：服务端未配 `UPSTREAM_API_KEY` 时，chat 端点接受任意
   `Authorization: Bearer` 并交给上游校验（网关只做限流）；若要网关级 token
   保护，请配置服务端密钥或让设备同时使用 `X-T5-Token`（但设备现有 LLM 客户端
   只发 Authorization，需固件配合）。
9. **IME 词库包含古/生僻字**：pagination 深页可能出现生僻字；常见词候选由词频
   排序保证。`zhonghuarenmingongheguo` 等超长输入按 5 字截断。
10. **JSON 记账单进程**：多 worker 会互相覆盖，本项目固定单进程（也符合内存预算）。

---

## 14. Docker（可选，目标机不支持）

> 目标机没有 docker 也不能装：**生产部署一律使用 §3 的 venv + systemd 方案**。
> 以下仅供本地/有 docker 的开发机参考，不是部署路径。

```bash
cd gateway
echo "T5_GW_TOKEN=$(openssl rand -hex 32)" > .env   # 勿提交 .env
docker compose build
docker compose up -d
docker compose logs -f t5-gateway
```

- 容器内 `uvicorn` 默认**不启用 TLS**（compose 未挂证书）；如需 TLS 请挂载证书并
  在 CMD/命令加 `--ssl-certfile/--ssl-keyfile`，或由外层反代终止 TLS。
- compose 的 `T5_GW_TOKEN` 仍是必填；`T5_GW_IME_LEXICON=data/ime_lexicon.bin`
  已随 `COPY data` 打入镜像；`models/` 只读挂载。
- 安全组/iptables 只放行 8443/tcp；`PORTS.md` 登记草稿沿用：
  `| 8443/tcp | t5-gateway | 阿里云 ECS | T5 服务网关（TTS/ASR/IME/AI 转发） | 待部署 | 板子纯客户端出站；token+ipset cn 白名单；自签 TLS 指纹钉扎 |`
