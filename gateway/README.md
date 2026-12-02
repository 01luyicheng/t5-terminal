# T5 ECS 服务网关 · README（v0.13 G0~G3）

板子纯客户端出站，ECS 提供 TTS/ASR/IME 三服务。FastAPI 单进程，单端口 8443。
完整协议见仓库 `docs/ecs_gateway_design.md`（板子侧按此实现，本服务为其对齐端）。

## 1. 目录结构

```
gateway/
├─ app/
│  ├─ config.py          # 环境变量化配置（T5_GW_* 覆盖默认）
│  ├─ errors.py          # 统一错误码 + 人话文案
│  ├─ middleware.py      # token 常量比较 + 每 IP 限流 + 安全日志
│  ├─ main.py            # FastAPI 工厂：路由/并发信号量/装配
│  └─ engines/
│     ├─ tts_engine.py   # piper 主 + edge-tts 可选
│     ├─ tts_service.py  # 文本/字节校验、能力位
│     ├─ asr_engine.py   # funasr + mock（测试用）
│     ├─ asr_service.py  # WAV 头校验
│     ├─ ime_engine.py   # Trie 思路的音节切分 + 词频
│     └─ __init__.py     # build_app_state
├─ scripts/
│  ├─ build_ime_dict.py  # 词库构建（合并精选种子 + 可选词频）
│  ├─ ime_seed.py        # 精选小词库种子（常用字/词）
│  └─ smoke.sh           # 对运行中服务依次 curl 4 接口
├─ data/ime_dict.json    # 词库（已生成，297 键/387 条）
├─ models/               # 模型（gitignore，需自行下载）
├─ tests/                # pytest（不依赖真实模型，用 mock/fixture）
├─ Dockerfile
├─ docker-compose.yml
├─ .dockerignore
├─ requirements.txt
└─ pyproject.toml
```

## 2. 本地运行（venv）

```bash
cd gateway
python3 -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt            # 核心；TTS/ASR 可选组另装
export T5_GW_TOKEN=$(openssl rand -hex 16) # 生成 32 位 token
export T5_GW_ASR_ENGINE=mock               # 无 funasr 时 ASR 走 mock（可测）
uvicorn app.main:create_app --factory --host 0.0.0.0 --port 8443
```

## 3. 环境变量

| 变量 | 默认 | 说明 |
|---|---|---|
| T5_GW_TOKEN | t5-dev-token-change-me | 认证 token，生产必改 |
| T5_GW_PORT | 8443 | 监听端口 |
| T5_GW_HOST | 0.0.0.0 | 监听地址 |
| T5_GW_RATE_LIMIT | 30 | 每 IP 每分钟上限 |
| T5_GW_TTS_ENGINE | piper | piper / edge / none |
| T5_GW_PIPER_MODEL | models/zh_CN-huayan-medium.onnx | piper 模型 |
| T5_GW_ASR_ENGINE | paraformer | paraformer / mock |
| T5_GW_ASR_MODEL_DIR | models/funasr | funasr 模型目录 |
| T5_GW_IME_DICT | data/ime_dict.json | 词库 JSON |
| T5_GW_INFER_CONCURRENCY | 1 | TTS/ASR 并发（设计=1） |

## 4. 模型下载（手动，勿进 git）

### TTS：piper zh_CN-huayan-medium（~63MB）

```bash
mkdir -p gateway/models
# 从 piper-voices 官方仓库下载模型 + 配置
curl -L -o gateway/models/zh_CN-huayan-medium.onnx \
  https://huggingface.co/rhasspy/piper-voices/resolve/main/zh/zh_CN/huayan/medium/zh_CN-huayan-medium.onnx
curl -L -o gateway/models/zh_CN-huayan-medium.onnx.json \
  https://huggingface.co/rhasspy/piper-voices/resolve/main/zh/zh_CN/huayan/medium/zh_CN-huayan-medium.onnx.json
# 本机需 ffmpeg 才能重采样 16k（apt install ffmpeg）
```

### ASR：funasr Paraformer（~900MB，可选；不下载则 asr=false）

```bash
pip install funasr modelscope torch torchaudio
# 首次加载会自动下载到 T5_GW_ASR_MODEL_DIR；内存紧张可用 paraformer-small
```

## 5. 接口与协议（板子侧据此实现）

所有请求带 `X-T5-Token: <token>`。错误统一 `{"code":<非0>,"msg":"人话"}`。

| 接口 | 请求 | 成功响应 |
|---|---|---|
| `GET /v1/ping` | 无体 | `{"code":0,"data":{"ver":"1.0","tts":bool,"asr":bool,"ime":bool,"tts_engine":"..."}}` |
| `POST /v1/tts` | JSON `{"text","voice","speed"}` | body=WAV(16k/16bit/mono)，`Content-Type: audio/wav` |
| `POST /v1/asr` | body=WAV 原始字节(44B 头) | `{"code":0,"data":{"text","dur_ms","engine"}}` |
| `POST /v1/ime` | JSON `{"py","ctx","max"}` | `{"code":0,"data":{"cands":≤9,"partial":[...],"id":"<回显>"}}` |

约束：TTS 文本 >200 字拒；TTS 输出 >700KB 拒；ASR body >360KB 拒、非 16k/16bit/mono 拒；
IME py ≤40 字符且仅 a-z，空虚 py 返回空候选。

## 6. 部署（docker compose，单容器）

```bash
cd gateway
echo "T5_GW_TOKEN=$(openssl rand -hex 16)" > .env   # 勿提交 .env
docker compose build
docker compose up -d
docker compose logs -f t5-gateway
```

- 仅映射 8443；`mem_limit: 1800m`；`restart: unless-stopped`；模型目录只读挂载。
- **安全组/iptables**：仅放行 8443/tcp。

### iptables ipset cn 白名单（沿用 PORTS.md 惯例）

```bash
# 仅放行国内 IP 访问 8443
sudo ipset create t5_cn hash:net -exist
# （此处将 ipdeny 的 cn.zone 网段批量加入 ipset，略）
sudo iptables -I INPUT -p tcp --dport 8443 -m set --match-set t5_cn src -j ACCEPT
sudo iptables -I INPUT -p tcp --dport 8443 -j DROP
```

> 实际部署勿在本机改动系统 iptables；以上命令供 ECS 侧运维执行。

## 7. 冒烟与测试

```bash
# 单元测试（不依赖真实模型）
cd gateway && source .venv/bin/activate
pytest -q

# 冒烟（需服务已运行 + 设 T5_GW_TOKEN 与 BASE）
export BASE=http://127.0.0.1:8443
export TOKEN=<你的token>
bash scripts/smoke.sh
```

## 8. PORTS.md 登记草稿（供维护者粘贴，勿直接改状态）

```
| 8443/tcp | t5-gateway | 阿里云 ECS | T5 服务网关（TTS/ASR/IME） | 待部署 | 板子纯客户端出站；token+ipset cn 白名单；TOFU TLS |
```

## 9. 已知偏差与风险

- 错误响应用 `{"code":<非0>,"msg":...}`（设计文档 §3.2），HTTP 状态统一 200（除 token 401 / 限流 429）；
  板子按 body 内 code 判定，非按 HTTP status。
- 能力位按后端真实可用性返回（模型缺失即 false，对应接口 503 + 人话）。
- TTS 默认 piper；edge-tts 备选默认关闭。
- ASR 单测用 mock 引擎，不下载 900MB 模型（设计文档约束）。
