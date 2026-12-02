# Gateway 服务端审计报告

> 审计对象：`gateway/`（FastAPI 服务网关，v0.13.0）＋ 设备端对端 `src/TuyaOpen/apps/t5_terminal/src/gateway_client.c/.h` 契约对照
> 日期：2026-12-01 · 方式：纯只读代码审计 + 只读运行 pytest / ruff / mypy + 本地内存级 ASGI/h11 实验（未启动服务器、未联网、未改动仓库文件）

---

## 0. 审计范围与方法

**读了什么**（全部逐行读完）：

- 服务端：`gateway/app/main.py(175)`、`middleware.py(104)`、`config.py(79)`、`errors.py(48)`、`engines/tts_engine.py(217)`、`ime_engine.py(182)`、`asr_engine.py(98)`、`asr_service.py(87)`、`tts_service.py(44)`、`engines/__init__.py(42)`
- 测试：`tests/test_gateway.py(139)`、`conftest.py(72)`、`test_rate_limit.py(25)`（读 `conftest.py` 确认夹具为纯本地装配、无网络后才运行 pytest）
- 脚本与部署：`scripts/build_ime_dict.py(100)`、`scripts/ime_seed.py(77)`、`scripts/smoke.sh(72)`、`Dockerfile`、`docker-compose.yml`、`pyproject.toml`、`requirements.txt`、`.dockerignore`、`README.md(147)`
- 设计文档：`docs/ecs_gateway_design.md`（全文）
- 设备端对端：`gateway_client.h(172)`、`gateway_client.c(1729)` 全文；调用方 `ui_memo.c`、`ui_kbd.c`、`ui_ime.c`、`ui_settings.c` 关键片段
- 数据文件：`data/ime_dict.json`（297 键 / 387 条，实测确认）

**跑了什么**（均在 `gateway/` 下、只读）：

| 工具 | 命令 | 结果摘要 |
|---|---|---|
| pytest | `.venv/bin/python -m pytest` | **20 passed**（10.05s，Python 3.14.4，289 个 DeprecationWarning 来自 starlette/fastapi 在 3.14 上的过期 API） |
| ruff（全貌） | `ruff check --select ALL --statistics app tests scripts` | 98×RUF002（中文标点噪声）、53×RUF003、51×S101（测试 assert）；真问题集中在 B904×5、PLC0415×25、F401×6、F841×2、ASYNC230×2、S603/PLW1510×4、E501×6 |
| ruff（聚焦） | `ruff check --select E,F,B,S,UP,PL,ASYNC app` | app 内 30 处命中，明细见 §4 |
| mypy | `mypy --python-executable .venv/bin/python app` | **5 errors**：`asr_engine.py:62`、`tts_engine.py:86/107/108`（None 属性访问）、`edge_tts` 缺 stub（环境性） |
| ASGI 实验 | 用 venv 内 fastapi/h11 手工构造 scope 验证路由行为 | `//v1/ping` → **404**（详见 P0-1）；h11 接受原始 target `//v1/ping` 不做归一化；uvicorn `h11_impl.py:197-210` 证实 `path = unquote(raw_path)` 原样透传 |
| ffmpeg 实验 | 本机 ffmpeg 生成 16k WAV 探测头部 | `data` chunk 起始于偏移 **78B**（RIFF12+fmt24+LIST34，`Lavf62.3.100` 元数据），非 44B（详见 P1-2） |
| git（只读） | `git status --short -- gateway/`、`git ls-files gateway/` | **`?? gateway/` —— 整个 gateway 目录未被 git 跟踪**（详见 P1-7） |

---

## 1. 代码质量

**结构与分层**：`main.py`（路由/装配）→ `engines/*_service.py`（校验/能力位）→ `engines/*_engine.py`（后端）三层清晰，`TtsEngine/AsrEngine` 用 `typing.Protocol` 定义契约，`build_tts_engine/build_asr_engine` 工厂 + `NullEngine` 兜底，是本目录做得最好的部分。`build_tts_engine` 里用 `hasattr(eng, "_probe")` 鸭子类型探测（tts_engine.py:213-214）是个小坏味道——`_probe` 应进 Protocol 或基类。

**错误处理**：模式统一（`GwError(code,msg)` + `except GwError: raise` + 宽 `except Exception` 兜底换文案），但有三个问题：
1. `main.py:162-171` `_read_json` 吞掉一切 JSON 解析错误返回 `{}`，导致设备发来畸形 JSON 时收到"文本不能为空"这种误导性错误（联调无法定位）；
2. `asr_engine.py:68-70` 识别失败误标为 `ASR_ENGINE_UNAVAILABLE(12)`（"服务暂不可用"），应给 `ASR_RECOG_FAILED(14)`，错误码语义错位；
3. `errors.py:28-29` `TTS_EMPTY_TEXT = 1` 与 `TTS_TEXT_TOO_LONG = 1` 两个错误码撞号。

**类型注解**：整体覆盖良好（dataclass + Protocol + 返回注解），mypy 实报 4 处真错：`asr_engine.py:62` `self._model.generate(...)` 与 `tts_engine.py:107/108` `self._voice.config/.synthesize` —— `_model/_voice` 声明为 `None` 且从不收窄类型，靠 `_probe()` 的运行时布尔防护，mypy 无法跟踪。

**async 与阻塞**：路由内推理均走 `asyncio.to_thread`（main.py:81/107/139），方向正确。遗留问题：
- 所有 `asyncio.to_thread` 都没有 `asyncio.wait_for` 超时（main.py:79-83、105-107），推理挂死时信号量被永久占用；
- `edge` 引擎在 worker 线程里 `asyncio.run()`（tts_engine.py:158），合法但嵌套事件循环可读性差；且 `rate=f"+{int((speed - 1.0) * 100)}%"`（tts_engine.py:140）在 speed<1.0 时生成 `"+-50%"` 这类非法参数；
- ASYNC230×2：edge 路径 async 函数内阻塞 `open`（tts_engine.py:145/149）。

