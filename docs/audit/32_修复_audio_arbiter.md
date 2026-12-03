# 32 修复 2-C：统一音频仲裁（audio_arbiter）

> 真实构建源：`/home/luyicheng/Documents/projects/t5-board/src/TuyaOpen/apps/t5_terminal/src/`
> 同步镜像：`/home/luyicheng/Documents/projects/t5-board/src/t5_terminal/`
> 版本：0.13.0（不变）；**未烧录、未占串口、未联网、未真机验证**。

---

## 0. 结论摘要

- 喇叭只有一个：`audio_app` 的单一 PSRAM 缓冲 + 一个播放线程（`tdl_audio_play`）。
- 8 个声源原各自手写"让路守卫"（5 种口径），现全部改为向 `audio_arbiter` 请求：
  **7 处显式 `arb_request` + 媒体页就地回放 1 处显式 `arb_request(ARB_SRC_RECPLAY)` = 8 处**。
- 仲裁器只管"喇叭给谁用"：单一 owner + 6 级优先级 + 抢占/等权下拍重试 + 结束/被抢占通知；
  各声源的业务重试/恢复逻辑（闹钟节拍、铃 3 声组、录音落盘等）**留在原模块**。
- 录音纳入仲裁（作为独占占用）：硬件支持全双工（`tkl_ai` 采集 / `tkl_ao` 播放分离、AEC=1），
  但应用层录音与播放**共用同一个 PSRAM 缓冲**，故录音期间阻塞所有播放，起录时抢占当前播放。

---

## 1. 8 声源调研表

| # | 声源 | 现状播法（改动前） | 文件:行（改动前） | 优先级 | 接入后调用 |
|---|------|--------------------|-------------------|--------|-----------|
| 1 | 闹钟渐亮/响铃（sleepbox） | 母版按档缩放到 `s_bell_scr` → `audio_app_play_extern`；守卫：RECORDING/PLAYING 忙则下拍、`rec_pending` 让路 | `sleepbox.c:508-536`（提交 `:529`，守卫 `:512-523`） | `ARB_PRIO_ALARM` 60（最高） | `sleepbox.c:527` `arb_request(ARB_SRC_ALARM, …)` |
| 2 | 番茄钟响铃（pomo） | `audio_app_state` 查 RECORDING/PLAYING；`sleepbox_noise_playing` 特判；`sleepbox_noise_yield()+audio_app_stop_play`；`rec_pending` 让路；`play_extern_vol` | `pomo.c:362-398`（提交 `:397`） | `ARB_PRIO_RING` 50 | `pomo.c:375` `arb_request(ARB_SRC_POMO, …)` |
| 3 | 厨房计时器响铃（kitchen） | 同 pomo（节拍重试、噪音特判、`rec_pending`） | `kitchen.c:137-169`（提交 `:168`） | `ARB_PRIO_RING` 50 | `kitchen.c:151` `arb_request(ARB_SRC_KITCHEN, …)` |
| 4 | 白噪音（sleepbox） | 4s 块现场合成 → `audio_app_play_extern`；PLAYING 则等、RECORDING/`rec_pending` 则暂停 | `sleepbox.c:770-818`（提交 `:812`） | `ARB_PRIO_NOISE` 10（最低） | `sleepbox.c:827` `arb_request(ARB_SRC_NOISE, …)` |
| 5 | 留言提示音（family_note 录完 0.3s 音） | 有 RECORDING/PLAYING 就**放弃、不重试** → 白噪音下静默丢失 | `family_note.c:126-139`（提交 `:138`） | `ARB_PRIO_CHIME` 20 | `family_note.c:135` `arb_request(ARB_SRC_CHIME, …)` |
| 6 | 备忘录/留言回放（voice_memo） | 仅当占通道的是噪音：`yield+stop_play`；然后 `play_extern` 退避重试 3 次 | `voice_memo.c:500-536`（让路 `:508-511`，重试 `:518-524`，提交 `:519`） | `ARB_PRIO_MEDIA` 30 | `voice_memo.c:520` `arb_request(ARB_SRC_MEDIA, …, __play_done_cb)` |
| 7 | TTS 播报（ui_memo 朗读） | DONE 取 PCM 后**一次性** `audio_app_play_extern`，失败即显示"播放语音失败"、不重试 | `ui_memo.c:826-846`（提交 `:831`） | `ARB_PRIO_TTS` 40 | `ui_memo.c:781` `arb_request(ARB_SRC_TTS, …)`（+ 跨拍重试窗口） |
| 8 | 媒体页录音回放（ui_media） | `audio_app_start_play()`（占录音缓冲）；PLAYING 即 stop | `ui_media.c:164-184`（`:171`） | `ARB_PRIO_MEDIA` 30 | `ui_media.c:182` `arb_request(ARB_SRC_RECPLAY, pcm=audio_app_pcm(), …)` |

