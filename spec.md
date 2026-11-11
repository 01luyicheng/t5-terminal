# P2 规格：LVGL 主界面 + 触摸软键盘（T5 / TUYA_T5AI_BOARD）

## 1. 目标与验收标准

在 320×480 RGB565（ILI9488）+ GT1151QM 触摸上跑一个自编 LVGL 9 应用，满足：

1. 4 个页面（HOME / TERM / FILES / SETTINGS），点击顶部标签可切换，当前页高亮。
2. HOME 页有一个可聚焦文本框 + “EDIT” 按钮；点击后弹出全屏软键盘。
3. 软键盘能输入：数字、小写字母、大写字母（Shift 单次生效）、符号（第二套布局）、空格、退格、换行，以及隐藏键盘。
4. 输入内容实时回显在文本框。
5. 板上可复现：烧录后启动日志无 LVGL/触摸报错；启动 5 秒后自动执行一次 UI 自测并打印 PASS/FAIL 与输入结果。
6. 实测数据随阶段报告：固件 bin 大小、flash 余量、PSRAM/SRAM 堆余量、LVGL 刷新帧率（perf monitor）。

不做（本阶段明确排除）：中文/日文字库（Montserrat 无 CJK，避免豆腐块，界面先用 ASCII）、Wi-Fi/蓝牙、录音、相机、SSH、VNC。这些留给 P3/P4/P5。

## 2. 工程结构（全部新建，位于 `src/TuyaOpen/apps/t5_terminal/`）

| 文件 | 作用 |
|---|---|
| `app_default.config` | 板型 + LCD + LVGL + 触摸配置 |
| `CMakeLists.txt` | 应用库，`aux_source_directory(${APP_PATH}/src ...)`，镜像 `examples/get-started/sample_project/CMakeLists.txt` |
| `src/tuya_main.c` | 启动 banner、`board_register_hardware()`、`lv_vendor_init(DISPLAY_NAME)`、建 UI、`lv_vendor_start(5, 8*1024)`、5s 后自测、周期打点日志 |
| `src/ui_app.h` / `src/ui_app.c` | 状态栏、标签栏、4 页面、页面切换、自测入口 |
| `src/ui_kbd.h` / `src/ui_kbd.c` | 自绘软键盘（5 行 × 3 布局），绑定 textarea |

### 2.1 `app_default.config`

```ini
CONFIG_PROJECT_VERSION="0.1.0"
CONFIG_BOARD_CHOICE_T5AI=y
CONFIG_TUYA_T5AI_BOARD_LCD_35565=y
CONFIG_ENABLE_LIBLVGL=y
CONFIG_ENABLE_LVGL_TP=y
```

说明：`TUYA_T5AI_BOARD_LCD_35565` 会 `select ENABLE_DISPLAY / ENABLE_TP / ENABLE_LVGL_OS_FREERTOS / ENABLE_LVGL_DUAL_DISP_BUFF`；LVGL 版本走 Kconfig 默认 v9；`DISPLAY_NAME` 默认 `"display"`（display Kconfig）。

## 3. 界面布局（320×480，单位 px）

| 区域 | 位置/尺寸 | 内容 |
|---|---|---|
| 状态栏 | y=0..27，全宽 | 左：`T5 TERMINAL`；右：`SRAMxx PSRAMxx`（启动时采样，静态显示） |
| 标签栏 | y=28..67，4×80 宽 | HOME / TERM / FILES / SETTINGS，选中项反色 |
| 内容区 | y=68..480 | 每页一个 `lv_obj`，仅当前页可见 |
| 软键盘 | y=480-206..480，320×206，默认隐藏 | 5 行按键，覆盖在内容区之上（最后创建） |

字体：默认 Montserrat 14（`lv_conf.h` 已启用），标题用 Montserrat 24。全部界面文本 ASCII。

### 3.1 页面内容