**全局状态**：`SlidingWindowRateLimiter._hits` 为无界 `defaultdict(deque)`（middleware.py:30），键永不清理（详见 P0-2）；`Settings` 用 frozen dataclass，但所有默认值在**类定义（import）时**求值（config.py:36-75）——进程启动后改环境变量无效，测试里 monkeypatch 环境也不会生效，是隐性陷阱。

**引擎抽象合理性**：能力位（`ready`/`available`）探测后端真实可用性（模型文件 + import），`_probe` 惰性加载设计合理；但 `TtsService.engine_name` 返回 `"piper(off)"` 拼接串（tts_service.py:28）会原样进入 `/v1/ping` 的 `tts_engine` 字段，设备端不消费所以无实害，仍是脏输出。

---

## 2. 协议契约核对表

对照物：设备端 `gateway_client.c`（下称 .c）× 服务端 `app/main.py`（下称 main）。设计文档 `docs/ecs_gateway_design.md §3.2` 为第三方参照。

| 端点×字段 | 设备端发送/期望 | 服务端实际 | 结论 |
|---|---|---|---|
| 通用头 `X-T5-Token` | .c:808 每请求携带 | middleware.py:78-79 大小写不敏感读取 + `hmac.compare_digest` | ✅ 一致 |
| 通用：HTTP 状态语义 | 设计 §3.2："非 200：JSON 错误，TTS 按 Content-Type 分叉"；ASR/IME 期望 200+body code | main.py:174-175 业务错误**恒 HTTP 200** + body `{"code","msg"}`；middleware 401/429 是真 HTTP 状态（middleware.py:75/81） | ⚠️ 语义分裂（中间件真状态码 / 处理器伪 200）。设备端恰好按"200 分叉 + `__gw_json_code` 防御"兜住了（.c:1009、1181、1307），但 .c:1182 注释"理论不该出现"说明设备作者以为业务错误走非 200——**认知与实现相反**，属侥幸兼容 |
| 通用：请求路径 | .c:271-272 `ep->path` 默认 `"/"`；.c:806-809 `"%s %s%s"` 直接拼接 → `GET //v1/ping`；ASR 自己拼 `POST %s/v1/asr`（.c:1131-1135）同样双斜杠 | main.py:52/66/102/126 路由注册为 `/v1/ping` 等；Starlette 不折叠双斜杠（本地 ASGI 实测 404 `{"detail":"Not Found"}`） | ❌ **P0**：四个端点全部 404，全链路不可用 |
| GET /v1/ping | .c:905-916 只看 HTTP 200，**不解析 body**（能力位/code 全部丢弃） | main.py:53-63 返回 `ver/tts/asr/ime/tts_engine` | ⚠️ 能力位契约两端闲置：服务端认真算、设备端不看；降级靠 `gw_available()` 时间戳而非能力位（设计 §3.2"逐能力位降级"未实现） |
| ping 超时 | 3s（.c:53） | 服务端即时返回 | ✅ |
| POST /v1/tts 请求 | `{"text","voice":"","speed":1.0}`（.c:983）；文本 ≤**60 字节**（.h:41 `GW_TTS_TEXT_MAX 60`，.c:1523 `strlen(text)>60` 拒绝；ui_memo.c:439 按 `char[61]` 读 txt 头） | main.py:69-71 接收三字段；tts_service.py:35 限 **200 字符**（Unicode 字数） | ⚠️ 三套口径并存（60 字节 / 60 字 / 200 字）。方向安全（设备更严），但**中文 60 字节≈20 字且可能在 UTF-8 多字节中间截断 → 服务器 `json.loads` 失败 → `_read_json` 吞掉 → 回"文本不能为空"**（P1-4） |
| POST /v1/tts 响应 | WAV 二进制；**按 44B 标准头剥皮**（.c:1030-1032 只查 RIFF/WAVE 魔数即 `skip=44`） | PiperEngine 合成后必经 ffmpeg 重采样（tts_engine.py:115）；实测 ffmpeg 输出 `data` 起始于 **78B**（LIST/ISFT 元数据 chunk，本机 Lavf62.3.100） | ❌ **P1**：设备把 34B 元数据当 PCM 播（开头杂音）+ 长度错位 |
| TTS 超时 | 连接 12s + 总 20s（.c:55-56） | 服务端**无任何超时**，`infer_sem` 并发=1 被挂死请求永久占用 | ❌ 语义不匹配：设备 20s 放弃后服务端还在算，后续请求全部排队（P2-2） |
| POST /v1/asr 请求 | WAV 原始字节 ≤360KB，`Content-Type: audio/wav`（.c:1122-1143） | main.py:104 读 raw body；asr_service.py:41 `asr_max_bytes=360KB`；44B 注释但 `wave` 模块实际宽容解析；校验 16k/16bit/mono（asr_service.py:49-54） | ✅ 数值一致；⚠️ 服务端先读全量再查大小（P2-1） |
| POST /v1/asr 响应 | 只取 `data.text`（.c:1188-1195），忽略 `dur_ms/engine` | main.py:116-123 返回 `text/dur_ms/engine` | ✅ 超集无害；`text` ≤500 字（asr_service.py:67）< 设备 512B 缓冲 ✅ |
| POST /v1/ime 请求 | `{"py","ctx":[≤8],"max":9}`（.c:1259-1268） | main.py:129-131 接收三字段；`max` 钳制 ≤9（ime_engine.py:174）；**无 offset/page 字段**；ctx 透传给 suggest 后**仅作 echo 且 echo 被丢弃**（main.py:139/150-157，ime_engine.py:177/182） | ❌ **P1**：候选栏翻页（设计 §5.3、ui_kbd.c:350"翻页复位"）协议上不存在，服务端永远 ≤9 条；ctx 联想未实现（设计注明 v2 可选，但两端都传/收空） |
| POST /v1/ime 响应 `cands` | 数组 ≤9，逐项 string（.c:1320-1335） | main.py:150-157 `cands` 数组 ≤9 | ✅ |
| POST /v1/ime 响应 `partial` | **string**：.c:1336-1340 `cJSON_IsString(partial)` 才取，否则置空；ui_kbd.c:37/429 按 64B 单串显示 | **数组**：ime_engine.py:147-155 返回前缀列表（且无空格拼接，`"ni"+"hao"→"nihao"`，与设计文档 §3.2 示例 `"ni hao"` 空格分词也不同） | ❌ **P1**：类型不匹配 → `cJSON_IsString` 恒 false → **剩余拼音提示功能两端静默死亡** |
| ime 响应 `id` | 设备不读 | main.py:155 回显 py | ✅ 冗余无害 |
| ime 超时 | 1.5s（.c:54，重试1，失败降级英文） | IME 不占 `infer_sem`、<50ms | ✅ 设计合理 |
| 错误体格式 | `{"code","msg"}`，`__parse_err` 优先取 msg（.c:708-737） | 统一 `{"code","msg"}`；401/429/500 亦同构（middleware.py:100-104） | ✅ 一致（这是做得对的地方） |
| 设备侧结果过滤 gen | `s_job_gen` 声明后**从未被赋值**（.c:103，仅 939/1196/1228 读）→ 快照 gen 恒 0；而 ui_kbd.c:386 每次 `s_ime_gen++`、ui_memo.c:449 `g_gen=__gw_post()` 得 ≥1 → `gw_tts_pcm_take`/`gw_ime_cands` 的 `gen` 匹配恒失败；ASR 因 ui_memo.c:806 恰好传 0 侥幸可用 | （设备端内部缺陷，与服务端无关，但决定"部署后朗读/候选必然无效"） | ❌ **P1**（设备端内部，列入供联调参考） |