> 说明：审计"8 声源"中"提示音"与"番茄钟/厨房铃"同属合成音，但**提交点独立**——本表按
> "独立占用喇叭的提交点"枚举，正好 8 点（另有 boot 自测 `ui_app.c` 的 P3/P9 直连调用，
> 属诊断路径、交付固件 `T5_BOOT_SELFTEST_ENABLE=0` 关闭，不纳入运行时声源）。
> `audio_app_start_play()` 现仅剩自测在用；媒体页已改走 `arb_request`。

---

## 2. API 清单（8 个公开函数）与优先级定义

`audio_arbiter.h`：

```
int  arb_init(void);                                   // 幂等；audio_app_init 内调用
int  arb_request(src, prio, pcm, bytes, gain_pct, on_done, ud);
                                                       // 核心：提交一段 PCM（可抢占/等权下拍重试）
void arb_release(src);                                 // owner 主动停自己（按 owner 匹配，绝不误杀他声）
int  arb_owner(void);                                  // 当前 owner 的 src（PLAYING 才有效，否则 NONE）
bool arb_playing(void);
void arb_rec_begin(void);                              // 录音占用声明（audio_app 起录后、锁外调用）
void arb_rec_end(void);                                // 录音占用解除
bool arb_rec_active(void);
```

返回码：`ARB_OK=0` / `ARB_BUSY=-1`（等权/更高在播、录音、未落盘录音 → 调用方下拍重试）/
`ARB_ERR=-2`（参数或永久失败）。

结束原因 `ARB_WHY_E`：`DONE`（自然播完）/ `PREEMPTED`（被更高优先级抢占）/ `STOPPED`（owner 自行 release）。

**优先级（唯一权威，写入头文件注释）：**

```
ARB_PRIO_ALARM  60   闹钟渐亮/响铃（最高）
ARB_PRIO_RING   50   响铃：番茄钟 / 厨房计时器
ARB_PRIO_TTS    40   TTS 播报
ARB_PRIO_MEDIA  30   媒体回放：备忘录/留言回放、媒体页录音回放
ARB_PRIO_CHIME  20   留言机录完提示音
ARB_PRIO_NOISE  10   白噪音（最低，背景声，永远让路）
```

**抢占语义**：新请求优先级 `>` 当前 owner → 仲裁器在 `audio_app` 锁内排空旧声并换上新声
（`audio_app_play_replace`，用 `s_play_gen` 代号消除 stop→play 竞态），解锁后向旧 owner 回调
`ARB_WHY_PREEMPTED`；同优先级互不抢占（`ARB_BUSY` 下拍重试）；同一 `src` 再来视为"换内容"直接替换。

**恢复逻辑留在声源**：仲裁器只"打断 + 通知"，不替任何声源做恢复。例如闹钟被录音抢占后，
RING 态每 2.2s 的节拍会自然重响；番茄钟/厨房的 3 声组节拍同理。

> 为支撑抢占，`audio_app`（调度层，非驱动）新增 3 个接口：
> `audio_app_play_replace()`、`audio_app_pcm()`、`audio_app_set_play_end_hook()`；
> 并在 `audio_app.c` 内加入 `s_play_gen` 代号与"播放线程收尾在 audio 锁内、仅当代号未变才回写
> READY"的最小改动。**未改动任何 DMA/I2S/codec/`tdl_audio_*` 调用。**