- **HOME**：标题 `Soft Keyboard Demo`；`lv_textarea`（单行可换行，占位符 `tap EDIT to type...`）；按钮 `EDIT`（点击 → `ui_kbd_show()` 并聚焦该 textarea）；下方 `status` 标签显示按键计数。
- **TERM**：静态文字 `SSH terminal - P4`，淡色；一个只读 `lv_textarea` 展示键盘输入也能进终端（复用同一个键盘绑定）。
- **FILES**：静态文字 `Storage - P3`，`(TF card / LittleFS will be shown here)`。
- **SETTINGS**：静态文字 `Wi-Fi / BT / Display - P4`。

### 3.2 软键盘布局（320 宽，按键高 36，左右边距 4，间距 2）

行 0（数字，始终存在）：`1 2 3 4 5 6 7 8 9 0`，每键 30 宽。
行 1：字母布局 `q w e r t y u i o p`（10×30）；符号布局 `! @ # $ % ^ & * ( )`。
行 2：字母 `a s d f g h j k l`（9×30）+ `DEL`（26 宽，右对齐）；符号 `- _ = + [ ] { } ;` + `DEL`。
行 3：`SHIFT`（44）+ `z x c v b n m`（7×30）+ `.`（30）+ `ENTER`（40）；符号布局为 `/ \ | : ' " < > ?` 共 9 个 + `ENTER`。
行 4：`123/ABC`（60）、`SPACE`（150）、`HIDE`（60）。

按键行为：

| 键 | 行为 |
|---|---|
| 普通字符 | `lv_textarea_add_text(active_ta, label)`；若当前为 SHIFT 单次态，插入大写后自动回小写 |
| `SHIFT` | 切到大写布局；再按一次回小写（单次生效） |
| `123` / `ABC` | 切符号布局 / 回字母布局 |
| `DEL` | `lv_textarea_del_char(active_ta)` |
| `SPACE` | 插入一个空格 |
| `ENTER` | 插入 `\n` |
| `HIDE` | 隐藏键盘（不取消 textarea 焦点） |

textarea 获得焦点（`LV_EVENT_FOCUSED`）时自动显示键盘；`LV_EVENT_DEFOCUSED` 不自动隐藏（避免点键盘时丢焦点）。

## 4. 自测（板上可验证，无需人手触摸）

`ui_selftest()` 在 UI 建好后 5 秒由独立线程触发，输出到 `ttyACM1` 日志：

1. 依次 `lv_obj_send_event(tab[i], LV_EVENT_CLICKED, NULL)`，断言当前页索引 `i`，打印 `P2 TAB %d OK`。
2. 切回 HOME，对文本框调用键盘处理函数序列：`a`、`SHIFT`、`b`、`1`、`123`、`!`、`DEL`、`SPACE`、`ENTER`、`HIDE`，断言文本框内容为 `aB1 \n`（逐字符打印实际值）。
3. 打印 LVGL 版本、`LV_MEM` 使用量（若可读）、以及 `tal_system_get_free_heap_size()`。
4. 任一断言失败打印 `P2 SELFTEST FAIL: <case>`；全过打印 `P2 SELFTEST PASS`。

触摸链路验证：自测只证明 UI 逻辑；触摸硬件是否工作看启动日志里 `Tp Product id: 0x......37`（GT1151 读到 ID）与 LVGL indev 创建成功。真实手指点击由用户在板子上确认（日志会打印 `TOUCH press x y`，可在按键回调里加，仅 debug 级）。

## 5. 烧录与回滚（每阶段强约束）

1. 烧录前把当前可回滚镜像落到 `firmware/`：本阶段板上是原厂 `DuckyClaw`，已有整片 dump `backup/original_flash_acm0.bin`（sha256 见可行性报告），复制一份为 `firmware/pre_p2_original_dump.bin`，不重复读片。
2. 构建产物：`apps/t5_terminal/dist/t5_terminal_QIO_0.1.0.bin`，复制到 `firmware/p2_ui_v0.1.0.bin`。
3. 烧录：`tools/tyutool_cli --plain write -d t5ai -p /dev/ttyACM0 -f firmware/p2_ui_v0.1.0.bin`。
4. 采集启动日志：`/dev/ttyACM1` @460800，DTR 复位 `/dev/ttyACM0`。
5. 回滚：`tools/tyutool_cli --plain write -d t5ai -p /dev/ttyACM0 -f backup/original_flash_acm0.bin -s 0x0`（仅当 P2 固件不可用时执行）。