---

## 3. 安全

**token 校验**：`middleware.py:79` `hmac.compare_digest(token.encode(), self._token)` 常量时间比较 ✅；缺失/空/不符统一 401；日志只记 `bad_token ip path` 不打 token ✅。默认值 `t5-dev-token-change-me`（config.py:40）在裸跑 uvicorn（README §2）时会以弱 token 上公网——compose 路径有 `:?` 强制（docker-compose.yml:15）✅，但 Dockerfile 单跑路径无兜底。

**限流键与绕过（P0-2 核心）**：
- `middleware.py:53-55` 无条件信任 `X-Forwarded-For` 首值：**客户端可伪造**。
- `middleware.py:30-41` `_hits: defaultdict(deque)`：每请求在**认证之前**（middleware.py:71，注释自己写明"先于认证"）调用 `allow()`，新键即建；过期时间戳只对被查键 `popleft`，**键永不删除**。
- 组合后果：未认证攻击者每请求换一个随机 XFF → 每次新建约 700B 的键+deque 常驻内存，脚本打几十万请求即可逼近 `mem_limit: 1800m`（docker-compose.yml:23）触发 OOM-crash-loop。限流本身对伪造 XFF 的 IP 也完全失效。
- 缓解因素：README §6 计划 iptables cn 白名单（未做，检查单未勾）；经 frp 直连时 XFF 不存在则退化为单桶（此时又变成"所有设备共享 127.0.0.1 一个桶"）。

**请求体大小**：uvicorn 0.34.0 无默认 body 上限；`main.py:104` `await request.body()` 全量入内存后才在 `asr_service.py:41` 检查 360KB；TTS `_read_json` 同样先全量读再解析（main.py:163-169）。401 检查前确实不读 body（好），但**任何持有 token 的一方**一个 2GB POST 即可打满容器内存（P2-1）。

**超时**：服务端零请求超时（无 `wait_for`、uvicorn 无 `--timeout-headers` 之外的推理护栏），与设备端 20s 上限单边约束（P2-2）。

**SSRF**：无出站 fetch（edge-tts 仅在显式启用时连微软），无 SSRF 面 ✅。

**子进程**：`ffmpeg` 参数全部字面量 + `shutil.which` 解析，无 shell=True，用户输入（text/voice/speed）不进 argv ✅（S603/PLW1510 属噪音，但 `subprocess.run` 无 `timeout=` 参数——ffmpeg 挂死会占住 worker 线程，与 P2-2 同源）。

**落盘**：仅 tempfile（NamedTemporaryFile delete=False + finally unlink，tts_engine.py:39-62/170-189）✅；无用户输入参与路径 ✅。

**日志敏感信息**：中间件只记 method/path/状态/耗时/字节数（middleware.py:93-96）✅；`logger.info("rate_limited ip=%s path=%s")` 中 path 含 URL 编码原样文本，注入控制字符风险极低，可忽略。

**Dockerfile/compose**：非 root 用户（Dockerfile:22-25）✅、模型只读挂载 ✅、HEALTHCHECK ✅、compose 强制 token ✅；缺 TLS 终止（P1-3）、缺日志轮转配置（P2-6）、`COPY data ./data`（Dockerfile:19）把词库烤进镜像导致改词库须重建（P2-6）。`EXPOSE 8443` 与 `ports` 并存冗余（无害）。

---

## 4. 测试评估

**pytest（20 passed）覆盖了**：ping 能力位/401/403 结构、TTS 成功 WAV 头（16k/16bit/mono）、空文本、超长、错误 JSON 结构、ASR 成功/超限/坏 WAV/错采样率、IME 候选/空 py/id 回显/非法字符/超长、限流器单元（阈值+按 IP 隔离）、`/healthz` 免 token。夹具设计好：conftest 注入 MockTts/MockAsrEngine，全程不联网、不加载模型（先读后跑确认）。

**没覆盖（按风险排序）**：
1. **真实 HTTP 请求行**——所有用例走 TestClient 的规范路径，`//v1/ping` 双斜杠（P0-1）零覆盖；
2. **TTS WAV 头部布局**——test_gateway.py:41-47 只断言 wave 模块能读，没断言 data 偏移=44（P1-2 恰好漏掉）；
3. `partial` 字段类型消费（两端类型不匹配 P1-1 无一断言）；
4. XFF 伪造 / 限流器键增长（P0-2）；
5. 请求体大小上限、推理超时、并发排队；
6. edge 引擎、funasr 真实引擎（仅 mock，符合"不下载模型"约束，但意味着真实链路 0% 验证）；
7. **引擎全是 mock**：`piper` 在 venv 里已安装（pip list 确认 piper-tts 1.3.0 + 模型文件在 models/），但没有任何一个测试跑过真引擎——"20 全绿"的含金量应按此打折。

