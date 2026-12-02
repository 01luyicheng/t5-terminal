# 存储 / 凭据 / 音频 / 相机 / BLE / 按键 审计报告

## 0. 审计范围与方法

**逐行读完的所有权文件**（构建源码 `src/TuyaOpen/apps/t5_terminal/src/`，合计约 5370 行）：

| 文件 | 行数 |
|---|---|
| fs_app.c / fs_app.h | 759 / 88 |
| fs_posix_shim.h | 59 |
| tf_check.c / tf_check.h | 658 / 48 |
| des_ecb.c / des_ecb.h | 182 / 31 |
| voice_memo.c / voice_memo.h | 714 / 172 |
| audio_app.c / audio_app.h | 653 / 76 |
| camera_app.c / camera_app.h | 857 / 60 |
| bt_app.c / bt_app.h | 432 / 73 |
| key_app.c / key_app.h | 400 / 54 |

**追调用链读过的文件**（只读关键段，不审计）：tuya_main.c（全文 167 行，初始化顺序）、ui_app.c / ui_memo.c / ui_media.c / ui_files.c / ui_settings.c / ssh_client.c / family_note.c / kitchen.c / pomo.c / sleepbox.c / gateway_client.c / net_app.c 的相关段；SDK 侧 tal_thread.c（线程回收语义）、platform/T5AI/t5_os/ap/components/fatfs/ffconf.h（FF_FS_REENTRANT）。

**手段**：全文件逐行 Read；`grep` 定位跨模块调用点（audio_app 全部 7 类 API 的调用方、des_ecb_encrypt 调用方、fs_app 状态的全部消费者、sleepbox_noise_yield 的使用面）；git log 只读浏览（20 个提交，确认 7edad46 "fs_posix_shim 深层根因修复"）；**在 /tmp 用 gcc 单文件编译 des_ecb.c 并以教科书测试向量验证**（key=133457799BBCDFF1 / pt=0123456789ABCDEF → 输出 85E813540F0AB405，逐字节一致；未构建固件、未联网）；AVI strh 头按 AVI 规格逐字段手工核对偏移。