## 6. 实测数据采集项（阶段报告用）

- bin 文件字节数；相对 8 MB flash 的占用（`8,388,608` B）与余量。
- 启动后 `tal_system_get_free_heap_size()`（内部 SRAM）与 PSRAM 空闲；LVGL 缓冲分配是否落在 PSRAM（日志）。
- LVGL `LV_USE_PERF_MONITOR=1` 屏幕右下角 FPS/CPU；自测时连续 3 次读取 `lv_refr_get_fps_avg()` 写日志。
- 触摸 ID、是否创建 indev。

## 7. 文档

新建 `t5-board/README.md`：
- 项目定位、阶段状态表（P2 完成 / P3-P5 进行中）。
- 构建与烧录命令、回滚命令。
- **flash 预算**：8 MB 分区占用表（bootloader / app / LittleFS），P2 bin 实测大小。
- **PSRAM 使用**：16 MB 中 LVGL 帧缓冲、LVGL 堆、应用堆的实测/估算值。
- **硬件待办（明确写死）**：本板无电池与充电管理，软件不显示电量；需外加 3.7V 锂电 + TP4056/IP5306 + MAX17048（若要电量）；外壳 3D 打印；TF 卡。
- 已知限制：无 Linux、无原生 RDP（VNC 替代）、无 CJK 字库（P2 界面为 ASCII）。

## 8. 风险与对策

| 风险 | 对策 |
|---|---|
| LVGL 9 + FreeRTOS 下 PSRAM 栈/堆不足 | 先用官方 demo 相同参数 `lv_vendor_start(5, 8*1024)`；启动日志确认无 alloc fail |
| 320×480 上 5 行键盘过高遮住输入框 | 键盘高 206，输入框在 y≈90，始终可见 |
| RGB 屏刷新撕裂/闪烁 | 沿用板级 `ENABLE_LVGL_DUAL_DISP_BUFF`；如闪烁改 `CONFIG_ENABLE_LVGL_PARTIAL_FLUSH` |
| 自测 `lv_obj_send_event` 在 LVGL 线程外调用导致锁问题 | 自测在应用线程中先 `lv_vendor_disp_lock()` 再操作，完成后 unlock |
| 字体缺 CJK | 本阶段全 ASCII；P3 再加 `LV_FONT_SIMSUN_16_CJK` 子集或自制点阵 |

## 9. P5：远程桌面（RFB/VNC）

### 9.1 协议取舍：为什么是 RFB 而不是 RDP

用户要求"RDP 客户端（连别的 RDP 服务器）"。在本项目中**不实现原生 RDP**，理由：

- RDP 需要 TLS + CredSSP/NLA + 一整套私有 PDU（`X.224`/`MCS`/`GCC`）+ 多种编解码器（RemoteFX、Bitmap、NSCodec），
  代码量远超 VNC 的 raw/copyrect；本 SDK 的 mbedTLS 也未开放所需套件全集。
- RFB 协议简单、可增量、能只发脏矩形，320×352 屏上够用；且 xrdp / Windows 都有 VNC 服务端可选。
- 因此**本板用 RFB/VNC 覆盖"远程桌面"需求**；要连只开 RDP 的 Windows，需在目标机装 VNC 服务端
  （如 TightVNC/UltraVNC），或在中间机跑 xrdp + 其 VNC 后端。这一点写进 README 的已知限制。

### 9.2 协议范围（已实现并真机验证）

| 项 | 实现 |
|---|---|
| 版本协商 | RFB 3.3 / 3.7 / 3.8（3.3 用 u32 安全类型，3.7+ 用类型列表） |
| 认证 | None(1)、VNC auth(2)（DES-ECB 挑战响应，口令每字节比特反转） |
| 像素格式 | 客户端请求 32bpp / depth24 / truecolor / RGB shift 16/8/0；兼容 16/32bpp 与 mask 慢路径 |
| 编码 | raw(0)、copyrect(1)、DesktopSize(-223) |
| 输入 | PointerEvent(5) 三态（按下/移动/抬起）、KeyEvent(4)（X11 keysym） |
| 传输 | 单网络线程 + PSRAM 帧缓冲 + 序号交接；UI 线程 `take_frame` 只 memcpy，不阻塞 |