**conftest 夹具瑕疵**：conftest.py:48-52 先给 `st["tts"].engine` 赋值并写 `st["tts"]._tts_engine = ...  # 兼容`，紧接着 conftest.py:52 用新 `TtsService(MockTts(), s)` 整体覆盖 `st["tts"]`——前 4 行全是死代码；conftest.py:55 注释"已是 Funasr(available False)"与实际装配顺序绕了一圈。属"能跑但没人敢动"的夹具。

**ruff**：默认规则 30 errors（22 可自动修，本次未用 --fix）。值得修的：`B904`×5（except 内 raise 无 from）、`F401` tts_engine.py:19 `TTS_TOO_LARGE` 导入未用、`F841` asr_engine.py:68 `except Exception as e` 的 e 未用、`ASYNC230`×2、`S104` config.py:36 绑定 0.0.0.0（部署口径如此，建议注释豁免而非改码）。

**mypy**：5 errors，4 处真问题（`asr_engine.py:62`、`tts_engine.py:86/107/108`）——`_model/_voice` 应声明为 `Optional[X]` 并在 probe 成功后断言非 None，或用 `assert self._model is not None` 收窄。

---

## 5. 部署与可运维性

- **按 README 能否一键起**：venv 路径（README §2）与 compose 路径（§6）命令齐全可复制；`data/ime_dict.json` 实际存在（11KB，297 键/387 条，实测），`COPY data ./data` 可构建。阻塞点不在文档而在 P0/P1：默认链路无 TLS（P1-3）、双斜杠（P0-1），**按文档部署 + 按设备端默认配置连接 = 必然不通**。
- **models/ 管理**：.gitignore 排除 onnx ✅，compose 只读挂载 ✅，README 给出 piper 手动下载命令 ✅；但 funasr 依赖在 requirements.txt 里整段注释掉（requirements.txt:10-14），compose 默认 `T5_GW_ASR_ENGINE=paraformer` → 启动探测失败 → `asr=false`，与文档声明一致（"模型缺失即 false"），属已知缺口（"funasr 真实模型未接入"）。
- **健康检查**：`/healthz` 免 token 免限流 + Dockerfile HEALTHCHECK ✅（做得对）。
- **日志轮转**：容器无 `logging:` 配置 → json-file 默认无上限，长跑 ECS 磁盘会满；宿主 `logging.basicConfig` 也无轮转 handler。P2-6。
- **限流持久化**：纯内存单进程，重启清零——单用户场景可接受，但 P0-2 修复（换 socket 对端地址）才是正解。
- **配置来源**：全部环境变量化 ✅，但 import 时固化的坑（§1）意味着 `docker compose exec` 里改 env 不生效、必须 recreate 容器；README 未提示。
- **词库更新**：烤进镜像（Dockerfile:19），改词库 = 重 build；词库本身极小（387 条），`--extra` 扩展通道是坏的（见 P2-10），实际词量无法增长。

---

## 6. 设计问题

1. **TTS 同步 HTTP + 设备端 20s**：同步模型本身论证充分（单用户、批处理秒级、板内线程承担异步），不换 WebSocket 是对的；错的是服务端没配套——无超时 + 并发=1 全局信号量（TTS/ASR 共享，main.py:29/79/105）意味着一个挂死请求让 TTS+ASR 全瘫，而设备 20s 放弃后服务端仍在烧 CPU。**正确解法不是上 WebSocket，而是服务端加 `asyncio.wait_for` + 推理级超时**。
2. **文本长度口径**：设计文档自身就分裂——§6 说"PSRAM 播放缓冲上限 320KB 是硬约束、文本限 60 字"，§5.1 又写"PSRAM ≤700KB"；实现落点是服务端 700KB/200 字 + 设备端 60 **字节**。三处没有一处对齐，P1-4 是它的直接产物。
3. **ASR 直传 WAV**：360KB 两端一致、理由充分（无现成编码器、收益不抵成本），✅ 认可设计；风险在 funasr 接口未真机验证（P2-3）。
4. **IME 字典构建**：seed 387 条只够演示；`build_ime_dict.py --extra` 的 `_pinyin_of_word` 恒返回 `[]`（build_ime_dict.py:72-73）→ extra 词全部落进空键 `""` → **扩展词库通道静默失效**（P2-10）；查询端无整词组合（"nihao"只能命中词典里显式的整词键），词库不扩就是天花板。
5. **版本/兼容协商**：`ver:"1.0"` 硬编码 + app version "0.13.0" 两套并存；设备端不读 ver 也不读能力位——所谓协商实际是"单方面广播、单方面不看"。未来任何字段变更都没有兼容性护栏。
6. **为什么不用 WebSocket/分块**：结论是本审计认可的——分块对流式 TTS 有意义，但设备端 `audio_app_play_extern` 需要"整段 PCM"的现有链路，且单用户下收益不抵两端状态机复杂度；真正该做的分块是"长文本分段请求"（设计 §6，设备端"分段未实现"，检查单已自曝）。

---

## 7. 发现清单

