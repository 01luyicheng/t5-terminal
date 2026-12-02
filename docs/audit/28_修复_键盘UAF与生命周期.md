# 修复报告：键盘 UAF 与按需销毁生命周期（阶段 1-C 捆绑项）

> 对应审计：`00_总报告.md` P0-4（软键盘收起必然 UAF）+ B 节（`ui_app_close` 0 业务调用 / 下载红点失效）；
> 复核依据：`19_复核_B1_UI框架与设计系统.md` §3.1/§3.2/§4-1~4-4/§7-3/§7-5、`21_复核_C1_交互体验.md`。
> 构建源：`src/TuyaOpen/apps/t5_terminal/src/`（唯一改动处）；镜像 `src/t5_terminal/` 已逐字节同步。
> 版本 0.13.0 不变；不烧录、不占串口、不联网；**未真机验证**（见 §6）。

---

## 0. 改动总览（6 文件，全部构建源，已同步镜像）

| 文件 | 改动 | 所属 |
|---|---|---|
| `ui_ime.c` | 新增 `ui_ime_destroy()`（唯一销毁点，指针全置 NULL）；`ui_ime_set_cands()` 对 `s_bar`/`s_btns[]` 判空；`ui_ime_create()` 防重复建 | 任务 A |
| `ui_ime.h` | `ui_ime_destroy()` 声明 + 生命周期契约注释 | 任务 A |
| `ui_kbd.c` | `rebuild_async()` 统一"销毁候选栏 → 清键帽区 → 重建候选栏"；`ui_kbd_create()` 不再"建完即删"；`ui_kbd_hide()` 注释更新 | 任务 A |
| `ui_ds.c` | 删页前摘弹窗反向引用（`page_detach_modal`）；返回键 `BACK_LAUNCHER` 接 `ui_app_close` | 任务 B 前置 + 任务 B |
| `ui_app.c` | 新增 `__app_teardown_on_demand()` 统一拆页；`__app_switch_to()` 离开即销毁；`__app_close_exec()` 收敛为调用同一拆解 | 任务 B |
| `ui_dl.c` | 新增 `s_visible`；`http_dl_mark_done_seen()` 加"页前台可见"条件 | 任务 B（红点） |

---

## 1. ON_DEMAND 页面状态归属枚举表（任务 B 前置，7 页逐页核过）

结论先行：**7 个 ON_DEMAND 页面的全部"跨页状态"都已归属业务模块（数据层单例/线程/KV），destroy 只拆 UI，离开即销毁不丢业务状态**；仅各页的"编辑中 UI 态"（URL 框文本、视图切换位、步进编辑副本）随页销毁，均为"用户主动离开=放弃本次编辑"语义，可接受。无需新增任何状态搬家代码。

