# T5 随身终端 · 阿里云 ECS 服务网关设计（v1）

> 2026-11-29 · 只出设计不写码。基线：v0.12（AP 余 1.73MB，PSRAM 空闲 ~6.4MB）。
> 复用资产：`llm_client.c` 的自建 HTTP + TOFU 指纹（哑 CA 链修复后真机验证过）、
> `audio_app_play_extern`（16k/16bit/mono 外部 PCM 播放）、`voice_memo`（10s WAV）、
> `http_dl` 线程+快照模式、`ui_kbd` raw 回调。

## 1. 目标与边界

ECS 上起**一个网关服务**，为板子提供 3 个服务：TTS 播报、语音转写、云输入法。
板子**纯客户端出站连接**（安全底线，见 FINAL_FORM §10 审计口径），不做监听；
凭据（token/指纹）只进 `tal_kv`，不进固件 strings。与既有 llm/weather 同权限级、同模式。

## 2. 总体架构

```
┌────────────────────────────── 阿里云 ECS（公网 IP）──────────────────────────────┐
│  安全组/iptables：仅放行 8443/tcp（国内 IP 白名单沿用 PORTS.md 的 ipset cn 惯例）   │
│                                                                                  │
│  ┌────────────── docker-compose: t5-gateway（单容器单进程 FastAPI）────────────┐  │
│  │  POST /v1/ping /v1/tts /v1/asr /v1/ime        token 校验 + 限流 + 并发=1   │  │
│  │  ├─ TTS: piper zh_CN-huayan-medium ──sox/ffmpeg──▶ 16k/16bit/mono WAV      │  │
│  │  ├─ ASR: funasr Paraformer(+标点)          （常驻进程，模型开机即加载）        │  │
│  │  └─ IME: 自建 Trie + 词频（词库 JSON 常驻内存）                              │  │
│  └────────────────────────────────────────────────────────────────────────────┘  │
│         ▲ HTTPS(TOFU, 8443)             ▲ HTTP+token（经 frp / 局域网）           │
└─────────┼───────────────────────────────┼───────────────────────────────────────┘
          │                               │
   ┌──────┴─────────────── 板子 ──────────┴──────────┐
   │ gateway_client.c（工作线程+信号量+状态机，抄 llm_client 模式）        │
   │   TLS: 复用 TOFU verify_cb + 哑 CA 链；HTTP 分支复用 __net_read 门控 │
   │ ui_notify（新增轻量事件层）: 工作线程 post → LVGL 心跳分发 DONE/ERR │
   │   ├─ ui_memo: "转文字"按钮 → ASR → 列表行文字                        │
   │   ├─ TTS 入口: 备忘录"朗读"/天气播报/闹钟文本                        │
   │   ├─ ui_kbd raw 模式: 拼音流 → 候选栏 9 词 → 上屏                   │
   │   └─ ui_settings: 网关 host/token/指纹/测连                         │
   └──────────────────────────────────────────────────────────────────┘
```

## 3. 通信协议

### 3.1 入口与认证

- **单一端口** 8443，FastAPI。板子两种链路：公网直连 `https://IP:8443` 走 TOFU 指纹固定
  （首次记录证书 SHA-256 存 KV `gw_pin`，变化即拒绝）；局域网/经 frp 走 `http://IP:PORT` 明文+token。
- 每请求带头 `X-T5-Token: <32位随机串>`（板子 KV `gw_token`，ECS 环境变量），缺失/不符一律 401。
- 统一响应：错误时 `{"code":<非0>,"msg":"人话错误"}`；成功时按接口返回 JSON 或二进制。
- **长任务结论：不做轮询、不做回调，全部同步请求-响应**。依据：单板单用户、服务端批处理
  （TTS ≤3s、10s 转写 ≤2s）远小于板子已有 90s 同步等待先例（llm）；回调需要板子开监听（违底线）；
  轮询徒增两端状态机。异步性由板内工作线程承担（网络同步、UI 异步），与现有架构零冲突。

### 3.2 接口字段定义

| 接口 | 请求 | 成功响应 |
|---|---|---|
| `GET /v1/ping` | 无体 | `{"code":0,"data":{"ver":"1.0","tts":true,"asr":true,"ime":true}}`（板子开机探测，逐能力位降级） |
| `POST /v1/tts` | JSON `{"text":"≤200字","voice":"","speed":1.0}` | 200：body=**WAV 二进制**（16k/16bit/mono，`Content-Type: audio/wav`，≤700KB）；非 200：JSON 错误。板子按 Content-Type 分叉 |
| `POST /v1/asr` | body=**WAV 原始字节**（44B 头+PCM，`Content-Type: audio/wav`，≤360KB，服务端校验 16k/16bit/mono） | `{"code":0,"data":{"text":"…≤500字","dur_ms":10000,"engine":"paraformer"}}` |
| `POST /v1/ime` | JSON `{"py":"nihao",` ` "ctx":["上一词"≤8个],` ` "max":9}` | `{"code":0,"data":{"cands":["你好","拟好",…],"partial":["ni","ni hao"],"id":"<回显>"}}`（cands ≤9；partial 为剩余拼音供候选栏提示） |