### [P0] 设备端请求行恒为双斜杠 `//v1/...`，服务端全部 404——部署后网关全功能不可用
- **类别**：架构割裂（两端契约）
- **位置**：设备 `gateway_client.c:271-272`（`ep->path` 默认 `"/"`）+ `:806-809`（`"%s %s%s"` 拼 `//v1/ping`）+ `:1131-1135`（`POST %s/v1/asr` 同病）；服务端 `app/main.py:52/66/102/126`（路由 `/v1/...`）
- **现象**：无 scheme 的 host（`IP:8443`）与带 `/` 的 host 两种填法都产出 `//v1/xxx`。实测证据链：h11 接受原始 target `//v1/ping`（不报 400）；uvicorn `h11_impl.py:197-210` `path = unquote(raw_path)` 原样透传；FastAPI 0.115.6 下手工 ASGI scope `path='//v1/ping'` → **404 `{"detail":"Not Found"}`**。
- **后果**：测连恒显示"请求被拒（HTTP 404）"，TTS/ASR/IME 全部不可用。
- **根因**：契约没定义就两头各写；端到端从未真机联测（检查单所有"真机"项未勾）；服务端也没有对异常路径做归一化防御。
- **建议**：两端都修——设备端 `__ep_parse` 把根路径置空（或 `__send_request` 拼接前 strip 尾斜杠）；服务端中间件对 `scope['path']` 折叠重复前导斜杠（兼容老固件）。并新增一条用原始 socket/TestClient 模拟裸请求行的端到端测试。
- **信心**：高（有本地实测）

### [P0] 限流键无界增长 + 无条件信任 X-Forwarded-For → 未认证远程内存耗尽
- **类别**：安全
- **位置**：`app/middleware.py:53-55`（信任 XFF 首值）、`:30`（`defaultdict(deque)` 无界）、`:71`（认证前调用 `allow`）
- **现象**：`allow()` 对每个非 healthz 请求执行且先于 token 校验；每个新 XFF 值新建常驻条目，过期条目只清时间戳、键永不删除。
- **后果**：未认证攻击者每请求换一个 XFF，数十万请求即耗尽 `mem_limit: 1800m` → crash-loop；同时真实限流被伪造 XFF 完全绕过（token 暴力枚举速度不受限，尽管 128bit token 使枚举不现实）。
- **根因**：单用户思维写的限流器直接上公网；没有"信任边界"概念（XFF 只能信受控反代）。
- **建议**：`_client_ip` 默认取 `request.client.host`，仅当配置了受信代理数时才解析 XFF 尾值；`allow()` 里顺手清理空 deque 或定期收缩 dict；对 /healthz 以外的路径在 401 前也保持限流（现设计如此，保留）。
- **信心**：高

### [P1] IME `partial` 字段两端类型不匹配，剩余拼音提示功能静默死亡
- **类别**：架构割裂（契约）
- **位置**：服务端 `app/engines/ime_engine.py:147-155`（返回 list）+ `app/main.py:150-157`（`"partial": partials` 数组）；设备 `gateway_client.c:1336-1340`（`cJSON_IsString(partial)` 才取）+ `ui_kbd.c:37/429`（64B 单串显示）；设计文档 §3.2 示例又写数组且带空格
- **现象**：三方各写一套（设计=数组`"ni hao"`、服务端=数组`"nihao"`、设备=string）。
- **后果**：设备 `s_ime_partial` 恒为空 → 候选栏右侧剩余拼音提示永不显示；无报错无日志。
- **根因**：契约没定义就两头各写；服务端测试（test_gateway.py:119-121）只断言了 `id` 回显，没断言 `partial` 被正确消费。
- **建议**：定一个类型（建议 string，设备端解析已按 string 写死且 UI 只需一串）；服务端 `"".join(seg 前缀)` 或 `py[len(已消费):]`；设计文档同步修订。
- **信心**：高

### [P1] TTS WAV 经 ffmpeg 后头部非 44B，设备剥 44B 把元数据当 PCM 播
- **类别**：架构割裂（契约）/ 交互体验
- **位置**：服务端 `app/engines/tts_engine.py:44-49`（ffmpeg 重采样无 `-bitexact`）+ `:115`；设备 `gateway_client.c:1030-1035`（查魔数后固定 `skip=44`）
- **现象**：本机 ffmpeg（Lavf62.3.100）实测输出 `RIFF(12)+fmt(24)+LIST(34)`，`data` 起始于偏移 78B；ECS 镜像内 ffmpeg 版本会不同但默认都会写 LIST/INFO 元数据 chunk。
- **后果**：34B 的 `LIST...INFOISFTLavf62.3.100` 被当作 17 个 PCM 样本播放——每次朗读开头"嗒"声；总时长/字节数错位。
- **根因**：服务端注释声称"44B 标准头"（gateway_client.c:1023 同样假设），但没有人为 ffmpeg 的默认行为背书；服务端测试只断言 `wave` 模块可读，读不出这个问题。
- **建议**：服务端 ffmpeg 加 `-fflags +bitexact -map_metadata -1`（一行修复，data 回到 44B）；或设备端解析 chunk 表定位 `data`；测试加"data 偏移==44"断言。
- **信心**：高（本机实测）

### [P1] 服务端无 TLS：设备默认 HTTPS+TOFU，服务端纯 HTTP——默认链路握手必失败
- **类别**：安全 / 架构割裂
- **位置**：设备 `gateway_client.c:269-270`（无 scheme 默认 `ep->tls=true`、port 8443）；服务端 `Dockerfile:39`（uvicorn 裸 HTTP）+ docker-compose.yml（无 TLS 终止）；设计文档 §3.1/§9 声称"公网直连 https://IP:8443 走 TOFU"
- **现象**：板子按设计默认填 `IP:8443` → 发起 TLS 握手 → 对面是明文 HTTP → 握手失败（或误配 `http://` 后 token 明文过公网）。
- **后果**：TOFU 指纹机制（设备端已完整实现，.c:346-377）服务端没有对端物；退回明文则 token 可被链路窃听。
- **根因**：先写设备端再补服务端，服务端停在 G0 骨架；安全设计只做了一半。
- **建议**：uvicorn 挂证书（或前置 caddy/nginx 做 TLS 终止，frps 侧只透传）；README 部署章节补证书签发/TOFU 首连流程。
- **信心**：高