---

## 3. 逐声源接入：原 → 新 → 行为不变性论证

通用：原先散落的 4 类手写守卫——`audio_app_state()` 的 RECORDING/PLAYING 判断、
`sleepbox_noise_playing()` 特判、`audio_app_rec_pending()` 让路、`audio_app_stop_play()` 同步掐音——
全部删除，统一收进 `arb_request` / `arb_release`。

1. **闹钟（sleepbox `__ring_submit`）**
   - 原：RECORDING/PLAYING → false（下拍）；`rec_pending` → false；`play_extern`。
   - 新：`arb_request(ALARM, 60, …)`；返回 `ARB_OK` 才 `s_ring_done++`。
   - 不变性：录音/未落盘录音 → `ARB_BUSY`（同"下拍"）；无人能抢占闹钟 → 只可能被录音强制停止，
     RING 节拍照旧重响。**唯一变化**：闹钟现会抢占正在播的铃/媒体（原代码遇非噪音播放会等），
     这是"ALARM 最高"的既定语义。
2. **番茄钟（pomo）**
   - 原：录音/他声 → 放弃本拍；噪音 → yield+stop 后提交。
   - 新：`sleepbox_noise_yield()`（保留为**业务策略**：铃响应永久关背景）+ `arb_request(POMO, 50, …)`。
   - 不变性：白噪音被抢占并永久让路（原语义）；3 声/组节拍重试不变。**变化**：现将抢占媒体/TTS
     （原为等它播完），符合 RING>MEDIA/TTS 优先级。
3. **厨房计时器（kitchen）**：同 pomo，`arb_request(KITCHEN, 50, …)`。
4. **白噪音（sleepbox `__noise_feed`）**
   - 原：PLAYING 等、RECORDING/`rec_pending` 暂停、`play_extern`。
   - 新：保留"上一块未播完就等"的块调度（不自我替换）；`arb_request(NOISE, 10, __noise_preempted_cb)`；
     被抢占回调只置 `s_req_noise_yield`（与 `sleepbox_noise_yield` 完全同款），由 100ms 节拍线程消化。
   - 不变性：噪音永远最低、绝不抢占；被抢占后不自动恢复（原语义）。
   - `__noise_halt()` 由 `audio_app_stop_play()` 改为 `arb_release(ARB_SRC_NOISE)`：只停自己，
     不再误杀已抢占进来的铃声。
5. **留言提示音（family_note `__chime_play`）**
   - 原：RECORDING/PLAYING → 放弃（不重试）。
   - 新：`arb_request(CHIME, 20, …)`，失败即放弃。
   - 不变性：录音/更高在播仍放弃（`ARB_BUSY`）；**修复点**：白噪音（10）低于提示音（20），
     现由仲裁器抢占 → 白噪音下提示音不再静默丢失（审计核心问题之一）。
6. **备忘录/留言回放（voice_memo `voice_memo_play_open`）**
   - 原：仅噪音时 yield+stop；`play_extern` 退避重试 3 次。
   - 新：`arb_request(MEDIA, 30, …, __play_done_cb)`；`__play_done_cb` 清 `s_play_active`
     （播完/被抢占/被停都收尾）。`voice_memo_play_stop()` → `arb_release(MEDIA)`。
   - 不变性：白噪音被抢占并让路；换一条（同 src）直接替换（原"先 stop 再 play"语义）；
     被铃/TTS/闹钟等更高在播时返回 `ARB_BUSY`→ 报错（原也会被 `play_extern` 拒绝）。
7. **TTS 播报（ui_memo `gw_poll`）**
   - 原：DONE 后一次性 `audio_app_play_extern`，失败立即显示"播放语音失败"，**不重试**。
   - 新：PCM 所有权先移交 `g_pcm`，`arb_request(TTS, 40, …, NULL)`；`ARB_BUSY` 时保留 PCM，
     在 5s 窗口内每 200ms 轮询重试（`tts_try_submit`）；`ARB_ERR`（如超长）才释放并报错。
   - 不变性：成功路径 UI 文案不变（"朗读中…"）；新增"等待音频通道…"过渡态。
   - 修复点：TTS（40）高于白噪音（10），噪音在播时抢占而非被拒；叠加跨拍重试消除竞态失败。