| 页面 | 跨页状态 | 保留位置（证据） | close 时是否安全 |
|---|---|---|---|
| 下载 DL | 下载任务/进度/速率（含下载中切走） | `http_dl.c` 静态 `s_st` + worker 线程；`ui_dl_destroy` 不停引擎（`ui_dl.c:513` 只删 timer/页） | 安全，下载后台照跑 |
| 下载 DL | 下载历史 URL | KV `"dl_hist"`（`ui_dl.c:63`） | 安全 |
| 下载 DL | 红点"完成未看"标志 | `http_dl.c` 锁内 `s_done_unseen`；页销毁后 tick 停，标志留存 → 红点亮 | 安全（且本次修了隐藏态误清，见 §3.3） |
| 下载 DL | URL 输入框文本 | 页面 widget 内，无模块级备份 | **随页销毁丢失**（可接受：用户主动返回=放弃输入；历史 KV 与在途任务不受影响） |
| 番茄钟 POMO | 会话相位/剩余/暂停/统计 | `pomo.c` 工作线程 + KV；`ui_pomo_destroy` 注释明写"销毁只拆 UI，pomo 工作线程与会话照跑"（`ui_pomo.c:601`） | 安全 |
| 番茄钟 POMO | RING 弹回提醒 | `pomo.c:447` 数据层 `ui_notify_post(RING)`，与页面无关 | 安全 |
| 备忘录 MEMO | 录音中数据 | `audio_app` 缓冲；`on_hide` 自动保存落盘（`ui_memo.c:1060-1068`） | 安全 |
| 备忘录 MEMO | 回放/在途 ASR/TTS PCM | `on_hide` `voice_memo_play_stop()` + `gw_release_inflight()`（PSRAM 释放） | 安全 |
| 备忘录 MEMO | 列表/文件/目录上下文 | TF 磁盘 + `voice_memo_*` 模块单例；`on_show` `refresh_list()` 重读 | 安全 |
| 备忘录 MEMO | 息屏豁免注册 | `on_hide` `ui_power_exempt_unregister`（`ui_memo.c:1083`） | 安全 |
| 电子书 BOOK | 阅读进度 | `on_hide` `ebook_pos_save(NULL)` 存 KV；重开书续读（`ui_ebook.c:601`） | 安全 |
| 电子书 BOOK | 页表/页缓存（PSRAM ≤64KB+3KB） | `destroy` `ebook_close()` 释放——这正是按需销毁要回收的内存，引擎线程常驻不销毁 | 安全 |
| 电子书 BOOK | 视图位（书库/阅读）`s_in_read` | 页面本地 | 随页销毁，重开回书库视图（可接受） |
| 留言机 NOTE | 录音中数据 | `on_hide` `family_note_rec_stop_save` 自动保存（`ui_note.c:1005-1020`） | 安全 |
| 留言机 NOTE | 回放/未听簿记/列表 | `family_note_play_stop()` + `family_note.c` KV 簿记 + TF 重读 | 安全 |
| 睡眠盒 SLEEP | 白噪音/睡前模式/闹钟会话 | `sleepbox.c` 线程与铃声缓冲（模块进程级，见 sleepbox.h）；`on_hide` 明写"不停白噪音/闹钟：声音属于数据层"（`ui_sleep.c:655`） | 安全 |
| 睡眠盒 SLEEP | 闹钟时刻设置 | `sleepbox_status` 持久化；`ui_sleep_create` 重新读入编辑副本（`ui_sleep.c:628-635`） | 安全 |
| 睡眠盒 SLEEP | 步进编辑副本/选中时长 | 页面本地（重开恢复持久值/默认 30 分） | 可接受 |
| 睡眠盒 SLEEP | ALARM 弹回 | `sleepbox.c:600` 数据层 post | 安全 |
| 厨房 KITCHEN | 计时会话（3 路并行） | `kitchen.c` 数据层；`ui_kitchen_destroy` 按既定条款：`kitchen_busy()` 时 timer/会话残留跨页照走，无活动才 `kitchen_deinit()`（`ui_kitchen.c:692-698`） | 安全 |
| 厨房 KITCHEN | 响铃提醒 | `kitchen.c:422` 数据层 post RING | 安全 |

> 该表即"修一类"的依据：close 策略 = **一律真正销毁**（不需要任何页面把状态搬到别处），因为状态归属早已在业务模块。仅有的 3 处"页面本地态丢失"（DL 的 URL 框、BOOK 的视图位、SLEEP/KITCHEN 的编辑副本）均为低价值易重建态，不构成保留理由。

---

## 2. 任务 A：键盘 / IME UAF（P0）

### A-1 创建顺序 UAF（`ui_kbd_create` 建完候选栏即被 clean；`ui_kbd_hide` 写已释放 `s_bar`）

**原**（触发链，19 号复核 §3.1 实测路径）：
1. `ui_kbd_create()`：`ui_ime_create(s_kbd)` 建 `s_bar`/`s_btns[9]`/`s_partial_lbl` → 紧接 `rebuild_async(NULL)` 同步执行 → `lv_obj_clean(s_kbd)` 把候选栏整棵删掉，**`ui_ime.c` 内 11 个 static 指针全部悬垂**；
2. 任何页面"键盘 show 后再 hide"（14 处调用方，设置页改一次 SSID 即命中）→ `ui_kbd_hide()` **无条件** `ui_ime_hide()` → `ui_ime.c` 对已释放 `s_bar` 写 `LV_OBJ_FLAG_HIDDEN`。
3. **不需要启用 IME**：`ui_kbd_hide()` 的调用在 `s_ime_enabled` 判断之外，IME 0 调用只影响候选内容不刷新，不构成保护。