### [P1] TTS 文本按字节截断中文 + 服务端吞 JSON 错误 → 朗读中文大概率报"文本不能为空"
- **类别**：交互体验 / 契约
- **位置**：设备 `gateway_client.h:41`（`GW_TTS_TEXT_MAX 60` 语义含糊）+ `gateway_client.c:1523`（`strlen(text)>60`）+ `ui_memo.c:439`（`char text[61]` 读 txt 头 60 **字节**）；服务端 `app/main.py:162-171`（JSON 解析失败静默返回 `{}`）
- **现象**：中文 UTF-8 3 字节/字：60 字节≈20 字，且第 60 字节可能落在多字节中间 → 非法 UTF-8 进 JSON → 服务端 `json.loads` 抛异常 → `_read_json` 吞掉 → 按 `text=""` 处理。
- **后果**：设备显示"文本不能为空"（错误归因完全误导）；即使没截断，60 字节≈20 字也远小于双方宣称的"60 字"。
- **根因**：三个口径（60 字节/60 字/200 字）从未对齐；服务端吞错放大了排查难度。
- **建议**：设备端按字符数（跳过 UTF-8 连续字节）截断；服务端 `_read_json` 失败时返回 `code=400,"请求体不是合法 JSON"`。
- **信心**：中高（截断路径确定，"设备真按字节截"有 .c:1523 佐证）

### [P1] IME 翻页无 offset 协议：服务端 `max` 钳制 ≤9 且无分页参数，候选翻页形同虚设
- **类别**：交互体验 / 契约（已知缺口，本次确认属实并定位两端证据）
- **位置**：服务端 `app/main.py:126-131`（无 offset）+ `app/engines/ime_engine.py:173-174`（`min(max(1,max_c),9)`）；设备 `ui_kbd.c:350`（上屏后"翻页复位"）、设计 §5.3（"9 候选横排 + 翻页"）
- **后果**：用户永远只能在前 9 个候选里选；长尾词（人名/生词）打不出。
- **根因**：UI 设计了翻页，协议没有对应字段——典型的"先写设备端再补服务端"。
- **建议**：`/v1/ime` 增加 `"page":N` 或 `"offset":N`，服务端按词频切片返回；或短期先去掉翻页 UI 免得误导用户。
- **信心**：高

### [P1] 设备端任务代数 `s_job_gen` 从未赋值：TTS/IME 快照取数恒失败（ASR 侥幸可用）
- **类别**：代码缺陷（设备端内部，联调必踩）
- **位置**：设备 `gateway_client.c:103`（声明）、`:1490`（`__begin` 只 `s_gen++` 不写 `s_job_gen`）、`:939/1196/1228`（只读）；调用方 `ui_kbd.c:386`（`s_ime_gen++`）、`ui_memo.c:449`（`g_gen=__gw_post()` ≥1）、`ui_memo.c:806`（ASR 恰好传 0）
- **后果**：`gw_tts_pcm_take(gen)` / `gw_ime_cands(gen)` 的 gen 匹配恒 false → 朗读永不出声、候选栏永不出现（即使 P0-1 修复后）；ASR 因 UI 传 0 而工作，极具迷惑性。
- **根因**：`__begin` 与 `__gw_post` 之间漏了 `s_job_gen = s_gen;`——先写设备端、无联测的又一产物。
- **建议**：`__begin` 内补 `s_job_gen = s_gen;`；快照 API 的 gen 语义加注释。
- **信心**：高（grep 全文确认无写入点）

### [P1] 整个 gateway/ 目录未被 git 跟踪，服务端资产是单机孤本
- **类别**：工程卫生
- **位置**：`git status --short -- gateway/` → `?? gateway/`；`git ls-files gateway/` → 0 个文件
- **现象**：代码、词库、Dockerfile、README 全部未提交；.gitignore 只写了排除规则（`.gitignore:35-39`）。
- **后果**：误删/换机即全失；审计与协作无版本可溯；"尚未部署 ECS"状态下这是唯一副本。
- **根因**：工作流问题——只加了 ignore 没加代码。
- **建议**：立即 `git add gateway/`（ignore 规则会自动滤掉 models/.venv）；词库 JSON 应入版本库。
- **信心**：高

### [P2] 服务端无请求体大小上限：持 token 者一个请求即可打满内存
- **类别**：安全 / 性能稳定性
- **位置**：`app/main.py:104`（`await request.body()`）+ `:163-169`；`app/engines/asr_service.py:41`（读完后才查 360KB）
- **后果**：uvicorn 0.34.0 无默认 body 上限；2GB POST → OOM。需持有 token（中间件 401 前不读 body），风险降级但存在。
- **根因**：把"设备是可信的"当成了边界。
- **建议**：中间件预检 `Content-Length`（>361KB 直接 413）；`request.stream()` 分块累计到上限即断。
- **信心**：高

### [P2] 推理无超时：semaphore 可被单个挂死请求永久占用，TTS/ASR 全瘫
- **类别**：性能稳定性 / 可运维性
- **位置**：`app/main.py:79-83/105-107`（无 `wait_for`）；`app/engines/tts_engine.py:44-51`（`subprocess.run` 无 `timeout=`）
- **后果**：设备 20s 放弃后服务端继续算；piper/ffmpeg 一旦挂死，并发=1 信号量永不释放，后续请求全部排队超时——设备端表现是"网关坏了"。
- **根因**：只设计了设备端超时，服务端单向信任。
- **建议**：`async with infer_sem` 内 `asyncio.wait_for(to_thread(...), timeout=25)`；`subprocess.run(..., timeout=10)`。
- **信心**：高

### [P2] funasr 接口未验证：bytes 直传 `model.generate` 疑似不可用；识别失败误报"服务暂不可用"
- **类别**：代码缺陷（未验证路径）
- **位置**：`app/engines/asr_engine.py:62`（`generate(input=pcm16k_mono)`，bytes 非 funasr 支持类型，需 `np.frombuffer`）、`:68-70`（识别失败 raise `ASR_ENGINE_UNAVAILABLE(12)`）
- **后果**：funasr 真实接入后大概率每个请求都报错；且错误码 12（"服务暂不可用"）与 14（"转写失败"）语义错位，误导排障。mypy `asr_engine.py:62` 同点报 None 属性。
- **根因**：引擎只被 mock 测过（项目记忆自认"真实模型未接入"）。
- **建议**：接入时先写一条真模型冒烟；错误码改 `ASR_RECOG_FAILED`。
- **信心**：中（funasr 接口行为待部署验证）