字段约束：TTS 文本 >200 字服务端拒绝（`code=1,msg=文本过长`）；IME 拼音串 ≤40 字符只含
`a-z`；ctx 为最近上屏词数组（≤8 项，供联想，v2 可选）。

## 4. ECS 侧设计

### 4.1 服务清单与选型

| 项 | 选型 | 理由 |
|---|---|---|
| 框架 | FastAPI + uvicorn（单进程） | 三服务同为 Python 生态，同进程省内存；开箱 JSON/流式响应 |
| TTS | **piper**（zh_CN-huayan-medium，~63MB）为主 | 离线合成无外部依赖、RTF≈0.1~0.3（1C 上 60 字 1~2s）、女声自然度可接受；输出 22.05k 由服务端重采样 16k。**edge-tts 作配置可切换备选**：音质更好（晓晓）但依赖微软在线服务，国内偶发超时，不作默认 |
| ASR | **funasr Paraformer**（+标点模型） | 中文 CER 明显优于 whisper 系（faster-whisper small 中文幻觉多、medium 在 1C 上 RTF>1，10s 音频转 10s+）；Paraformer CPU RTF≈0.1~0.15，10s 音频 1~2s；模型 ~900MB（large），紧张时降级 small（~400MB） |
| IME | **自建 Trie + 词频**（Python，词库 JSON） | libime 是 fcitx5 内嵌引擎，独立集成要拖 C++ 绑定+拼音切分依赖；google-pinyin 词库数据可导入。自建：单字/词组 Trie + 频次排序 + 音节切分（~200 行），9 候选 <50ms，完全可控 |

### 4.2 部署与资源估算（1C2G 够吗）

- docker-compose 一把起：`t5-gateway` 单容器（模型目录只读挂载、`mem_limit: 1800m`、
  `restart: unless-stopped`）+ 可选 `frpc` 旁路容器（局域网隔离时用）。
- 内存账（large 档）：系统+docker ~300MB、FastAPI+IME ~100MB、piper ~250MB、
  **funasr large ~1.2GB → 合计 ~1.85GB，2G 超**。结论：**1C2G 可用但必须二选一**：
  ① 挂 2GB swap 兜底（首次合成/转写稍慢，常驻后可接受）；② 用 paraformer-small 档（~1.05GB，推荐）。
  并发限制 **=1**（asyncio 信号量排队）：单板场景无排队体验问题，且避免模型推理内存翻倍。
- 启动：模型开机即加载（funasr 首次加载 5~10s，常驻规避冷启动）；`/v1/ping` 的能力位在模型就绪前返回 false。
- 安全：token 常量比较 + 限流（每 IP 30 req/min，超限 429）+ 日志只记接口/耗时/字节，**不打正文**；
  除 8443 外不开任何端口；模型文件只读；按量流量告警兜底防盗用。

## 5. 板子侧设计

### 5.1 gateway_client.c（新模块，抄 llm_client 骨架）

```
gateway_client.{c,h}
├─ 配置: gw_cfg_load/save（KV "gw_host"/"gw_token"/"gw_pin"，掩码显示，指纹重置）
├─ 连接: 复用 llm_client 的 __ep_parse/__tls_handshake(TOFU+哑CA)/__net_read(200ms门控)/__send_all
├─ 任务: 后台线程 + 信号量单队列；任务类型 {PING, TTS, ASR, IME}，各自状态机:
│    GW_IDLE→GW_BUSY→GW_DONE/GW_ERROR（UI 100ms lv_timer 轮询快照，同 ui_chat 惯例）
│    超时: ping 3s / ime 1.5s(重试1) / tts·asr 连接12s+总 20s（单连接挂住等结果）
├─ 结果: gw_tts_pcm(&buf,&len)（PSRAM ≤700KB，播完释放）/ gw_asr_text() /
│    gw_ime_cands(out 9 项)（互斥保护快照拷贝，同 http_dl_status 惯例）
├─ 事件: DONE/ERROR 时 ui_notify_post(...)（见 5.2），页面订阅后自行取数
└─ 降级: gw_available()（上次 ping 结果 + 距上次成功 ≤10min 缓存），UI 以此灰置按钮
```