### 9.3 关键实现约束（踩过的坑，写死防回归）

1. **SetPixelFormat 必须发 20 字节**（`1 类型 + 3 填充 + 16 像素格式`）。少 1 个填充字节会让服务端
   把下一条消息的首字节当填充吃掉，字节流永久错位：握手仍显示成功，但**永远收不到帧**。
   测试服务器日志会出现"两条 SetPixelFormat"这一特征现象。
2. ServerInit 的桌面名超过本地缓冲时，剩余字节必须**读掉**，否则同样错位。
3. DES 不用 SDK 的 `MBEDTLS_DES_C`（Kconfig 中被 `ENABLE_CUSTOM_CONFIG` 隐藏；开启 CUSTOM_CONFIG
   会连带关闭 mbedTLS 的 MFL / VARIABLE_BUFFER 默认项并触发 `-Werror`）。自带 `des_ecb.c`。
4. 线程退出不自杀，`tal_semaphore_post` 后由 `vnc_client_close()` 回收，避免 join 竞态。

### 9.4 验证方式（可复现）

1. 开发机跑 `tools/vnc_test_server.py`（`--bind 0.0.0.0`；`--password` 走 VNC auth）。
2. 同一 Wi-Fi 下板子与开发机**被 AP 隔离**（互 ping 不通、TCP 18s 超时），因此走 frp 隧道：
   独立实例 `frpc -c tools/t5-frpc-vnc.toml`（5900→13490 / 5901→13491），
   不改系统 `/etc/frp/frpc.toml`。
3. 板上自测：`ui_app.c` 末尾 P5 块连接测试目标 → 等 READY → 等首帧 → 发指针+按键 → 统计 3s 帧率
   → 校验帧非黑 → 打印 `P5 SELFTEST PASS/FAIL`。
4. 交叉验证：服务器日志应出现 `SetPixelFormat`、`SetEncodings (0,1,-223)`、
   `FBU request full`、`PointerEvent mask=1/0`、`KeyEvent down/up keysym=0x0041`。

### 9.5 本阶段实测（v0.7.3 / v0.7.4，已烧录）

| 指标 | None 认证 (v0.7.3) | VNC auth (v0.7.4) |
|---|---|---|
| TCP 建连 | 12 ms | 14 ms |
| 握手完成（到 READY） | 261 ms | 140 ms |
| 首帧 | 1136 ms | 1077 ms |
| 3 s 平均帧率 | 2 fps | 4 fps |
| 3 s 收流量 | 483 kB | 535 kB |
| 帧内容校验 | 112640/112640 非黑 | 同 |
| PSRAM 空闲 | 5,868,344 B | 5,868,160 B |

说明：测试服务器每帧整屏 raw 发送（320×352×4 ≈ 450 kB），本地环回带宽不是瓶颈，
板端瓶颈在"4 字节/像素 → RGB565 转换 + 反向映射写 PSRAM"，故帧率低；
真实 VNC 服务端会用脏矩形，有效帧率会高得多。后续可加 `ZRLE`/`Tight` 编码提升。

### 9.6 性能优化（v0.7.6，已实测）

先在 v0.7.4 上确认瓶颈不是带宽（服务器只发脏矩形，时钟区域约 160 kB/s），而是两处：

1. **逐像素查反向映射表**：即使远端尺寸等于画布（320×352），每像素仍做两次查表 + 内层双循环写。
2. **帧交接等待 150 ms**：网络线程每帧最多等 UI 取走 150 ms，理论上限 6.6 fps。

对应改动：

| 改动 | 做法 |
|---|---|
| 1:1 快路径 | `s_identity` 判定（源尺寸==画布且无偏移）后整行走 `__vnc_row_to_565`，跳过查表 |
| 行转换无分支 | 常见 32bpp RGB888 直接按 `p[2]/p[1]/p[0]` 取 RGB；16bpp 走两字节拼装 |
| 帧交接等待 | `VNC_FRAME_WAIT_MS` 150 → **60** |
| UI 取帧频率 | VNC 页定时器 100 ms → **50 ms** |
| 可观测性 | 每 5 s 打一条 `VNC perf: fps / kB/s / frames / rx` |