### [P2] TTS speed 无钳制：edge 引擎负速率生成非法参数；极端 speed 可造成 CPU 放大
- **类别**：代码缺陷 / 性能稳定性
- **位置**：`app/main.py:74-77`（float 直通）+ `app/engines/tts_engine.py:140`（`f"+{int((speed-1.0)*100)}%"` → speed<1 得 `"+-50%"`）+ `app/engines/tts_service.py:40`
- **后果**：edge 路径 speed<1.0 必失败；piper 路径 speed→0 可让单请求合成数小时音频，烧满并发=1 的窗口（限流 30/min 管不住单请求时长）。
- **建议**：服务端钳制 `0.5 ≤ speed ≤ 3.0`，越界回默认并记 debug。
- **信心**：中高

### [P2] 默认 token 弱值在裸跑路径无兜底
- **类别**：安全
- **位置**：`app/config.py:40`（`"t5-dev-token-change-me"`）+ README §2（裸 uvicorn 流程不含强 token 生成以外告警）
- **后果**：跳过 compose 直接 `uvicorn` 上公网 = 弱 token。compose 路径有 `:?` 强制 ✅，裸跑无。
- **建议**：`load_settings()` 检测到默认值且 `host==0.0.0.0` 时打 WARNING 日志。
- **信心**：高

### [P2] 日志无轮转 + 词库烤进镜像：长跑 ECS 磁盘满、改词库须重建
- **类别**：可运维性
- **位置**：`docker-compose.yml`（无 `logging:` 段）；`Dockerfile:19`（`COPY data ./data`）
- **建议**：compose 加 `logging: {driver: json-file, options: {max-size: 10m, max-file: 3}}`；词库改 volume 挂载。
- **信心**：高

### [P2] 能力位契约两端闲置：服务端认真算、设备端不看
- **类别**：架构割裂（低危）
- **位置**：`app/main.py:53-63`（ver/tts/asr/ime）× `gateway_client.c:905-916`（只判 HTTP 200）
- **后果**：ASR 不可用要等用户点"转文字"才发现；设计 §3.2"逐能力位降级"未实现（设备靠 `gw_available()` 时间戳近似）。
- **建议**：设备端 ping 解析能力位驱动按钮灰置；或服务端删字段减负（二选一，先定契约）。
- **信心**：高

### [P2] 配置在 import 时固化：运行时改环境变量无效
- **类别**：代码缺陷（低危）/ 可运维性
- **位置**：`app/config.py:36-75`（dataclass 字段默认值即 `_env(...)` 调用，类定义时求值一次）
- **后果**：`docker compose exec` 改 env 不生效必须 recreate；测试 monkeypatch 环境变量后 `load_settings()` 仍返回旧值（test_gateway.py:7 的 TOKEN 读取同陷阱，目前靠"恰好一致"通过）。
- **建议**：改为 `dataclass(frozen=True)` + `load_settings()` 内 `os.environ.get` 显式构造。
- **信心**：高

### [P2] 30 req/min 限流跨四端点共享：快速打字 + ping 即可触顶，触发输入法会话降级
- **类别**：交互体验 / 性能稳定性
- **位置**：`app/middleware.py:71`（单桶）× `ui_kbd.c:372-386`（500ms 静默即发 IME 请求）× 设备降级策略（IME 失败 1 次即整会话直通英文）
- **后果**：连续输入约 30 词/分钟的真实用户会撞 429，IME 立刻降级英文直至下次 ping 成功。
- **建议**：限流提到 60~120/min，或 IME 单独子桶；设备端把 429 与"服务不可用"区分（429 不触发永久降级）。
- **信心**：中

### [P2] `build_ime_dict.py --extra` 静默失效：额外词全部落进空键
- **类别**：代码缺陷（死功能）
- **位置**：`scripts/build_ime_dict.py:67-68`（`whole = "".join(_pinyin_of_word(word))`）+ `:72-73`（`_pinyin_of_word` 恒返回 `[]`）→ 键恒为 `""`
- **后果**：词库扩展通道完全无效且无告警；`data/ime_dict.json` 会含 `""` 键（本次实测 297 键，未见空键——说明 --extra 从未被用过，功能纯属摆设）。
- **建议**：要么接 pypinyin/词表，要么删掉 --exve 参数免得误导。
- **信心**：高

### [P3] 错误码撞号：`TTS_EMPTY_TEXT = TTS_TEXT_TOO_LONG = 1`
- **位置**：`app/errors.py:28-29`。设备端只用 msg 不用 code，暂无实害；未来按 code 分支必踩。建议 `TTS_TEXT_TOO_LONG = 5` 或独立号段。

### [P3] 死代码与坏味道杂项
- `tts_engine.py:34/115`：`_ffmpeg_resample_to_16k_wav(..., src_sr=22050)` 的 `src_sr` 参数完全未用（ffmpeg 自己读 WAV 头）；
- `ime_engine.py:57`：`VALID_SYLLABLES` 里混入大写 `"zuO"`（输入已 lower，永不相等，typo）；
- `tests/conftest.py:48-52`：先赋值再整体覆盖的死装配 + `_tts_engine  # 兼容` 假钩子；
- `main.py:85/109/143`：`from .errors import GwError` 函数体内 import（顶部已有 errors 导入）；
- 版本号两套：`main.py:37` `"0.13.0"` vs ping `"ver":"1.0"`（main.py:57）。

### [P3] 文档漂移
- `requirements.txt:5` "接口返回 503"——实际是 HTTP 200 + body `code:503`（`CAP_NOT_READY`，main.py:174-175）；README §9 的口径才是对的；
- 设计 §3.2 partial 示例 `"ni hao"`（空格分词）vs 实现 `"nihao"`（无空格拼接）；
- README 目录结构把 `middleware.py` 描述为"token 常量比较 + 每 IP 限流"位置正确，但 §5 表格未写明业务错误 HTTP 状态恒 200（§9 有补）。