行数预估 ~700（其中 ~350 可从 llm_client 平移）。输入法高频短请求与 TTS/ASR 长任务
共用单队列（IME 请求体 <100B、服务端 <50ms，排队无感；不做双通道，避免双 TLS 上下文）。

### 5.2 ui_notify 事件层（新增，~120 行）

现状各页各自建 timer 轮询（ui_chat/ui_memo/ui_dl 各一套）；跨页完成事件（TTS 播完、
转写完成、下载完成）无统一出口。设计：`ui_notify.{c,h}`——工作线程安全的环形事件队列
（容量 8，`ui_notify_post(id, arg)`），LVGL 现有 1s 心跳（`__ui_1s_cb`）内分发
`UI_NOTIFY_GW_TTS_DONE / GW_ASR_DONE / GW_ASR_ERR / …` 给订阅页回调；未订阅事件丢弃。
事件只传 id + 整数参数，数据一律经各客户端模块的快照 API 取（防悬垂，M1 规矩）。

### 5.3 新 UI 挂点

| 挂点 | 改动 |
|---|---|
| 备忘录页（ui_memo） | 列表行加"转文字"按钮（行高 34 内右端 40px）；按钮行加"朗读"（未转写则灰）；转写结果存 TF `<同名>.txt` 并在行下显示首行 |
| 配置页（ui_settings） | 新增"服务网关"分组：HOST（`IP:8443` 或 `http://…`）、TOKEN（掩码）、测连、指纹重置（沿 llm 页惯例） |
| TTS 入口 | ①备忘录"朗读" ②天气页播报（v1.1） ③闹钟铃声文本（睡眠盒，v2） |
| 云输入法（ui_kbd） | 键盘上方候选栏（高 28px，9 候选横排 + 翻页）；raw 模式拼音流 500ms 静默或空格触发；点候选上屏、回车上屏原文拼音 |

## 6. 音频格式决策

- **TTS 输出：服务端转码**，板子只认 16k/16bit/mono。piper 原生 22.05kHz → ECS 上 sox/ffmpeg
  重采样为 16k mono WAV（~1ms 级开销），板子 `audio_app_play_extern` 直接播，零新解码代码。
  >700KB（约 >20s 语音）服务端拒绝——板子 PSRAM 播放缓冲上限 320KB 是硬约束，
  **TTS 文本限 60 字（约 15s ≈ 480KB）**，超长文本由板子分段请求顺序播。
- **录音上传：WAV 直传，不压缩**。10s=320KB：Wi-Fi 实测速率下 <1s；未来 CAT1 上行 1Mbps
  ≈ 2.6s + TLS 握手开销 ~3s 总计，可接受。板子无现成 opus/speex 编码器，压缩收益（省 2s）
  不抵新编解码器集成成本与风险。直传即现状格式，零转换。

## 7. 失败与降级（ECS 不可达时）

| 功能 | 降级表现 |
|---|---|
| 云输入法 | **退回英文键盘**：IME 失败 1 次（1.5s 超时）后本次会话直通英文（raw 字符直接上屏），状态栏提示"云输入不可用"；恢复由下次 ping 成功触发。键盘永不因网络阻塞按键 |
| 语音转写 | "转文字"按钮灰置（`gw_available()==false`）；转写失败行内提示中文错误（超时/指纹不符/token 错），录音文件不受影响 |
| TTS | 播本地提示音（现有铃声 PCM 链路）替代；天气播报跳过；闹钟回退内置铃声 |
| 配置页 | 测连给出具体人话错误（解析失败/Wi-Fi 不通/指纹不符/token 被拒），与 llm 页错误文案同风格 |

## 8. 分阶段实施（行数级估算）

| 阶段 | 内容 | 板子侧 | ECS 侧 | 验收 |
|---|---|---|---|---|
| G0 网关骨架 | compose+FastAPI+token+限流+ping；板子 gateway_client 骨架+配置页+测连 | ~450 行 | ~150 行 | 测连按钮真机显示 code=0 |
| G1 TTS | piper+重采样；板子播报链路+ui_notify | ~400 行 | ~120 行 | 备忘录"朗读"出声，TOFU 指纹落 KV |
| G2 ASR | funasr 接入；备忘录"转文字" | ~250 行 | ~100 行 | 10s 录音 → 文字 ≤3s |
| G3 IME | Trie+词库构建脚本；候选栏+ui_kbd 接入 | ~400 行 | ~300 行（含词库脚本） | 拼音 9 候选 <1s 出词 |

依赖顺序 G0→G1→G2→G3（G3 可与 G2 并行）。G1 引入 ui_notify，后续 DONE 事件统一走它。