**新**：
- `ui_ime.c` 新增 `ui_ime_destroy()`：**唯一销毁点**——`lv_obj_delete(s_bar)`（9 候选钮 + partial label 随之回收）+ `s_bar`/`s_btns[0..8]`/`s_partial_lbl` 全部置 NULL；幂等。
- `ui_kbd.c rebuild_async()`（`ui_kbd.c:197-212`）统一时序：记录可见态 → `del_timer_stop()` → **`ui_ime_destroy()` → `lv_obj_clean(s_kbd)` → `ui_ime_create(s_kbd)` → 按需还原可见态** → 再建 5 行键帽。
- `ui_kbd_create()`（`ui_kbd.c:528-533`）删除"先 `ui_ime_create` 再被 clean 删掉"的顺序，候选栏改由 `rebuild_async` 统一创建（注释已写明这是唯一创建点）。
- `ui_kbd_hide()` 的 `ui_ime_hide()` 保留（候选栏生命周期归 `rebuild_async` 管，此时 `s_bar` 要么有效要么 NULL，`ui_ime_hide` 内 NULL 判兜底）。

**为什么**：把"候选栏销毁 + 指针置 NULL"收进一条路径（`rebuild_async` 是全文件唯一的 `lv_obj_clean` 点，删残留与重建同一处完成），之后**任何时刻** `ui_ime` 的指针要么指向活对象、要么是 NULL——UAF 的两个必要条件（提前建/删不对齐、指针不清零）同时被消除。

**触发路径（修复后）**：键盘 show→hide → `ui_ime_hide()` 只对 NULL 或活对象操作；SHIFT/符号切换重建 → 先 destroy 再重建，`s_bar` 永不悬垂；即使未来某处漏掉重建，`ui_ime_set_cands/set_partial/show/hide/reset` 全部 NULL 防御，最坏是无显示而非崩溃。

### A-2 `ui_ime_set_cands()` 对悬垂 `s_btns[]` 零判空（`ui_ime.c` 原 120-140）

**原**：直接 `lv_obj_get_child(s_btns[i], 0)` + `lv_label_set_text`，启用 IME 后候选刷新即写悬垂对象（第二条必崩路径，19 号复核 §7-3）。
**新**（`ui_ime.c:138-160`）：函数入口 `if (NULL == s_bar) return;`；循环内 `btn`/`lbl` 逐一判空，失效项 `continue`。
**为什么**：与 A-1 同根因的双保险——即使未来出现"重建期间 poll 到旧快照"之类的窗口，写侧也拿不到悬垂指针。

### A-3 `char s_ime_ctx[8][16]` 强转 `const char *const *` → HardFault

**复核确认（未改，避免与阶段 1-B 冲突）**：网关工程师已按 `17_复核 §4.1` 修复——`ui_kbd.c:389-398` 新增适配函数 `ime_gw_submit()`：栈上构造 `const char *ptrs[IME_CTX_MAX]`，逐项指向 `s_ime_ctx[i]` 后再调 `gw_ime(s_ime_py, ptrs, s_ime_ctx_n)`；两处原强转调用点（原 `:383`、`:783`）均已改走该函数（现 `:411`、`:813`）。全文件 grep `(const char *const *)s_ime_ctx` 零命中，`gateway_client.c gw_ime` 收到的已是合法指针数组。本条按任务要求只复核、不重复改，结论：**已消除，无需再动**。

---

## 3. 任务 B：按需销毁生命周期（P1，与 A 捆绑）

### B-0 前置：删页含弹窗必崩（复核 19 号 §2.2 / 05-3，"一接通就崩"的雷）