实测（v0.7.6，同一服务器、同一链路，12 秒窗口）：

| 指标 | v0.7.4 | v0.7.6 | 变化 |
|---|---|---|---|
| 帧率（3 s 窗口） | 4 fps | **峰值 20 fps / 12 s 平均 16 fps** | **×4~5** |
| 12 s 收帧数 | — | 193 帧 | — |
| 12 s 收流量 | — | 1296 kB（≈108 kB/s） | — |
| 首帧 | 1077 ms | 1123 ms | 持平 |

结论：4 fps → 16~20 fps，达到"能用"的阈值；继续往上需要换编码（ZRLE/Tight），
收益递减且会显著增加代码量与内存，本阶段不做。

### 9.7 干净版（v0.7.6_clean → v0.7.7 交付基线）

- 删除 `vnc_test_cfg.h`、`wifi_test_cred.h`、`ssh_test_cfg.h` 及全部编译期测试目标；开机**不自动连接**。
- v0.7.7 起 `net_app.c` 不再包含测试 Wi-Fi 自动连接，`ui_settings.c` 的 SSH 参数只从 `tal_kv` 读取。
- 验证：镜像二进制内 `strings` 搜不到 `***REMOVED-WIFI-SSID***` / `***REMOVED-WIFI-PASSWORD***` / `***REMOVED-HOST***` / `13422` / `13491` / `t5vnc`；
  `luyicheng` 仅剩构建路径片段（SDK `__FILE__`），无独立用户名串。
- 全量扫描结论（IPv4 / URL / 邮箱 / password 邻近串）见 `FINAL_FORM.md` §7.4：全部为 SDK 预置或界面文案。
- VNC 目标只来自用户在 `CFG` 页填写并存 `tal_kv` 的值。
- 公网映射登记见 `PORTS.md`（只允许 VNC auth，禁止 None）。
- 镜像：`firmware/p5_vnc_v0.7.8_clean.bin`（2,638,272 B，MD5 `9abfe9d1645f3c524e108d5222cb65ad`），
  启动日志 `App version: 0.7.8`、`P3 UI start ok`（设备时间 3 s）、`no saved wifi credential`。

### 9.8 v0.7.8：体验与隐私收尾

- 开机自测由 `T5_BOOT_SELFTEST_ENABLE`（CMake 定义，交付为 0）控制；关闭后无 `SELFTEST` 日志、
  无 5 s 切页、无 30 s `MEM` 打点，开机耗时与 v0.7.7 一致（3 s 出 UI）。
- 口令不再进串口：SDK `cif_cntrl.c` 两处、`wifi_v2.c` 两条 `WIFI_LOGV` 全部改为 `password=****`
  / `password=(empty)`；`strings` 复查明文格式 `password= %s` 由 1 → 0。
- `ui_vnc.c` 的 `VNC perf` 仅在有新流量/新帧时打印，空闲不刷屏。
- SDK 补丁属本工程安全补丁，升级 SDK 后须重打（patch 在 `patches/`，检查项见 `FINAL_FORM.md` §7.6）。


### 9.9 v0.7.9：中文界面（16px 2bpp 点阵字体）

- 字体：`lv_font_cjk_16`，16px / 2bpp / 无压缩；GB2312 一级 3,790 字 + ASCII 0x20-0x7E，共 3,885 字形，
  常量数组约 263 KB，常驻 Flash（零 RAM）。生成：`lv_font_conv@1.5.3` + Noto Sans CJK SC（TTC face 2）。
- 接入：7 个 `ui_*.c` 的 51 处字体引用全部替换（含两处原 24px 标题）；`aux_source_directory` 自动编译，
  无需改 CMake 文件列表。
- 文案：6 个标签「首页 / 媒体 / 文件 / 终端 / 远程 / 配置」；按钮与提示全部中文；技术词
  SSH / VNC / RDP / Wi-Fi / IP / SSID / MAC / HOST 保留英文；错误提示经 `ui_text_err()` 翻成人话。