**什么没看到**：无真机日志可复核（板子离线），fs_app.c / tf_check.c 注释里引用的 logs/*.log 未逐条核对内容；tkl_fs / tdl_audio / tdl_camera / NimBLE 驱动内部实现未深入；ui_note.c 未逐行（三层目录纠偏的完整性存疑，见第 4 节）；gateway 侧 /tts 实际返回长度分布未知。

---

## 1. 发现清单（按 P0→P3 排序）

### [P1] 音频无统一仲裁：同一互斥问题被 6 个声源用三种自制口径各写一遍，白噪音场景下提示音静默丢失、TTS 必然报错
- **类别**：架构割裂 / 交互体验
- **位置**：`audio_app.c:402-456`（唯一通道 play_extern_vol）；调用方各自为政——`family_note.c:135-142`、`ui_memo.c:826-835`、`voice_memo.c:508-524`、`kitchen.c:147-168`、`pomo.c:373-397`、`sleepbox.c:521-543`
- **现象**：喇叭只有 audio_app 一条通道，"谁给谁让路"没有集中策略。kitchen/pomo 是完整守卫（录音让、别人的播放让、白噪音 yield+stop、rec_pending 检查、下一拍重试）：
  ```c
  /* kitchen.c:154-168 */
      sleepbox_noise_yield();
      if (AUDIO_APP_PLAYING == st) {
          (void)audio_app_stop_play(); /* 停掉在播的噪音块，立即给铃让通道 */
      }
      ...
      (void)audio_app_play_extern_vol(s_bell, KTC_BELL_BYTES, ui_settings_bell_gain_pct());
  ```
  而留言机提示音是"有声音在放就放弃、无让路无重试"：
  ```c
  /* family_note.c:138-142 */
      st = audio_app_state();
      if (AUDIO_APP_RECORDING == st || AUDIO_APP_PLAYING == st) {
          return; /* 用户已再次按下录音 / 上一声未完：放弃，不抢占 */
      }
      (void)audio_app_play_extern_vol(s_chime, CHIME_BYTES, ui_settings_bell_gain_pct());
  ```
  备忘录页的 TTS 朗读则完全不处理白噪音：`ui_memo.c:827` 直接 `audio_app_play_extern(pcm, plen)`，白噪音 PLAYING 时被 audio_app.c:423 以 `OPRT_COM_ERROR` 拒绝，页面显示"播放语音失败"。
- **用户后果**：白噪音开着（睡前助眠是这台设备的核心场景）时：录完留言的确认提示音不响、无任何反馈，用户以为没录上；备忘录"朗读"永远失败并报错。厨房/番茄钟铃能响但响完白噪音不自动恢复。同一个"背景音 vs 提示音"问题，三个功能三种结局。
- **根因**：波次补丁开发——play_extern（wave2）、play_extern_vol（v0.12.1）、rec_pending（wave2 §4.1）、noise_yield（wave3b）是分四批"缝"进 audio_app 的，每批只改自己调用点的守卫，没有把"抢占/让路/恢复"收进一个仲裁者。sleepbox.h:105 只是用注释把规矩写给每个调用方看。
- **建议**：在 audio_app 内实现统一的"提交即仲裁"（登记声源类型：铃声类自动 yield 噪音、备忘录回放类排队或提示冲突），删除各调用点手写守卫。
- **信心**：高（全部调用点逐行核对，状态机路径无遗漏）。

### [P1] 状态栏 TF 徽标是开机一次性快照，插卡/拔卡/弹出后永不更新
- **类别**：代码缺陷 / 交互体验（fs_app 状态对 UI 的通信方式缺陷，对应重点 #3）
- **位置**：`ui_app.c:586-587`（唯一创建点，全文件无刷新）；对照 `ui_files.c:546-564`、`ui_media.c:279-285`（各自页内局部刷新）
- **现象**：
  ```c
  /* ui_app.c:586-587：UI 创建时读一次，之后没有任何代码再碰这个 label */
      lv_obj_t *store = label_new(status, fs_app_tag(), &lv_font_cjk_16,
                                  (FS_APP_STORAGE_TF == fs_app_storage()) ? UI_COL_OK : UI_COL_WARN);
  ```
  fs_app 没有任何状态变化通知机制（无回调/事件），只有 `volatile s_storage`（fs_app.c:29）；同屏 1s 心跳只刷时钟（ui_app.c:579-580）。文件页用 200ms hotplug timer 自刷、媒体页用 100ms timer 自刷，状态栏没有。
- **用户后果**：无卡开机（黄 "NONE"）→ 插卡 → 状态栏永远显示 NONE，用户以为卡没被识别；有卡开机（绿 "TF"）→ 文件页安全弹出 → 状态栏仍绿，用户以为还挂着。全局唯一的状态指示器长期说谎，与页内提示互相矛盾。
- **根因**：没设计就写——状态栏和 fs_app 巡检线程是两批功能（波 1 布局重排注释 ui_app.c:582-585 只说"存储徽标语义不变"），"热插拔后谁通知状态栏"这个问题从未被回答，各页各自打补丁。
- **建议**：状态栏 1s 心跳顺带比对 `fs_app_storage()`/`fs_app_ejected()` 变化即刷（一次 strcmp 级开销），或在 fs_app 加简单变化回调。
- **信心**：高（grep ui_app.c 全文确认 fs_app_tag/storage 仅出现在创建点与自测段）。

### [P1] v0.13 录音上限 10s→20s 只改了宏：14 处 UI 文案与注释仍宣称 10s，界面自相矛盾
- **类别**：代码缺陷（文档与代码脱节，验证止步于编译通过）
- **位置**：宏本体 `audio_app.h:20`（`AUDIO_APP_MAX_SEC 20`，注释 16-19 承认"录音逻辑自身限 10s 不受影响"——**实际不存在任何 10s 限长代码**）；死宏 `voice_memo.h:36`（`VOICE_MEMO_MAX_SEC 10`，全仓库零引用）；注释残留 `voice_memo.c:54,176,325,464,468`、`audio_app.c:427`、`audio_app.h:16`；UI 文案 `ui_media.c:113,125,413`、`ui_memo.c:218,925`、`ui_note.c:818`（UI 文件属他人范围，此处作为后果证据）。合计 14 处。
- **现象**：实际自动停点是 audio_app.c:155 的 `s_rec_bytes >= AUDIO_APP_MAX_BYTES`（20s/640KB）。但媒体页空闲文案是：
  ```c
  /* ui_media.c:125 */
      snprintf(buf, sizeof(buf), "空闲  最长 10.0s / %uKB", (unsigned)(AUDIO_APP_MAX_BYTES / 1024));
  ```
  同一行里"10.0s"和"640KB"互相矛盾；录音中显示"录音 x.x / 10.0s"却会录到 20s 才停。voice_memo.h:35-36 声称"单条录音最长 10 秒：与 audio_app 的 PSRAM 缓冲上限一致（如实标注，勿改大）"——v0.13 恰恰把它改大了，备忘录现在能录 20s。
- **用户后果**：三个页面的录音时长显示全部错误；按页面提示"最长 10s"预期操作的用户在第 10-20s 之间不知道录音仍在进行；"录满自动停"比宣称晚一倍。
- **根因**：打补丁不改根——v0.13 为容纳 TTS 把宏从 10 提到 20，只搜了编译期引用（VOICE_MEMO_MAX_SEC 本就是零引用死宏，grep 不到），没搜字符串字面量和注释里的"10s/10.0s"。
- **建议**：UI 时长文案一律由 `audio_app_max_ms()` 派生，删除或修正全部 10s 字面量；删除 VOICE_MEMO_MAX_SEC 死宏。
- **信心**：高（宏值、自动停点、全部文案行逐一核对）。

### [P2] 手写 AVI 头的 strh 帧率字段整体偏移 4 字节：dwRate=0、时长回填错位
- **类别**：代码缺陷
- **位置**：`camera_app.c:139-143`（构造）、`camera_app.c:237-242`（回填同样错）
- **现象**：strh chunk 数据区从 hdr+108 起，按 AVI 规格字段序 `dwInitialFrames=108+128, dwScale=132, dwRate=136, dwStart=140, dwLength=144`。代码写成：
  ```c
  /* camera_app.c:139-142 */
      __wr32(hdr + 128, 1);                      /* scale */
      __wr32(hdr + 132, (0 != fps) ? fps : 15);  /* rate */
      __wr32(hdr + 136, 0);
      __wr32(hdr + 140, 0); /* length，回填 */
  ```
  实际落位：dwInitialFrames=1、dwScale=15、**dwRate=0**（帧率=rate/scale=0）、dwStart 被回填成总帧数、dwLength 恒 0 且无人回填。avih 与 strf 的偏移核对无误，仅 strh 错。
- **用户后果**：装上相机模组后录出的 AVI 用 ffmpeg 等按 strh 计算帧率的工具解析得到 0 fps，部分播放器打不开或时长显示为 0；VLC 可能靠 avih 的 µs/frame 兜底。用户拿到的是"时好时坏"的视频文件，且因为模组缺件此路径从未被真机验证过。
- **根因**：无第三方库手写容器格式，字段偏移靠注释而非规格核对；验证止步于编译——硬件缺席导致写出的文件从未被任何播放器打开过。
- **建议**：strh 五个字段按 132/136/140/144 重排，回填 dwLength（offset 144）。
- **信心**：偏移错位：高（对照规格逐字段核对）；播放器实际影响：中。

### [P2] TTS 下载缓冲 700KB 与 audio_app 640KB 硬上限口径不一：超过 20s 的语音下载成功、播放必然失败
- **类别**：架构割裂（口径不一）
- **位置**：`gateway_client.c:1010-1016`（`tal_psram_malloc(700 * 1024)` 并按 700KB 读包体）、`audio_app.c:411`（`bytes > AUDIO_APP_MAX_BYTES`（640KB）拒绝）、`ui_memo.c:827-835`（失败显示"播放语音失败"）
- **现象**：gateway_client.h:24 写的内存契约是"TTS PCM 走 PSRAM（≤700KB）"，但消费端 play_extern 上限是 v0.13 定的 640KB。服务端返回 >640KB（约 >20s 语音）时：下载、剥 WAV 头、移交所有权全部成功，最后一步 `audio_app_play_extern` 返回 OPRT_INVALID_PARM，PCM 直接释放。>700KB 还会在 read_body 处静默截断。
- **用户后果**：长文本朗读每次都在"下载完成"后报错，用户重试也无用；问题在链路最末端才暴露，最难排查。
- **根因**：两模块容量口径各自演进（gateway 按 60 字 ≈15s≈480KB<700KB 设计，audio_app v0.13 提到 640KB 时没通知 gateway 收紧），没有单一"最大可播时长"权威常量。
- **建议**：gateway 下载缓冲与校验统一引用 AUDIO_APP_MAX_BYTES，超长在下载前按文本时长预判拒绝并提示。
- **信心**：代码链路：高；触发频率（服务端返回 >20s 音频的概率）：中。

### [P2] 相机模组已确认缺件不应答，代码仍按"硬件随时会来"运行：230KB PSRAM 常驻占用 + 无限期重试
- **类别**：性能稳定性 / 设计债
- **位置**：`camera_app.c:527-544`（缓冲分配先于设备查找，失败路径不释放）、`ui_media.c:287-301`（每 2s×3 次后改为每 60s 永久重试）、`README.md:137,361,391`（"GC2145 模组缺件/不应答，I2C 0x2C 无 ACK"）
- **现象**：
  ```c
  /* camera_app.c:527-544 */
      /* 双缓冲常驻 PSRAM：停止时也不释放，避免回调线程尚未退出时的悬空指针 */
      if (NULL == s_yuv_buf[0]) { s_yuv_buf[0] = (uint8_t *)tal_psram_malloc(CAMERA_YUV_BYTES); }
      if (NULL == s_yuv_buf[1]) { s_yuv_buf[1] = (uint8_t *)tal_psram_malloc(CAMERA_YUV_BYTES); }
      ...
      s_cam_hdl = tdl_camera_find_dev(CAMERA_NAME);
      if (NULL == s_cam_hdl) { ... return OPRT_NOT_FOUND; }   /* 两块缓冲已分出去，无人释放 */
  ```
  每次进媒体页，timer 先按 2s 间隔试 3 次，之后每 60s 试一次、永不停止；首次尝试即锁死 2×115.2KB PSRAM 与互斥锁。
- **用户后果**：在确认没有相机的板上，每次开机只要点开过一次媒体页，230KB PSRAM 与锁就永久占住（README.md:328-329 自己也记录了"相机 YUV 双缓冲 2×115 KB……停止后故意不释放，常驻 230 KB"，绝对量可承受但纯属浪费）；UI 永远显示"相机不可用"，拍照/录像按钮每次点了都报"相机未就绪"。
- **根因**：文档承认缺件（FINAL_FORM.md:128"属已知情况"），代码却没有编译期开关或"探测 N 次失败后冻结"的终态；重试参数（2s×3→60s）是对发热的补丁，不是对缺件的设计。
- **建议**：增加 T5_CAMERA_ENABLE 编译开关（默认关），或探测失败达上限后标记永久不可用并禁用拍照/录像按钮。
- **信心**：高（代码与 README 双向印证）。

### [P2] ext.conf 一次性应用且失败不重试，KV 未就绪时卡上配置静默丢失
- **类别**：代码缺陷 / 设计债
- **位置**：`fs_app.c:233-235`（硬编码 `tal_system_sleep(5000)` 等 KV）、`fs_app.c:244-249` 与 `293-295`（`__load_ext_conf()` 后无条件 `s_ext_done = true`）、`fs_app.c:120-153`（`__ext_conf_apply` 内 tal_kv_set 失败只打 WARN）
- **现象**：
  ```c
  /* fs_app.c:244-249 */
          if (FS_APP_STORAGE_TF == s_storage) {
              if (!s_ext_done) {
                  __load_ext_conf();
                  s_ext_done = true;      /* 无论应用成败都算"已应用" */
              }
  ```
  KV 就绪靠"开机睡 5 秒"赌 net_app_init 里的 tal_kv_init（net_app.c:74，tuya_main.c:85）已经跑完；ext.conf 里的 Wi-Fi/VNC 配置写入 KV 失败后本次开机不再尝试，也不影响 s_ext_done。
- **用户后果**：新卡/改过 ext.conf 的卡插上后偶尔"配置没生效"，重启才好；无任何 UI 反馈（只有日志），用户无从知道是卡上配置没写进去。
- **根因**：用固定 sleep 代替就绪事件、用一次性布尔代替"应用成功"确认——为修"KV 未就绪"这个时序 bug（fs_app.c:233-234 注释自述）打了最省事的补丁。
- **建议**：ext.conf 应用改到 net_app_init 之后由显式钩子触发，或 KV 写失败时保持 s_ext_done=false 下轮重试。
- **信心**：代码路径：高；实际触发（KV 就绪晚于 5s 的概率）：中。

### [P2] tf_check 每次开机在所有镜像上全卡递归遍历，产出只有日志；对监控录像卡是分钟级 IO 与 FATFS 锁争用
- **类别**：性能稳定性 / 设计债
- **位置**：`tf_check.c:605-623`（开机 15s 后体检，`tf_check_start` 在 tuya_main.c:116 无条件调用、注释明言"所有镜像都跑"）、`tf_check.c:92-194`（递归 walk，深度 4，逐文件 `tal_fgetsize`）、`tf_check.c:7`（文件头注释自述用途："用于判断这张 32G 卡是不是监控录像卡（/record + .mp4/.dav 大文件特征）"）
- **现象**：
  ```c
  /* tuya_main.c:114-116 */
      /* P7 TF 体检线程：开机 ~15 s 体检一次（只读，所有镜像都跑）； */
      tf_check_start();
  ```
  体检唯一的消费者是串口日志（自述"判断是不是监控录像卡"是开发期排查手段）；walk 对根目录每项、每个子目录逐文件 stat。FATFS 虽重入（ffconf.h:257 已验证 FF_FS_REENTRANT=1），但逐操作串行化意味着体检期间用户的录音落盘/文件操作要和它抢锁。
- **用户后果**：插着大容量卡的设备每次开机后台多跑一段无法关闭的遍历；期间保存录音、导出文件偶发变慢；普通用户从体检得不到任何东西（结果不进 UI、不进自检结论）。
- **根因**：开发期排障工具（判断"这是不是我的监控卡"）没有随问题关闭而被摘除，直接留在了交付镜像；"开机 15s"只是避开 UI 启动的补丁，不是产品决策。
- **建议**：体检纳入 T5_BOOT_SELFTEST_ENABLE 或专设调试开关；交付镜像只保留轻量挂载探测。
- **信心**：中（遍历耗时与争用程度取决于卡内容，未实测）。

### [P2] "格式化救卡"对未挂载的卡直接 mkfs，唯一的保护是串口日志里的 10 秒倒计时
- **类别**：代码缺陷（数据安全）
- **位置**：`tf_check.c:546-579`（卡不在挂载态也继续 mkfs，"成败以 mkfs 自身的 rc 为准（救卡尝试，审查后增补）"）、`fs_app.c:715-724`（eject 特意为它放宽成"未挂载也返回 0 只暂停巡检"）
- **现象**：
  ```c
  /* tf_check.c:551-572 */
          PR_WARN("TF FORMAT: card not mounted (storage=%d), mkfs on raw device", ...);
      ...
      PR_WARN("TF FORMAT WILL START IN 10s");
      tal_system_sleep(10000);
      if (0 != fs_app_eject()) { ... }
      rt = bk_vfs_mkfs("PART_NONE", "fatfs", &part);
  ```
  10 秒等待期内 UI 无弹窗、无蜂鸣（设备无电池但有喇叭却不用），确认只存在于日志流；之后对设备层 raw device 无条件 mkfs，无论卡上是什么。
- **用户后果**：仅在 `T5_TF_FORMAT_ENABLE=1` 测试镜像触发（默认 0，交付镜像不含格式化代码，tf_check.c:24-26、12）。但一旦有人拿测试镜像换了张好卡（比如把自己的卡插上去抓日志），10 秒后整卡数据（README 背景里就是监控录像）被清空。
- **根因**：为救一张已知坏卡定制的流程（注释自述"救卡尝试，审查后增补"），把"确认"降级为日志，且 eject 契约为它单点放宽（见 P3 fs_app eject 条目），两处补丁互为前提。
- **建议**：mkfs 前要求卡上不存在 `t5_term/` 之外的目录或非空根目录，否则中止；或至少要求生产镜像物理不含该代码。
- **信心**：代码：高；实际误删场景：中（依赖测试镜像被外借使用）。

### [P2] 拔卡感知最长延迟约 35 秒，期间写卡操作直接失败且各页对"无卡"的策略互相矛盾
- **类别**：设计债 / 交互体验
- **位置**：`fs_app.c:19`（`FS_APP_CHECK_MS 30000`）、`fs_app.c:259-278`（3×1s 探测确认）；策略分裂：`ui_memo.c:698-700`（无卡直接拒绝开始录音）、`ui_media.c:145-155`（无卡也开录，只在内存）、`camera_app.c:694-719`（无卡拍照静默转 PSRAM）
- **现象**：已挂载态巡检间隔 30s，探测到拔卡还需 3 次×1s 确认：卡拔出后最长约 33-35 秒内 `fs_app_storage()` 仍报 TF。此窗口内 memo 保存报"保存失败（卡满或写卡出错）"（ui_memo.c:745，文案把拔卡说成卡满）。同是"没卡能不能录"：备忘录页拒绝、媒体页允许（内存）、相机页静默降级，三页三种产品决策。
  ```c
  /* fs_app.c:19 */
  #define FS_APP_CHECK_MS     30000 /* 已挂载时的巡检间隔 */
  /* ui_memo.c:744-745 */
      } else {
          ui_ds_page_status(s_pg, "保存失败（卡满或写卡出错）", UI_DS_ST_ERR);
      }
  ```
- **用户后果**：拔卡后立刻保存录音/导出文件的用户在半分钟内收到误导性错误（"卡满"）；不同页面学到的"无卡行为"规则不一致。
- **根因**：fs_app 没有拔卡事件只有轮询（30s 是为压掉驱动偶发失败打的补丁，fs_app.c:251-254）；"无卡能不能录"这个产品问题没被统一决策，各页开发时各自拍板。
- **建议**：tkl_fs 驱动具备热插拔中断则订阅之；至少让 UI 在写卡失败时区分 storage 状态给出"卡已移除"文案，并统一三页的无卡策略。
- **信心**：代码：高；35s 上限由常量推算：高。

### [P2] SSH 主机私钥在 KV 读取异常时静默重建覆盖，设备身份悄悄更换
- **类别**：安全 / 设计债
- **位置**：`key_app.c:311-325`（"没有密钥或 KV 损坏，直接重建并覆盖"；保存失败时仅 `PR_ERR("kv save failed, key will be regenerated next boot")`）
- **现象**：`__key_load()` 因 KV 读取失败（存储异常、挂载问题）而非"首启无钥"时，走同一条重建路径：生成新钥、覆盖 KV。下次开机若 KV 仍异常，再换一把。
  ```c
  /* key_app.c:313-314 */
          /* 没有密钥或 KV 损坏，直接重建并覆盖 */
          PR_NOTICE("ssh key missing or broken, rebuild it");
  ```
- **用户后果**：SSH 客户端突然报 host key changed 警告（用户教科书反应是"中间人攻击"）；公钥指纹变化导致所有依赖 `key_app_pubkey_line()`（authorized_keys 配置页，ui_settings.c:657）配好的远端失效。低频但性质重。
- **根因**：把"首启生成"和"KV 异常"两种语义压进同一条 fallback，未区分处理（异常时应中止并显著报错，而非覆盖）。
- **建议**：`__key_load` 区分 OPRT_NOT_FOUND 与读取/解析异常，后者不覆盖，置错误态。
- **信心**：代码：高；触发条件（KV 异常概率）：中。

### [P3] voice_memo 让路白噪音后若播放失败，噪音已被掐死且不恢复
- **类别**：交互体验
- **位置**：`voice_memo.c:508-528`
- **现象**：
  ```c
  /* voice_memo.c:508-511 */
      if (AUDIO_APP_PLAYING == audio_app_state() && sleepbox_noise_playing()) {
          sleepbox_noise_yield();
          (void)audio_app_stop_play();
      }
  ```
  yield+stop 后 3 次重试 play_extern 都失败时（音档/内存问题），函数带错返回；噪音按设计"不自动恢复"（506-507 注释自述），用户点一条播不出的备忘录就永久失去了背景白噪音。
- **用户后果**：低频（重试窗口 60ms 通常够播放线程退出），但一旦发生无任何补偿。
- **根因**：让路是手写副作用，没有"提交失败则回滚"意识——仲裁缺失（P1 音频条目）的又一个局部代价。
- **建议**：仲裁下沉 audio_app 后此问题自然消失；短期可在失败分支调用 sleepbox_noise_resume 类接口。
- **信心**：中（失败分支代码确定，触发需三连败）。

### [P3] fs_app_eject 的头文件契约与实现相反，tf_check 依赖的是未记录的新语义
- **类别**：工程卫生（文档与代码脱节）
- **位置**：`fs_app.h:66-70`（"@return 0 成功；-1 当前没有已挂载的 TF"）vs `fs_app.c:715-724`（未挂载时置 `s_ejected=true` 并返回 0）
- **现象**：实现注释自述这是为 tf_check 格式化路径"审查后增补"的语义（坏卡挂载窗口只有 2s，等不了挂载态）。头文件没跟着改。
  ```c
  /* fs_app.h:68          vs      fs_app.c:721-723 */
   * @return 0 成功；-1 当前没有已挂载的 TF          s_ejected = true;
                                                    PR_WARN("fs_app eject: not mounted, pause watch only");
                                                    return 0;
  ```
- **用户后果**：无直接后果（ui_files.c:455 先查挂载态），但下一个按头文件理解 eject 的调用方会在"没卡"时意外冻结热插拔巡检。
- **根因**：打补丁只改实现不改契约。
- **建议**：更新 fs_app.h 注释并把"暂停巡检"拆成独立 API。
- **信心**：高（两处原文对照）。

### [P3] FS_APP_STORAGE_INTERNAL 是贯穿整个 fs_app 的死分支，注释与实现两处口径都不一致
- **类别**：工程卫生
- **位置**：`fs_app.c:346-347`（"内部 LittleFS 在本 SDK 上不可用……实测都会在 vPortFree 断言重启"）、`fs_app.c:388`（`fs_app_root()` 对 INTERNAL 返回 `"/data"`）、`fs_app.h:18,31`（注释写 `"/" LittleFS (usr_config)`、`/* "/sdcard" / "/" / NULL */`）、`fs_app.c:399-402`（`fs_app_writable()` 对永不出现的 INTERNAL 也返回 true）
- **现象**：init 只挂 TF（fs_app.c:348-352），INTERNAL 全链不可达；头文件注释却说根目录是 "/"，实现返回 "/data"。
  ```c
  /* fs_app.c:385-391 */
  const char *fs_app_root(void)
  {
      switch (s_storage) {
      case FS_APP_STORAGE_INTERNAL:
          return "/data";
  ```
- **用户后果**：无直接后果，但 fs_app.h 的接口注释在误导后续维护者；`fs_app_writable` 的语义（NONE 之外都可写）建立在一个不存在的状态上。
- **根因**：原设计"TF 优先、内部兜底"（fs_app.c:3 注释仍是这个标题）在实测断言重启后砍掉了兜底，却没清理分支与注释。
- **建议**：删除 INTERNAL 枚举值与相关分支，头文件只保留 TF/NONE 两态。
- **信心**：高。

### [P3] key_app.c 顶部两个 KV 派生常量是复制残留的死代码
- **类别**：工程卫生（复制粘贴）
- **位置**：`key_app.c:27-28`
- **现象**：
  ```c
  #define KEY_APP_KV_SEED  "vmlkasdh93dlvlcy"
  #define KEY_APP_KV_KEY   "dflfuap134ddlduq"
  ```
  全文件零引用（grep 证实）；形制与 net_app.c:74 `tal_kv_init` 的 seed/key 参数一致。key_app 刻意不调 tal_kv_init（key_app.c:304-305 注释），这两个常量是照抄模板后没用上的残留。
- **用户后果**：无；但误导读者以为 key_app 参与 KV 初始化，与 304 行注释互相打架。
- **根因**：从 net_app 复制初始化骨架后裁剪不彻底。
- **建议**：删除。
- **信心**：高。

### [P3] tf_check 递归遍历里的 fname 是分配并清零后从未使用的死变量
- **类别**：工程卫生
- **位置**：`tf_check.c:96-99`
- **现象**：
  ```c
      char path[TF_PATH_MAX];
      char fname[TF_NAME_MAX];
      ...
      memset(fname, 0, sizeof(fname));
  ```
  函数体后续只用 `name`（tal_dir_name 取出）与 `path`，fname 全程未读写。
- **用户后果**：无；每层递归白占 40 字节栈。
- **根因**：重构残留（前 5 文件名改由 out 参数收集后忘了删）。
- **建议**：删除。
- **信心**：高。

### [P3] bt_app 扫描表满 12 条静默丢弃新设备；短名占位后完整名永不更新
- **类别**：交互体验 / 工程卫生
- **位置**：`bt_app.c:109-111`（`if (s_dev_n >= BT_APP_MAX_DEV) return;`，无日志无 UI 提示）、`bt_app.c:121-124`（"已有名字就保留"，0x08 简称先到则 0x09 完整名被永久忽略）
- **现象**：BLE 页列表永远最多 12 项，拥挤环境下后出现的设备直接不可见；先以简称广播的设备在列表里永远显示简称。
  ```c
  /* bt_app.c:109-111 */
          if (s_dev_n >= BT_APP_MAX_DEV) {
              return;
          }
  ```
- **用户后果**：目标设备"扫不到/名字不对"时用户无从判断是没开机还是列表满了。
- **根因**：固定数组是为省内存的合理选择，但"满了"这个状态没有上报渠道；名字更新策略只考虑了防冲刷没考虑升级。
- **建议**：表满时通过 bt_app_msg 提示；同名条目允许用完整名覆盖简称。
- **信心**：高。

### [P3] camera_app 的拍照/录像结果槽不随 stop/start 清零，上一会话结果会串场
- **类别**：代码缺陷（边缘）
- **位置**：`camera_app.c:571-581`（start 的重置清单里没有 `s_shot_result`）、`camera_app.c:604-634`（stop 也不清）、消费点 `ui_media.c:338`（timer 每 tick `camera_app_take_result`）
- **现象**：若用户在录像收尾（rec_finalize 写 s_shot_result，camera_app.c:273）后、timer 下一次 100ms tick 前离开页面，结果滞留；下次进媒体页 timer 第一次 tick 就把它当新结果弹出提示。
  ```c
  /* camera_app.c:571-581 start 的重置清单（无 s_shot_result） */
      s_pub_idx = 0;
      s_frame_seq = 0;
      ...
      s_shot_pending = false;
  ```
- **用户后果**：偶尔在刚进页面时看到上一段录像"已保存"的提示，轻微误导。
- **根因**：重置清单靠手工枚举，加字段时漏更新。
- **建议**：camera_app_stop 与 start 中 memset s_shot_result。
- **信心**：中（时序窗口 100ms，需快速退页）。

### [P3] key_app 把 mbedTLS 全局分配器切到 PSRAM，而网关线程在它之前启动——存在跨堆释放的理论竞态
- **类别**：性能稳定性（低概率高危）
- **位置**：`key_app.c:92-103`（`mbedtls_platform_set_calloc_free(tal_psram_calloc, tal_psram_free)`，全局生效且一次性）、`tuya_main.c:76`（`gw_client_init()` 先行）、`tuya_main.c:88`（`key_app_init()` 后行）
- **现象**：网关后台线程先启动并可能发起 TLS；若握手在 key_app_init 换分配器前已用默认堆分配 mbedTLS 内存，切换后这些块释放时会走 tal_psram_free——跨堆释放未定义行为。
  ```c
  /* key_app.c:101-102 */
      mbedtls_threading_set_alt(__mtx_init, __mtx_free, __mtx_lock, __mtx_unlock);
      mbedtls_platform_set_calloc_free(tal_psram_calloc, tal_psram_free);
  ```
- **用户后果**：联网且网关握手极快时可能堆损坏/崩溃；板子离线时不触发，难以复现。
- **根因**：key_app 为省内部 SRAM 做的全局副作用，没有和启动顺序协调（注释只论证了"锁必须自己装"，没论证分配器切换的时序安全）。
- **建议**：把 __crypto_env_init 提到 gw_client_init 之前（user_main 最前），或改用 mbedTLS 内存池而非全局替换。
- **信心**：低（竞态窗口存在性由代码顺序推定，未验证 gw 线程首包时机）。

---

## 2. 系统性反模式（本范围内反复出现）

### 2.1 "波次补丁 + INTEGRATION.md"工作流泄漏进产品代码，功能以缝补方式长在共享状态机上
代码注释大量引用仓库根的 wip_wave*/INTEGRATION.md（共 5 个 wip 目录：weather/wave2/wave2b/wave3/wave3b）作为权威说明：
- `voice_memo.c:13-17`："目录上下文（wave3 增量补丁，见 wip_wave3/INTEGRATION.md §3）……三层防御（+family_note 入口 __ensure_dir）保证目录不串"——一个目录变量需要三个入口各自纠偏来防串；
- `audio_app.h:44`："play_extern……（v0.10 集成：wip_wave2 INTEGRATION §4 无 S3 分支版，四模块统一权威）"；`audio_app.c:35`："v0.10（wip_wave2 §4.1）：录音产生且尚未落盘……专用标志"；`audio_app.c:487-489`："套锁（wave3b INTEGRATION §2.3）"；
- `ui_media.c:212-215`："v0.11（wave2b INTEGRATION §5）：保存的录音同步复制一份进 memo/……一行集成点"；`pomo.c:386-394`："wave3 审查修复：不再用 READY && audio_app_bytes()>0 反推……旧守卫会把刚播完一条留言永久误判"。
后果直接构成 P1-1（守卫口径分裂）与 voice_memo 的目录三重防御：每波加一个调用点就补一条守卫/一层纠偏，从无整体设计。注释记录的是补丁史而非当前设计，新人（和审计）必须考古 wip 文档才能理解语义。

### 2.2 改一处、口径不改：常量/契约变更不触发全文检索
- 10s→20s：11 处文案/注释/死宏残留（P1-3）；
- gateway 700KB vs audio 640KB：两个模块各自定义"最大语音"且互不引用（P2）；
- fs_app_eject 语义放宽后 fs_app.h 契约未更新（P3）；fs_app_root 注释 "/" vs 实现 "/data"（P3）；
- eject 未挂载返回 0 的新语义只为 tf_check 单一调用方定制，记录在实现注释里而非接口契约。
同一根因：没有"改公共常量必须 grep 字面量与注释"的纪律，验证止步于编译通过。

### 2.3 对硬件异常的防御各自发明，无共享抽象
同一张"会中途掉线的卡/缺件的相机"，三套互不相干的判死与重试策略：
- fs_app.c:251-278：挂载态 30s 轮询 + 3×1s 探测确认才判死（防"偶发失败误卸载"）；
- tf_check.c:205-249：45s 试开根目录 + walk 后复探一次（"卡会在访问中途掉线……撞上哪个可用期就用哪个"）；
- ui_media.c:287-301：相机 2s×3 → 60s 无限重试。
外加 eject/reject 状态（fs_app.c:26 s_ejected）与 storage 快照（无事件），UI 三处各自轮询比对。没有一个"存储健康状态"的单一权威，也没有任何变化通知——P1 徽标与 P2 拔卡延迟都是这个空缺的衍生品。

### 2.4 静默降级/静默放弃作为默认错误处理
- family_note.c:138-142：提示音在占用时放弃，无日志无 UI（用户可感知功能消失）；
- bt_app.c:109-111：扫描表满静默丢弃；
- camera_app.c:707-709：拍照无卡静默转内存（UI 另有提示，模块层无声）；
- key_app.c:311-325：KV 异常静默重建身份（最危险的静默）。
多数出处注释都写明"降级不中断流程"的善意动机，但"用户知道发生了什么"从未被当作需求。

---

## 3. 做得对的地方

1. **fs_posix_shim.h 是全仓库罕见的根因修复**：它追到了 tal_fs 双实现分支（ENABLE_FILE_SYSTEM 未定义时落 littlefs 分支）这一真正病因，且明确论证了为什么不能开宏（会连带切换 tal_kv 后端丢全部 KV，fs_posix_shim.h:19-21）；映射覆盖完整——我 grep 了全应用所有 `tal_f*/tal_dir_*/tal_fs*` 调用点，18 个文件系统符号全部被宏映射或 inline 包装（tal_fsync 的类型转换 inline 写法还规避了 -Werror；第 19 个匹配 tal_free 属 tal_api 内存族，与文件系统无关）。
2. **并发前提有据**：tf_check.c:90 声称的 FF_FS_REENTRANT=1 在平台 ffconf.h:257 得到证实，fs_app 不加应用级大锁的决定成立；录音回调只 memcpy（audio_app.c:125-159）、播放独立线程分帧（164-212）、LVGL 不进回调，线程边界干净。
3. **audio_app 的资源纪律好**：init 的信号量/互斥/线程/PSRAM 错误路径全部逆序释放（audio_app.c:263-293）；`s_rec_pending` 专用标志精准解决了"播放复用 s_rec_bytes 导致铃声误判有未保存录音"的真实 bug（32-35 注释与 pomo.c:386-394 的修复记录互相印证）；铃声增益在锁内、信号量 post 前缩放，避免竞态（audio_app.c:429-445）。
4. **voice_memo 的 WAV 输入校验扎实**：__wav_check 对声明 data 长度与实际文件大小对账取小、拒绝非 16k/16bit/mono、半截文件不越界读（voice_memo.c:78-134）；删除文件同步失效同 PCM 装载缓存（683-687）；同名探测只读 is_exist、绝不带副作用试探（137-139 注释明言）。
5. **des_ecb 实现正确且用途正当**：仅用于 VNC Auth 协议规定的 DES 挑战应答（vnc_client.c:537-538，协议本身要求 DES），不是拿 ECB 存凭据；教科书向量实测逐字节一致；不启用 mbedTLS DES 以免影响 TLS 配置的取舍（des_ecb.h:5-8）有明确论证。
6. **key_app 的底层细节过硬**：PKCS#8 DER 写在缓冲尾部、按返回长度回溯起点（key_app.c:198-206）；为不走涂鸦云而自装 threading_alt 的必要性论证（86-91）与熵源替换（112-127）都交代了 SDK 缺陷依据；authorized_keys 行保留 base64 '=' 填充（289-290）这种坑位有注释。
7. **"线程函数永不 return"的规避属实且必要**：SDK tal_thread.c:234-270 核实——线程函数返回后包装层死等 THREAD_STATE_STOP，无人调 tal_thread_delete 则永久自旋；fs_app.c:222-224、tf_check.c:629-632 的常驻循环是正确应对且注释了原因。
8. **bt_app 内存与线程纪律**：扫描结果固定静态数组（bt_app.c:32）、NimBLE 回调只碰锁内数据不碰 LVGL（127-191）、deinit 失败也落到关闭态并有注释（262）。

---

## 4. 未覆盖 / 需真机验证的疑点

- fs_app.c:346-347 引用的内部 LittleFS `vPortFree` 断言重启（logs/p3_boot_v0.1.0_assert.log）无法复现；若 SDK 更新修复，INTERNAL 死分支的死因会失效。
- tal_system_get_random 作 mbedTLS 唯一种子（key_app.c:112-127）的随机质量决定 SSH 主机钥强度，需真机采样检验。
- key_app.c:92-103 全局分配器切换与 gw_client_init（tuya_main.c:76）的竞态窗口：需联网真机抓 gw 首次 TLS 与 key_app_init 的先后。
- gateway /tts 服务端实际返回长度分布——决定 700/640KB 口径问题（P2）的触发频率。
- 相机装模组后：AVI strh 错位在主流播放器的实际表现（P2）；240×240 预览与 3.5" 320×480 屏的 canvas 映射由 UI 审计员核。
- tf_check 递归 walk 在 32G 监控卡上的实测耗时与录音落盘争用程度（P2）。
- ext.conf 以明文在可拔卡上携带 Wi-Fi/VNC 口令并落入 KV 的安全面（fs_app.c:197-206）——属安全审计员范围，此处仅指出明文落卡事实。
- ui_note.c / family_note.c 与 voice_memo 的目录纠偏是否在快速切页竞态下有漏网（只读了 family_note 纠偏段，ui_note 未逐行）。
- BLE 中央角色连接建立后无任何 GATT 读写/数据交换（bt_app.c 全文只有 connect/disconnect/scan），"配对"实际是空连接——该功能的存在价值与后续规划需产品侧确认（bt_app.h:10-12 注释自认"本轮只做到链路连接"）。
- tdl_audio_close 后 AO 缓冲排空行为（README 提到约 1s 出声延迟）可能造成 stop 后尾音，未验证。

---

## 5. 给总审的最重要结论

1. 音频是全系统最割裂的子系统：唯一通道被 6+ 声源共用，"谁给谁让路"以三种手写守卫各写一遍，白噪音场景下留言提示音静默丢失、TTS 必然报错——必须有一个统一仲裁者而不是更多补丁。
2. v0.13 把录音缓冲从 10s 提到 20s 只改了一个宏，14 处 UI 文案与注释仍在宣称 10s，同一行甚至出现"最长 10.0s / 640KB"的自相矛盾——"验证止步于编译通过"的直接实证。
3. fs_posix_shim.h 是仓库里少见的真根因修复（病因、为什么不能开宏、映射覆盖全部交代），它的价值应当作为平台级知识沉淀，而不是埋在一个头文件的注释里。
4. 相机整条链路（模组缺件不应答、230KB PSRAM 照常常驻、每 60s 永久重试、手写 AVI 头 strh 字段错位导致 dwRate=0）从未被端到端打开过一个文件——硬件缺席让"编译通过"冒充了"完成"。
5. 存储健康状态没有单一权威：判死/重试/让路策略分散在 fs_app、tf_check、三个 UI 页里口径各异，状态变化无事件通知，状态栏 TF 徽标因此是开机快照、永不更新——建议总审把"存储状态通知机制 + 音频仲裁"列为两个最高优先级的结构性补课项。