**原**：LVGL 9 删除次序是「先给被删对象自身派发 `LV_EVENT_DELETE`，再递归删子」（`lv_obj_tree.c obj_delete_core`），`ui_ds.c` 的注释与代码假设（"先子后父"）写反：`ui_ds_page_delete()` → `lv_obj_delete(root)` → `shell_root_delete_cb` 先 `lv_free(pg)` → 随后递归到弹窗 scrim → `modal_scrim_delete_cb` 读 `m->pg->modal` → **写已释放的 pg**。删页路径此前 0 执行所以没炸；**接通 close 的第一条"弹窗开着按返回"（memo/note 删除确认、kitchen 命名/取消确认、dl 历史弹层）就必现**。
**新**（`ui_ds.c`）：新增 `page_detach_modal()`（`:577`），`ui_ds_page_delete()`（`:513-527`）在删 root **之前**把 `pg->modal->pg = NULL`、`pg->modal = NULL`——scrim 的 DELETE 回调此后只走"判 NULL → `lv_free(m)`"分支，m 结构本身随页根递归删除回收；文件头与 `shell_root_delete_cb` 注释同步更正为 LVGL 9 真实删除次序。
**为什么**：审计明确"修复 05-4 时必须先修本条，否则一修就崩"——它是任务 B 的安全前提，不是可选重构。

### B-1 `ui_app_close()` 0 业务调用 → 离开即销毁

**原**：`ui_app_close()` 全仓仅自测调用；返回键 `ui_ds.c` 只 `ui_app_launch(LAUNCHER)` → `__app_switch_to()` 给旧页加 HIDDEN——无 destroy、`s_built` 不清、`s_app_page[]` 仍指向活对象，7 个 ON_DEMAND 页永驻（`ui_dl`/`ui_pomo` 定时器全速空转）。
**新**（`ui_app.c`）：
- 新增 `__app_teardown_on_demand(id)`（`:369-402`，幂等）：解键盘绑定（含 raw 属主）→ `destroy()` → `lv_obj_delete(s_app_page[id])` → `s_app_page=NULL`/`s_built=false`。全仓唯一拆页逻辑。
- `__app_switch_to()`（`:406`、`:425-430`）：旧前台是 ON_DEMAND 时，在 `on_hide()` 与容器隐藏之后**同步拆页**。收口点选在 `__app_switch_to` 而非各返回键，因为返回键、通知 RING/ALARM 弹回、浸泡切页、tab 切换**全部经过它**——不存在第二条"只 HIDDEN 不销毁"的离开路径。
- `__app_close_exec()`（`:492-507`）收敛为调用同一拆解：前台态走 `__app_switch_to(CLOCK)`（内部已拆），隐藏态补 `on_hide()` 后直接拆；心跳延迟关闭语义不变，重入由 `s_built` 幂等挡住。
- **快速重入安全**：拆解是同步的（拆完才显示新页），不存在"1s 窗口内页被心跳从脚下拆掉"的竞态；`ui_app_close()` 的请求-执行模式原样保留（自测仍在用）。

**为什么**：把销毁挂在前台切换的必经点上，一次性覆盖全部离开路径（这正是"修一类"），且不改注册表结构、不新增配置项、不动 `ui_ds` 组件的几何/API 面。

### B-2 返回键接线（`ui_ds.c shell_back_cb`，原 512-539 段）

**原**：`case UI_DS_BACK_LAUNCHER: case UI_DS_BACK_CLOSE: ui_app_launch(UI_APP_ID_LAUNCHER);`（两者等价，按需页只切不销毁）。
**新**（`:538-551`）：`BACK_LAUNCHER`（仅 7 个 ON_DEMAND 页使用）先 `(void)ui_app_close(ui_app_current_app())` 置关闭请求，再 `ui_app_launch(UI_APP_ID_LAUNCHER)`——拆页由 B-1 的统一路径同步执行，心跳稍后消费请求时 `s_built` 已 false 自然 no-op；`BACK_CLOSE`（media/files 常驻页专用）保持"只切回启动器"，常驻对象不销毁。
**为什么**：满足"返回键调 `ui_app_close()` 真正销毁"的验收口径；对 RESIDENT 误用时 `ui_app_close` 是 no-op，行为安全退化为原样。