- 截断：固定宽度标签统一 `LV_LABEL_LONG_DOT`；`ui_text_fit()` 按字形宽度累加、只在完整 UTF-8 字符后断，
  补 `…`。布局微调（信息条 16/18→20、画布 +2px、配置输入框 30→32、行标签 50→76、文件行 30→34），未降字号。
- 自检：开机遍历对象树逐字查字形 → `FONT CHECK: labels=128 chars=619 missing=0`；
  25 字中文串截断 → `FONT FIT: w=208<=210 … utf8-safe`。
- 体积：ap 1,310,720 → 1,581,056 B（+270,336），余 2.04 MB；OTA 1,472.9K/2,940K，余 1.43 MB。
- 开机：`00:00:00` → `P3 UI start ok` `00:00:03`，与 v0.7.8 同秒。
- 镜像：`firmware/p5_vnc_v0.7.9_clean.bin`（2,929,376 B，MD5 `6e514d6dbd7bb44c7e0daf2753d90a40`，`Flash OK 56.1s`）。

### 9.10 v0.8.0：长时间可用性（浸泡 / 断线自愈 / 息屏）

本阶段目标是"随身设备"的可用性，不改 UI 视觉与远程协议，只做运行期行为。
版本 `0.8.0`；交付固件 `T5_SOAK_ENABLE=0`，浸泡固件 `T5_SOAK_ENABLE=1`（测完重烧干净版）。

#### 9.10.1 VNC 断线自愈（`vnc_client.c` / `vnc_client.h`）

现状：会话中断后线程 `goto __exit`，socket 关闭，状态停在 `ERROR` 或退回 `IDLE`，需人重新点连接。

改动：

| 项 | 设计 |
|---|---|
| 新状态 | `VNC_ST_RETRYING`（枚举插在 `READY` 与 `ERROR` 之间），`state_text()` 返回 `"RETRY"` |
| 触发条件 | **本次会话曾到达 READY** 且非用户主动 `vnc_client_close()`；初始建连失败不重试 |
| 重试次数 | 3 次，退避 1s / 2s / 4s；退避睡眠按 100 ms 分片检查 `s_abort`，可被用户关闭立即打断 |
| 重试范围 | 从 TCP 建连重做整套（版本→认证→ServerInit），socket 每次重建，帧缓冲复用 |
| 耗尽 | **状态回 `VNC_ST_IDLE`（就绪态）**，另存 `vnc_client_notice()`="重试3次仍失败：<原因>"；线程退出、socket 已关；连接按钮直接可再次手动连接（硬上限 3 次，绝不无限重连） |
| 计数/观测 | 新增 `vnc_client_retry_count()`、`vnc_client_recover_ms()`（断→READY 的实测耗时）、`vnc_client_downtime_ms()`、`vnc_client_stack_watermark()`（线程内 `uxTaskGetStackHighWaterMark(NULL)`） |
| 用户关闭 | `vnc_client_close()` 置 `s_user_closed=true`、`s_abort=true`、`streaming=false`，状态回 `IDLE`，不重试 |

线程结构改为 `for (attempt = 0; attempt < 4; attempt++)` 外层循环：`attempt>0` 时先置 `RETRYING`
并打印 `VNC RETRY n/3 in Xms`；成功到达 READY 且 `attempt>0` 时打印
`VNC SELFHEAL ok attempt=n recover=NNNms`。日志同时记录 `VNC thread exit` 的断开原因。

`ui_vnc.c`：信息条识别 `RETRYING` → 琥珀色，文案"连接断开，重试中 n/3 …"；耗尽显示
"重试3次仍失败：<ui_text_err()>";`ui_text.c` 的 `ui_text_vnc_state()` 增加 `"RETRY"→"重试中"`。

约束：所有阻塞读已有超时（500 ms / 12 s / 15 s），退避可打断，`close()` 最多等 3 s，
**不允许出现"卡在连接中"或必须重启的状态**。

#### 9.10.2 Wi-Fi 断线自愈（`net_app.c` / `net_app.h`）