## 9. 风险清单

| 风险 | 评估 | 对策 |
|---|---|---|
| TTS 延迟 | 60 字 piper 1C 1~2s + 转码 + 网络 ≈ **2~4s**（可接受）；edge-tts 依赖微软可达，国内偶发 >5s | 默认 piper；文本限 60 字；UI"生成中…"；备选后端切换 |
| ASR 冷启动 | funasr 首次加载 5~10s | 模型常驻，预加载完才置能力位 |
| 1C2G 内存 | large 档 ~1.85GB 超 2G | small 档或 2GB swap；并发=1 |
| ECS 流量费用 | 320KB/次 ×50 次/天 ≈ 16MB/天，按量忽略；**盗用才是真风险** | token+限流+IP 白名单+按量告警 |
| Token 管理 | 泄漏 = 白嫖算力/流量 | KV 存储不进 strings（沿 7.6 约定）；泄漏处置 = ECS 改环境变量 + 板子重填 |
| TOFU 指纹 | ECS 换证书/IP 后板子拒绝连接 | 配置页"指纹重置"（llm 同款）；错误文案指路 |
| frp 链路 | 局域网隔离时 HTTP 明文经 frp | 隧道在内网侧；公网仅暴露 8443（TLS）；PORTS.md 登记 |
| 单核排队 | 三服务共用单队列 | TTS/ASR 期间 IME 最多排队 1 个，超时直通英文 |

---

## 实施检查单（按序勾选）

**G0 骨架**
- [x] ECS：docker-compose.yml + Dockerfile（python3.11-slim），单容器，mem_limit 1800m
- [x] ECS：FastAPI `/v1/ping /v1/tts /v1/asr /v1/ime`，token 常量比较中间件，30 req/min 限流
- [ ] ECS：8443 仅一个端口，iptables ipset cn 白名单沿用，PORTS.md 登记（**本地 docker 已验证；iptables/公网白名单未做**；PORTS.md 已登记为待部署）
- [x] 板子：gateway_client.c 骨架（线程/队列/状态机/KV 三键），llm_client 平移部分先过编译
- [x] 板子：TOFU 复用验证——哑 CA 链 + verify_cb 模式抄到位（防 -0x7680 复发）
- [x] 板子：配置页"服务网关"分组（HOST/TOKEN/测连/指纹重置），token 掩码显示
- [ ] 板子：strings 检查——`gw_token` 值不在 bin（沿 FINAL_FORM §7.3 流程）（**未做；token 在 KV 不进 strings，但未跑 strings 复核**）

**G1 TTS**
- [x] ECS：piper 模型（zh_CN-huayan-medium）下载入镜像/挂载，常驻加载
- [x] ECS：22.05k→16k mono 重采样 + WAV 头校验；>480KB 拒绝
- [x] 板子：ui_notify.c/h 事件层（队列 8 + 1s 心跳分发）落地
- [x] 板子：备忘录"朗读"按钮 + GW_TTS_DONE 事件 + audio_app_play_extern 播完释放 PSRAM
- [ ] 板子：60 字文本限制 + 分段顺序播（**60 字限制已实现（GW_TTS_TEXT_MAX=60）；分段未实现，超长拒绝**）
- [ ] 真机：Wi-Fi 下端到端 ≤4s 出声；TOFU 首次记录→改证书被拒→重置恢复

**G2 ASR**
- [x] ECS：funasr paraformer（small/large 按内存定）+ 标点模型；并发=1 信号量
- [x] 板子：备忘录行"转文字"→ WAV 直传 → 结果存 `<同名>.txt` + 行下显示
- [x] 板子：失败降级——按钮灰置/错误文案；录音文件完整性不受失败影响
- [ ] 板子：ECS 真实 funasr 模型端到端验证（**代码已接入；模型未下载，仅 mock 单测通过，真实模型未验证**）
- [ ] 真机：10s 录音 ≤3s 出文字（不含上传）

**G3 云输入法**
- [x] ECS：词库构建脚本（google-pinyin/开源词频 → Trie JSON）+ `/v1/ime` 实现
- [x] 板子：候选栏 UI（9 词 + 翻页）+ ui_kbd raw 拼音流（500ms 静默/空格触发）
- [x] 板子：降级——1.5s 超时直通英文，永不禁键
- [ ] 真机：按键→候选 <1s；上屏/回退/翻页不丢字

**通用**
- [x] 每个 DONE 事件都有 ERROR 分支（ui_notify 双事件）
- [ ] ECS 不可达演练：断网后三功能各自降级表现逐项核对 §7
- [ ] ECS 流量告警阈值设置（如日 500MB）