### B-3 下载红点可见性（19 号复核 §7-5：只修 close 会复发）

**原**：`ui_dl.c` timer 无任何可见性判断，`HTTP_DL_DONE` 分支无条件 `http_dl_mark_done_seen()`——页隐藏态每秒清一次标志，启动器 1s 采样（`ui_launcher.c` `dl_badge_provider`）永远读不到。
**新**：
- 新增 `static bool s_visible`（`ui_dl.c:78`）；`ui_dl_on_show` 置 true（`:497`）、`ui_dl_on_hide` 置 false（`:503`）、`ui_dl_destroy` 置 false（`:541`）。
- **具体判断位置**：`ui_dl.c:384-390`，`case HTTP_DL_DONE:` 内 `if (s_visible) { http_dl_mark_done_seen(); }`。
**为什么**：三重口径闭环——①页可见：用户亲眼看到"完成"才清（原语义）；②页已销毁：tick 随页删除而停，标志留存 → 红点亮（B-1 生效后的常态）；③页隐藏但短暂存活（通知弹回的切换瞬间、心跳关闭窗口）：`s_visible=false` 挡住误清。三者合起来红点才真正可靠。

---

## 4. 镜像同步清单

构建源 → 镜像逐字节 `cp` + `cmp` 自检，**108 文件零不一致**：

```
src/TuyaOpen/apps/t5_terminal/src/*.c|*.h (106) + CMakeLists.txt + app_default.config (2)
  = 108 files, compared=108, diff=0（cmp 全部通过）
```

本次同步的 6 个文件：`ui_ime.c` `ui_ime.h` `ui_kbd.c` `ui_ds.c` `ui_app.c` `ui_dl.c`（每完成一个文件即同步一次，最终全量复检 108/108 一致）。

## 5. 编译结果

```
cd src/TuyaOpen && source ./export.sh && cd apps/t5_terminal
flock /tmp/t5_build.lock ../../.venv/bin/python ../../tos.py build

[NOTE]: ====================[ BUILD SUCCESS ]===================
 Target    : t5_terminal_QIO_0.13.0.bin
 Platform  : T5AI   Board : TUYA_T5AI_BOARD
```

- **BUILD SUCCESS**，产物版本 **0.13.0 不变**（`app_default.config` 未动）。
- 修改的 6 个文件无任何编译告警/错误；OTA 打包正常（1663.5K / 2940.0K）。

## 6. 未真机验证声明

**本轮全部改动未上真机验证**：板子离线，未烧录、未占用串口、未联网；以上结论均来自静态代码分析 + LVGL 9 源码语义核对 + 交叉编译（BUILD SUCCESS）。以下行为必须真机回归确认（建议并入 M3.5 真机清单）：

1. 键盘 show→hide→再 show 循环 20 次（设置页 SSID 输入框），确认无花屏/无数字行消失/无延迟崩溃（A-1 修复的可见症状）；
2. memo/note/kitchen/dl 各开一个弹窗后按返回，确认回启动器且再次进入正常（B-0 删页含弹窗路径）；
3. 下载进行中返回启动器，确认进度在后台推进、完成后启动器红点亮、点进下载页红点熄灭（B-1 + B-3 联动）；
4. pomo 运行中返回，1 分钟后回页确认剩余时间连续（状态归属表 POMO 行）；
5. memo 录音中按返回，确认"已自动保存"事件区提示与文件落盘（状态归属表 MEMO 行）；
6. 睡眠盒运行白噪音时返回，确认声音不停、闹钟到点弹回（状态归属表 SLEEP 行）；
7. P8 自测 8.4 ON_DEMAND 销毁路径仍 PASS（`ui_app_close` 语义未变，但拆解代码路径变了）。