### [P3] ASR 细节文案与注释失真
- `asr_service.py:40`：空 body 报"不支持的音频格式"（应为"音频为空"）；
- `asr_service.py:73`：注释"标准 44 字节 WAV 头"而 `wave` 模块实际接受任意合法 RIFF（宽容无妨，注释误导）。

### [P3] ruff / mypy 清理项
- ruff（默认规则 30 errors）：B904×5、F401×6、F841×2、I001×5、COM812×4、E501×6 等，22 项可自动修（本次未 --fix，遵守只读约束）；
- mypy 5 errors：`asr_engine.py:62`、`tts_engine.py:86/107/108`（None 属性/赋值），建议 Optional 注解 + 显式收窄。

---

## 8. 系统性反模式

1. **契约"三头写"，没有单一权威 schema**——同一字段三方各写一套：`partial`（设计=数组带空格 / 服务端=数组无空格 / 设备=string）、文本上限（60 字节 / 60 字 / 200 字）、WAV 头（注释宣称 44B / ffmpeg 实给 78B）。每一条 P0/P1 契约问题的根因都是它。没有 OpenAPI/类型化 schema，也没有一次端到端联测兜底。
2. **服务端宽容吞错，抹掉定位信息**——`_read_json` 把非法 JSON 变 `{}`（P1-4 的放大器）、`except Exception` 换人话文案、ASR 错误码错标（12/14）。错误源头全部丢失，两端联调时设备只会显示一句不相干的"人话"。
3. **测试只测 mock + 好路径**——20 用例全绿，但请求行格式、WAV 头偏移、partial 类型消费、XFF、体大小、超时全部零覆盖；引擎 mock 覆盖率 100%、真实集成 0%（piper 装了、模型下了、就是没人跑过）。"全绿"给了虚假信心，P0-1 正是从这条缝里漏进生产的。
4. **静默死功能**——ctx 联想（服务端收下即弃）、partial 提示（类型不匹配恒空）、翻页（无协议）、`--extra` 词库（空键）、能力位消费（设备不读）：五处"接了线没通电"，全部无告警无日志。写的时候都"跑通了眼前的用例"，没人验证整条链路。
5. **设备端是可信边界假设**——限流键、请求体、speed 参数、JSON 转义，服务端一律不设防；而设备端（自建 HTTP、手写转义）恰恰是最容易出错的一端。

---

## 9. 做得对的地方

- **认证与日志的底线执行到位**：`hmac.compare_digest` 常量时间比较、限流先于认证、日志绝不打正文与 token（middleware.py 全文件兑现了头注释的承诺）。
- **引擎 Protocol + 工厂 + Null 兜底**的抽象干净：测试无需模型即可全绿（conftest 纯本地装配、确认不联网），能力位反映真实可用性而非硬编码。
- **Dockerfile/compose 有生产意识**：非 root 用户、模型只读挂载、HEALTHCHECK、`mem_limit`、compose 强制注入 token（`:?` 语法）、.dockerignore 排除模型与测试。
- **ASR 服务层校验严格**：16k/16bit/mono 逐项拒绝、360KB/500 字上限、WAV 解析包 try 除尽（asr_service.py 是最耐看的一个文件）。
- **设计文档质量高**：决策带理由、内存有账本、风险有对策、实施有带勾选状态的检查单——本次审计大量证据正是靠它交叉验证的（它自曝的缺口全部属实）。
- **IME 无第三方依赖的音节切分**（lru_cache DFS + 音节表）在纯 Python 约束下是合理实现，40 字符上限内性能无忧。

## 10. 未覆盖 / 需部署后验证的疑点

1. **frp 链路下的 `client.host` 与限流键**：frps 转发后 uvicorn 看到的对端地址是什么、frp 是否注入/改写 XFF——直接影响 P0-2 的修复选型（需在 ECS 上抓一次真实头）。
2. **ECS 镜像内 ffmpeg 版本的 WAV 头布局**：本机实测 Lavf62.3.100 data@78B，镜像内 python:3.11-slim 的 ffmpeg 版本不同，但只要默认写 LIST chunk 结论不变（建议部署后 `xxd` 复核一次，再决定走 `-bitexact` 还是设备端 chunk 解析）。
3. **funasr 真实模型**：bytes 输入是否可用（P2-3）、内存是否落在 1800m 内、首载耗时；启用后与 piper 的并发=1 排队体感。
4. **piper 真合成时延**：60 字在 1C 上的 RTF 实测 vs 设计假设 1~2s，决定服务端超时阈值取值。
5. **edge-tts 出网连通性**（ECS → 微软）与负速率修复后的实际效果。
6. **真机 TLS/TOFU**：服务端 TLS 补齐后，首次记录→换证书被拒→指纹重置的全流程（设备端已实现，服务端缺位）。
7. **gen 断链（P1-6）修复后**，ui_notify 事件与快照取数在真机上的竞态表现。

## 11. 给总审的最重要结论

1. 板端请求行恒为 `//v1/...`（`gateway_client.c:271-272+806-809`）而 Starlette 实测 404——当前代码部署后网关四个端点全部不可用，必须两端同修并补一次原始请求行的端到端联测。
2. `partial` 类型、TTS WAV 44B 头、TLS 默认链路三处都是两端各自脑补，说明缺一份机器可查的接口 schema 和一次真机联测，先定契约再写码。
3. 服务端限流键无界增长叠加无条件信任 X-Forwarded-For，构成无需认证的远程内存耗尽，上线前必须改为取 socket 对端地址并清理空桶。
4. 服务端没有推理超时、请求体上限和 speed 钳制，单个持 token 请求即可拖瘫或打满 1C/1.8G 容器，建议 `wait_for` + Content-Length 预检 + 参数区间校验三件套。
5. `gateway/` 整个目录尚未纳入 git（`?? gateway/`），服务端资产目前是这台开发机上的孤本——先提交版本库，再谈部署。