- `net_app_wifi_connect()` 把 ssid/pass 存入 RAM（`s_ssid` / `s_pass[65]`），供自动重连使用。
- `WFE_DISCONNECTED` / `WFE_CONNECT_FAILED` → `NET_APP_FAIL`，`disconnect_count++`。
- 新增 `net_app_tick(void)`（由 `ui_app` 的 1 s 定时器调用）：
  - 仅当状态为 FAIL、RAM 中有凭据、且非用户主动断开时触发；
  - 退避 2 / 4 / 8 / 16 / 32 / 60 / 60… 秒，每次尝试 `reconnect_count++` 并打印
    `wifi retry n in Xs`；
  - 成功（事件 `WFE_CONNECTED`）后清零退避，打印 `wifi recovered after NNNms attempts=n`。
- 新增只读接口 `net_app_reconnect_count()` / `net_app_disconnect_count()` / `net_app_last_recover_ms()`。
- 模拟掉线只放在浸泡固件里（`soak_app.c` 直接调 `tal_wifi_station_disconnect()`），
  **交付固件不增加"强制断网"接口**。

#### 9.10.3 息屏与电源（`ui_power.c` / `ui_power.h`）

- `ui_power_init()`：读取 KV `idle_min`（默认 5，取值 0/1/3/5/10/30，0=关），建 1 s `lv_timer`。
- 状态机 `AWAKE → DIM(亮度 15%) → OFF(亮度 0%)`，各阶段间隔 N 分钟；
  触摸/按键 → 立即回 `AWAKE`（亮度 100）并重置计时。
- 活动信号：
  - 屏幕 `LV_EVENT_PRESSED`（已有 `scr_pressed_cb`）→ `ui_power_activity()`
  - 软键盘 `ui_kbd_action()` 入口 → `ui_power_activity()`
  - 物理键：`ui_power_init()` 对 `BUTTON_NAME`（"button1"）做 `tdl_button_create` +
    `TDL_BUTTON_PRESS_SINGLE_CLICK` 回调；回调只置 `s_wake_req`，由 1 s 定时器执行点亮，
    避免在按键线程写 SPI。
  - 备份：定时器内轮询所有 `lv_indev` 的按下状态，防止漏掉短按。
- 抑制条件（可配）：KV `pwr_exempt`（默认 1=开）。开启时，`audio_app_state()==AUDIO_APP_RECORDING`
  或 `vnc_client_state()` 属于 CONNECTING / HANDSHAKE / READY / RETRYING **不许息屏**，并每 tick
  重置空闲计时；关闭时不做任何豁免，倒计时照常推进（用户明确要看进度时可关）。
- 亮度调用 `disp_set_backlight(NULL, v)`（LVGL 线程内，安全）；不进入芯片深睡，只控背光。
- 日志：`PWR dim idle=Ns`、`PWR off`、`PWR wake src=touch|key latency=Nms`；
  每 10 分钟 `PWR state=AWAKE|DIM|OFF bright=N idle_s=N`。
- 配置入口：CFG 页底部一排两个按钮——"息屏:5分"（`(6, 388)`，140×22，循环 关/1/3/5/10/30 分）
  与"免息屏:开"（`(152, 388)`，150×22，切换 `pwr_exempt`）；点击即写 KV 并立即套用。
- 电流：本板无电池、无电量计，开发机也没有 USB 电流表 → **不提供 mA 数字**，
  报告里写清"做不到"，只给状态/亮度日志与阶段时间戳。

#### 9.10.4 浸泡工具（`soak_app.c` / `soak_app.h`，交付不含）

- 编译开关 `T5_SOAK_ENABLE`（`CMakeLists.txt` 默认 0）；浸泡镜像用
  `target_compile_definitions(... T5_SOAK_ENABLE=1)` 构建。
- `soak_cfg.h`（本地、不入库、测后删除）：测试 Wi-Fi SSID/口令、VNC 目标 `***REMOVED-HOST***:13491`、
  口令 `t5vnc`。测完删除后 `strings` 复查这 4 个串必须为 0。
