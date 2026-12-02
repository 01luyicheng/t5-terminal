# 修复报告：gateway_client 契约化整改（阶段 1-B）

> 日期：2026-12-02 · 范围：`src/TuyaOpen/apps/t5_terminal/src/gateway_client.{c,h}` 及
> 必要调用点（`ui_memo.c` / `ui_kbd.c` / `ui_settings.c`）· 权威契约：
> `docs/audit/26_gateway_contract.md`（先定契约后写码）。
>
> **本批未真机验证、未烧录、未占串口、未联网**。所有结论止于源码核对 + 编译 +
> 服务端 pytest；真机行为（TLS 代理链路、真实 ECS、音频出声/转写）未验证。

## 0. 方法：先契约后修码

1. 读 `docs/ecs_gateway_design.md §3`、`gateway/app/main.py`、`middleware.py`、
   `engines/ime_engine.py`、`tts_engine.py`、`asr_service.py`，把 4 个端点的报文
   逐字段写进 `26_gateway_contract.md`（方法/路径/头/请求体字段类型必填约束/
   响应体/错误码/HTTP 状态码），并裁定三处两端脑补：
   - `partial` = **string 数组**（前缀音节，非翻页 offset、非 TTS 流式）；
   - TTS WAV = RIFF 容器，`data` 块偏移**不定**（ffmpeg 会插 `LIST/INFOISFT`，
     实测 78B），设备端必须按 chunk 解析，不得硬编码 44；
   - TLS = 设备默认 HTTPS+TOFU，服务端只监听明文 8443，**公网 TLS 终止在仓库外的
     边缘代理（frps/caddy）**，局域网直连必须 `http://IP:8443`。
   - IME **v1 不支持翻页/offset**（`ime_engine.py` 无 offset 参数），设备端不发。
2. 以契约为准逐条校验设备端报文构造与服务端解析，发现并修正的偏差见 §2。
3. 服务端未改（契约与现有实现一致），pytest 20 passed 复核。

## 1. 六条主因修复（原 → 新 → 为什么）

| # | 位置 | 原 | 新 | 为什么 |
|---|---|---|---|---|
| 1 | `__ep_parse`（`gateway_client.c`） | `ep->path` 缺省 `"/"`，与端点路径 `"/v1/ping"` 拼成 `//v1/ping` | `ep->path` 存**前缀且永不带尾 `/`**，缺省空串；用户填 `/base/` 规范化为 `/base` | Starlette 不折叠双斜杠，`//v1/*` 实测 404。只改这一处（前缀规范化），端点路径统一以 `/` 开头，语义清晰 |
| 2 | `gw_cfg_load(..., NULL, 0)` 4 个提交入口 | `gw_ping/gw_tts/gw_asr/gw_ime` 传 `token=NULL, 0`；`gw_cfg_load` 判空直接 `-1`，命中 `out_len-1` 还会下溢 | 四处均分配 `char token[GW_TOKEN_MAX+1]` 并传有效长度（与 `__run_*` 一致） | 配置加载不再无条件失败；`out_len=0` 的 `len > out_len-1` 无符号下溢隐患一并消除 |
| 3 | `__send_request` 无体分支 | 写入 `"\r\n"` 但**未计入 `hlen`**，GET 请求头无终止空行 | `h2=snprintf(...); hlen+=h2`，带边界检查 | HTTP/1.1 头必须以 `\r\n\r\n` 终止，ping 否则等超时 |
| 4 | 工作线程尾部 | `GW_DONE/GW_ERROR` 全文件零赋值，`s_state` 永停 `GW_BUSY` | 任务结束按 `is_err` 置 `GW_ERROR`/`GW_DONE`，再发 `ui_notify_post`；UI `gw_ack()` 回 `IDLE` | 三处 UI 轮询（settings/memo/kbd）以 BUSY 早退，否则永久"进行中"；`gw_ack` 不再是死分支 |
| 5 | `gw_ping` | `return __begin(GW_TASK_PING)`，从不 post 信号量 | `__begin` 成功后 `__gw_post()` | 工作线程不唤醒 → ping 永不执行、停在 BUSY |
| 6 | `gw_asr` | 只存调用方裸指针 `s_job_wav=wav`，`ui_memo` 返回即 `tal_psram_free` → UAF | 提交时 `tal_psram_malloc(len)` + `memcpy`，模块持有 PSRAM 副本；`__run_asr` 消费完释放；签名加 `uint32_t *gen` 出参 | 修 UAF；同时补 gen 出参，避免"修好 `s_job_gen` 后 ASR 必败"的修复顺序陷阱（17_复核 §3.2） |

## 2. 契约一致性修复（以 `26_gateway_contract.md` 为准）