8. **媒体页录音回放（ui_media `play_cb`）**
   - 原：`audio_app_start_play()`（PLAYING 即 stop）。
   - 新：`arb_request(RECPLAY, 30, pcm=audio_app_pcm(&len), len, 100, NULL)`；停止用
     `arb_release(RECPLAY)`；`on_hide` 同样只 release 自己。
   - 不变性：**就地播放**（`pcm == audio_app_pcm()`，`play_extern_vol` 跳过 memcpy），
     因此即使存在"未落盘录音"也不会被覆盖、也能正常回放（保持"录完即可回放"）。页面销毁不再
     误杀白噪音/铃声。

---

## 4. 麦克风是否纳入仲裁及理由

**纳入：是——作为"录音独占占用"（`ARB_SRC_REC` / `arb_rec_begin/end`），不是播放优先级。**

- 硬件层：板级 codec 用 `tdd_audio` → `tkl_ai_init/start`（采集）与 `tkl_ao_*`（播放）是
  **两条独立通路**，且 `TUYA_T5AI_POCKET` 注册 `cfg.aec_enable = 1`（硬件 AEC），
  **支持全双工**（可边播边采）。
- 应用层：`audio_app` 只分配**一个** `s_pcm_buf`（640KB）同时用于录音与播放，状态机
  RECORDING/PLAYING 互斥——因此**在本项目里录音与播放不能共存**，原因是共享缓冲，不是硬件。
- 故录音向仲裁器声明独占占用：`audio_app_start_rec` 成功后（**锁外**）调 `arb_rec_begin`，
  抢占当前播放 owner 并回调 `PREEMPTED`；`audio_app_stop_rec`（含"录满自动停"补路径）调
  `arb_rec_end`。录音期间所有 `arb_request` 返回 `ARB_BUSY`。
- 未做全双工改造（需拆双缓冲并改 codec 使用方式），超出"只改调度层、不动驱动"的边界。

---

## 5. TTS 失败率归因分析（是不是抢占导致？）

**主因是抢占（被白噪音/在播声占用）且无重试，可由仲裁解决；另有一条独立原因未被本次改动覆盖。**

1. 旧 `audio_app_play_extern` 在 `PLAYING` 时直接返回 `OPRT_COM_ERROR`；白噪音是 4s 块、
   ~97% 占空比的无缝续播（`sleepbox.c` 注释自述），故 TTS 在 `DONE` 那一刻大概率撞上
   PLAYING → 一次性提交失败、无重试 → 失败率≈97~98%，与审计"约 98%"吻合。
2. 仲裁后：TTS(40) > 噪音(10)，`arb_request` 用 `audio_app_play_replace` 抢占噪音（无 stop→play
   竞态），噪音收到 `PREEMPTED` 并让路 → **该主因消除**。另加 5s 跨拍重试窗口兜底等权/更高在播
   （如正在响铃）的瞬态。
3. **独立残留原因（未改）**：网关 TTS 下载缓冲 `700KB`（`gateway_client.c`）大于
   `audio_app` 的 `640KB` 硬上限；服务端返回 >20s PCM 时 `play_extern` 以 `OPRT_INVALID_PARM`
   永久拒绝。本次将其映射为 `ARB_ERR` → 直接提示"播放语音失败"，不无限重试；但**未统一口径**
   （属 gateway 契约，超出 2-C 范围，如实记录）。60 字文本约 15s≈480KB<640KB，通常不触发。

结论一句话：**98% 失败主要是"白噪音长期占着喇叭 + TTS 一次性不重试"，仲裁（TTS>噪音）+ 重试可解；
超长 PCM 的 700KB/640KB 口径不一为独立次要原因，另行跟踪。**

---

## 6. 并发/锁序与正确性要点（供复核）