- `soak_app_start()` 建 6 KB PSRAM 栈线程，循环：
  1. 每 300 s：`vnc_client_open` → 等 READY ≤20 s → 保持 30 s → `vnc_client_close`；
     记录 connect/ready 耗时、frames、rx、成功/失败。
  2. 每 1800 s：请求切页（0→1→…→5→0），只置 `s_page_req`，由 UI 线程消费后
     `ui_app_switch_page()`；不在网络/浸泡线程直接操作 LVGL。
  3. 每 300 s 采样：`xPortGetFreeHeapSize()`、`xPortGetMinimumEverFreeHeapSize()`、
     `tal_psram_get_free_heap_size()`、最大空闲块、三个任务栈水位、Wi-Fi 断/重连计数、
     VNC 成功/失败/帧数；打 `SOAK t=... ...` 单行。
  4. 每 3600 s 打**固定格式**的每小时行，脚本按 key=value 解析：
     `SOAK h=<小时> heap=<字节> largest=<字节> min_stack=<word> wifi_reconn=<次数>`
     （同一行追加 `psram= / heap_min= / vnc_ok= / vnc_fail= / stack_vnc= / stack_lvgl=` 便于交叉核对）。
  5. 第 3 小时与第 6 小时各触发一次 `tal_wifi_station_disconnect()`，验证 Wi-Fi 自愈。
- 最大空闲块：`pvPortMalloc` 二分（12 轮，命中即 `vPortFree`），16 KB 粒度；
  已确认 `tkl_system_get_free_heap_size()==xPortGetFreeHeapSize()`，同一 heap_4 池。
- 栈水位：`uxTaskGetStackHighWaterMark(NULL)`（浸泡线程）、VNC 线程内自测、
  LVGL 线程在 UI 定时器内自测；单位 word，日志给最小值。
- `tools/soak_report.py`：解析 `SOAK` 行 → `logs/soak_xxx.csv` + 每小时 Markdown 表 +
  堆线性回归斜率；斜率 < -50 B/h 判"趋势性下跌"并列出相邻小时最大跌幅。

#### 9.10.5 验证计划（真机，逐项留日志）

| 编号 | 场景 | 期望 | 记录 |
|---|---|---|---|
| A1 | 浸泡 ≥8 h（每 5 min 一次会话、每 30 min 切 6 页） | 堆无趋势性下跌、栈无溢出告警、Wi-Fi 自愈 | 每小时数值表 |
| B1 | 服务端 `kill` 后 1 s 内重启 | 第 1 次重试恢复 | 断→READY ms |
| B2 | 杀 `frpc`（TCP 复位）后恢复 | 重试 1~2 次恢复 | 同上 |
| B3 | `tal_wifi_station_disconnect()` 模拟掉线 | net_app 退避重连回 ONLINE | 断→ONLINE ms |
| B4 | 服务端持续不可达 >7 s | 3 次后 ERROR + 人话提示，UI 不卡 | 重连仍可用 |
| C1 | `idle_min=1`，无操作 | 60 s 变暗、120 s 全灭 | 日志时间戳 |
| C2 | 变暗/全灭后触摸 | 立即回 100 | 唤醒延迟 ms |
| C3 | 录音中 / VNC READY 中静置 2N | 不息屏 | 状态日志 |
| C4 | 物理键唤醒 | ≤1 s 回 100 | 延迟 ms |

8 小时无法在一次会话内同步等待：先完成实现、烧录、起测，日志落 `logs/soak_*.log`；
当轮报告给出**已跑时段**的每小时表并明确标注剩余时长，附一次性解析命令。

#### 9.10.6 交付物

- 回滚镜像：烧录前把 v0.7.9 复制到 `backup/`（不动原 `firmware/p5_vnc_v0.7.9_clean.bin`）。
- 交付镜像：`firmware/p5_vnc_v0.8.0_clean.bin` + MD5 + `logs/p5_v080_boot.log`。
- 测试镜像：`firmware/p5_vnc_v0.8.0_soak.bin`（含测试凭据，**不交付**，测后删除）。
- 文档：本 spec §9.10、`tasks.md` V12、`FINAL_FORM.md` 新增 §9（数值表与实测耗时）、
  `README.md` 已知限制补充"无电流计量"。
- 日志：`logs/soak_*.log`、`logs/selfheal_*.log`、`logs/power_*.log`。