| 位置 | 原 | 新 | 依据 |
|---|---|---|---|
| `__begin` | `s_job_gen` 零赋值（TTS/IME 结果 `gen` 过滤恒失败） | `s_job_gen = s_gen;` | 契约 §9；17_复核 §3.2 |
| `__run_tts` WAV 剥头 | 固定 `skip=44`，把 ffmpeg 的 `LIST/INFOISFT` 元数据当 PCM 播 | 新增 `__wav_data_span()` 遍历 RIFF chunk 找 `data`，按实收钳制长度；非 WAV 整段兜底 | 契约 §5；18_复核 §4.9（实测 data 偏移 78B） |
| `__run_ime` partial | `cJSON_IsString(partial)` 恒 false，恒清空 | `cJSON_IsArray` + 逐项 `cJSON_IsString`，以空格拼接进 `s_ime_partial` | 契约 §4；`ime_engine.py` 返回 `list[str]` |
| IME 请求体 ctx | `(i>0)?"\",\"":""` 与 `\"%s\"` 叠成 `,""x""` 非法 JSON | 分隔符与引号分离；ctx 项按 `"`/`\` 转义 | 契约 §4；服务端 `_read_json` 吞异常会静默空候选 |
| `gw_ime` ctx 空项 | `ctx[k]==NULL` 跳过写入但仍计入 `ctx_n`，残留旧联想词 | 只把非 NULL 项紧凑写入并计数 | 契约 §4；17_复核 §7.4 |
| `ui_kbd.c` ×2 提交点 | `char[8][16]` 强转 `const char *const *` → `gw_ime` 解引用拼音字节当指针（HardFault） | 新增 `ime_gw_submit()` 构造 `const char *ptrs[8]` 后调用 | 17_复核 §4.1 额外独立阻断；契约 §4"ctx 必须是指针数组" |
| `ui_memo.c` ASR | `gw_asr(wav, wlen)` + `gw_asr_text(...,0)`（靠 0 侥幸匹配） | `gw_asr(wav,wlen,&gen)` 存 `g_asr_gen`，快照按 gen 取 | 契约 §3/§9；配合 `s_job_gen` 赋值 |
| `ui_settings.c` 测连 | 消费快照后不 `gw_ack` | `gw_test_poll` 完成分支补 `gw_ack()` | 契约 §9 状态机闭环 |
| ASR 请求 Host 头 | `Host: <host>` 缺 `:port` | 与 `__send_request` 同口径：非默认端口带 `%u` | 契约 §1 |
| TTS 请求体缓冲 | `body[128]`（60B 全转义时 ~155B 会被截断） | `body[GW_TTS_TEXT_MAX*2+64]`（184B） | 契约 §2 请求体完整性 |

**未改项（有意保留）**：
- 设备端 ping 只判成功、不解析 `data` 能力位（契约 §1 明确为 v1.1 展示项）；
- 设备端默认 HTTPS 8443、服务端监听明文 8443：契约 §6 裁定为"边缘 TLS 代理"，
  属部署清单缺口，**本批不改代码**；
- 限流 XFF 逻辑（13-P1-5，服务端已知项，不在本批范围）。

## 3. 改动文件与处数（构建源）

| 文件 | 处数 | 要点 |
|---|---|---|
| `gateway_client.c` | 15 | 六主因 + 契约一致性（见 §1/§2） |
| `gateway_client.h` | 4 | 头注释（输入拷贝契约/partial 数组）、`GW_TTS_TEXT_MAX` 注释改"字节"、`gw_asr` 签名加 `gen` 并改 WAV 分工说明、`gw_ime_cands` partial 注释 |
| `ui_memo.c` | 4 | 新增 `g_asr_gen` 声明/复位、`gw_asr(...,&gen)`、`gw_asr_text(...,g_asr_gen)` |
| `ui_kbd.c` | 3 | 新增 `ime_gw_submit()`、两处调用改为它（消除 2D 数组强转） |
| `ui_settings.c` | 1 | `gw_test_poll` 补 `gw_ack()` |

未新增源文件；未改 `soak_cfg.h`；未重构公共层。

## 4. 镜像同步（硬要求）

构建源 → `src/t5_terminal/` 逐字节同步，`cmp` 全部一致：

```
gateway_client.c   SAME
gateway_client.h   SAME
ui_memo.c          SAME
ui_kbd.c           SAME
ui_settings.c      SAME
```

（`ui_kbd.c` 虽不在任务点名的同步清单内，但为保持"阶段 0 建立的镜像一致性"一并同步；
`ui_settings.c` 本批仅 1 行 `gw_ack`，其余未动。）

## 5. 编译验证

```
cd src/TuyaOpen && source ./export.sh
cd apps/t5_terminal && flock /tmp/t5_build.lock ../../.venv/bin/python ../../tos.py build
```

结果：**BUILD SUCCESS**，产物 `dist/t5_terminal_0.13.0/t5_terminal_QIO_0.13.0.bin`
（版本 **0.13.0 不变**）。注：`export.sh` 末尾的 `exit` 在 zsh 下返回 127 属
脚本环境噪声，构建本身成功。

## 6. 服务端改动与 pytest

- **服务端零改动**：契约与 `main.py`/`middleware.py` 现实现一致（路由、`X-T5-Token`、
  业务错误 200+`{code,msg}`、`partial` 数组、`data` 块偏移、明文 8443）。
- `cd gateway && .venv/bin/python -m pytest -q -p no:warnings` → **20 passed**
  （退出码 0，与 18_复核记录一致）。无服务端回归。

## 7. 未真机验证声明

本批**未上板、未烧录、未占串口、未联网**。以下均**未经真机验证**，仅完成源码级
契约核对与编译：

1. `//v1/*` 双斜杠已在服务端 ASGI 层被 18_复核实测 404，修复后设备端拼出 `/v1/*`
   未做端到端抓包；
2. TLS 公网链路依赖仓库外的边缘代理（frps/caddy）终止证书，本仓库无该组件，
   TOFU 指纹对代理证书的固定未验证；
3. TTS `data` 块偏移解析按 RIFF 规范实现，未用真实 piper/ffmpeg 输出上板播放验证；
4. ASR WAV 副本（PSRAM 360KB）在真机的分配成功率、与 TTS 700KB 并发占用未实测；
5. IME `partial` 数组拼接、候选栏显示、翻页仍为 v2 未验证；
6. 状态机 DONE/ERROR → `gw_ack` → IDLE 的三页轮询闭环、`gw_available()` 灰置
   未在真机走完一轮。

以上需在硬件恢复后按 `docs/manual_test_plan.md` 的网关用例逐项复测。