- 锁序固定：`arbiter s_lock → audio audio_lock`。反向路径（`arb_rec_begin`、播放结束 hook）
  均在**释放 audio 锁之后**调用，杜绝 `audio↔arbiter` 环形等待。
- 抢占无竞态：`audio_app_play_replace` 在 audio 锁内 `tdl_audio_play_stop` + 换缓冲 + `s_play_gen++`；
  播放线程以代号识别"已被替换"，退出时不回写 READY（修掉旧的"旧循环覆盖新状态"隐患）。
- 陈旧结束通知防护：`__on_play_end` 在 `s_lock` 内若发现 `audio_app_state()==PLAYING`
  （说明新声已被受理）则忽略本次结束，避免清掉新 owner / 误发 `DONE`。
- `arb_release` 按 owner 精确停止：只停"自己"，**不误杀**已抢占进来的铃声/白噪音
  （原 `pomo ack/giveup`、`ui_media on_hide`、`voice_memo play_stop` 的 G7 误杀隐患一并收口）。

---

## 7. 镜像同步清单（绝对路径 cmp）

- 真实构建源：`/home/luyicheng/Documents/projects/t5-board/src/TuyaOpen/apps/t5_terminal/src/`
- 同步镜像（平铺）：`/home/luyicheng/Documents/projects/t5-board/src/t5_terminal/`
- 本次新增：`audio_arbiter.c`、`audio_arbiter.h`。
- 本次改动：`audio_app.c`、`audio_app.h`、`kitchen.c`、`pomo.c`、`sleepbox.c`、`family_note.c`、
  `voice_memo.c`、`ui_memo.c`、`ui_media.c`。

逐字节 `cmp` 全量自检结果：

```
checked=114 mismatches=0 extras=0 dst_total=114
```

即：**112 个源文件（110 原有 + 2 新增 arbiter）+ 2 个构建配置 = 114 项，逐字节零不一致，
镜像无多余文件**（注：任务口径的"112"为上一轮基线；本轮新增 2 文件后为 114）。

---

## 8. 编译结果

串行执行：

```
cd /home/luyicheng/Documents/projects/t5-board/src/TuyaOpen && source ./export.sh
cd apps/t5_terminal && flock /tmp/t5_build.lock ../../.venv/bin/python ../../tos.py build
```

```
====================[ BUILD SUCCESS ]===================
 Target    : t5_terminal_QIO_0.13.0.bin
 Output    : .../dist/t5_terminal_0.13.0
 Platform  : T5AI   Chip: T5AI   Board: TUYA_T5AI_BOARD
```

版本保持 `CONFIG_PROJECT_VERSION="0.13.0"` 不变。分 4 批接入、每批均 BUILD SUCCESS（批次 1
kitchen+pomo；批次 2 sleepbox 闹钟+噪音；批次 3 family_note+voice_memo；批次 4 ui_memo TTS +
ui_media）；新增/改动文件无编译告警。

---

## 9. 未真机验证声明 + 建议回归点

**本改动未烧录、未在真机运行验证**（板子离线）。以下为必须回归的现场点：

1. **白噪音 + 提示音**：开白噪音 → 留言机录完保存 → 应听到 0.3s 提示音且白噪音停止
   （原为静默丢失）。
2. **闹钟渐亮 + 媒体**：白噪音/备忘录回放中到点 → 闹钟渐亮/响铃应抢占并正常响；停止/贪睡后
   白噪音不自动恢复（原语义）。
3. **TTS 连播**：白噪音开着连续朗读多条 → 首次应抢占噪音、可完整播报；被铃声打断后不应
   整段重播；>20s 文本应提示失败而非卡死。
4. **录音中插入提示音**：录音中触发计时器到点 / 留言提示音 → 不覆盖录音缓冲，提示音降级、
   保存后恢复（S3 语义）；录满自动停后手动"播放"仍应正常工作。
5. **快速换曲**：备忘录/媒体页连续点不同条目 → 不应出现"播放失败"或旧声残留。
6. **停止键精确性**：备忘录/媒体页"停止"时，若此刻响铃已抢占，点击停止不得掐断铃声。

以上均需真机复核后方可判"完成"。