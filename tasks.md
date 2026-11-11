# P2 任务清单（LVGL 主界面 + 软键盘）

状态图例：`[ ]` 待办，`[~]` 进行中，`[x]` 完成

## T1 建应用骨架
- [x] 新建 `src/TuyaOpen/apps/t5_terminal/`
- [x] `app_default.config`：T5AI / LCD_35565 / LIBLVGL / LVGL_TP / PROJECT_VERSION=0.1.0
- [x] `CMakeLists.txt`：`aux_source_directory(${APP_PATH}/src APP_SRCS)` + `add_library(${EXAMPLE_LIB})`
- [x] `src/tuya_main.c`：日志、`board_register_hardware()`、`lv_vendor_init(DISPLAY_NAME)`、`lv_vendor_start(5, 8*1024)`
- 验证：`tos.py build` → BUILD SUCCESS（首次 638 targets，二三次增量）

## T2 主界面
- [x] `ui_app.c`：状态栏、4 标签栏、页面容器、`ui_app_switch_page(int)`
- [x] HOME 页：textarea + EDIT 按钮 + 按键计数标签
- [x] TERM / FILES / SETTINGS 占位页（ASCII 文本）
- 验证：启动日志 `P2 UI built: 320x480, 4 pages`

## T3 软键盘
- [x] `ui_kbd.c`：5 行 × 3 布局（lower/upper/symbol）按键矩阵
- [x] 行为：字符插入、SHIFT 单次、123/ABC 切换、DEL、SPACE、ENTER、HIDE
- [x] textarea `LV_EVENT_FOCUSED` 自动弹键盘；EDIT 按钮调 `ui_kbd_show()`
- 验证：日志 `P2 INPUT = [aB1<SP><LF>]` / `P2 INPUT CPS OK`

## T4 自测与打点
- [x] `ui_selftest()`：切页断言 + 键盘序列断言 + PASS/FAIL 日志
- [x] 打印 free heap / PSRAM / 全屏刷新 FPS
- [x] 按键回调 debug 打印触摸坐标（`TOUCH press x y`）
- 验证：日志 `P2 SELFTEST PASS`

## T5 构建、烧录、验证、留档
- [x] `firmware/pre_p2_original_dump.bin` ← 复制 `backup/original_flash_acm0.bin`
- [x] 构建 → `firmware/p2_ui_v0.1.0.bin`（2,412,256 B）
- [x] `tyutool write` 烧录 46.6s，DTR 复位
- [x] 抓 `logs/p2_boot.log`：`P2 SELFTEST PASS`、触摸 ID、heap、FPS
- [x] 记录 bin 大小 / 8MB 分区余量 / PSRAM 余量
- 验证：banner `Project name: t5_terminal` + `P2 SELFTEST PASS`（均满足）

## T6 README
- [x] 新建 `t5-board/README.md`（阶段状态、构建/烧录/回滚、flash 预算、PSRAM 使用、硬件待办）
- 验证：数字与实测日志一致（2.3 MiB 镜像、AP 1092 KB、PSRAM 空闲 7.97 MB）

## T7 阶段报告
- [x] 向用户报告 P2 实测数据与未完成项（真实手指点按需在场确认）

---

# P5 任务清单（VNC / RFB 客户端）

状态图例：`[ ]` 待办，`[~]` 进行中，`[x]` 完成

## V1 协议与网络层
- [x] `vnc_client.c`：RFB 3.3 / 3.7 / 3.8 版本协商
- [x] 安全类型：None(1) / VNC auth(2)，`count==0` 时读原因串
- [x] VNC auth：口令每字节比特反转 + DES-ECB 加密 16 字节挑战
- [x] ClientInit / ServerInit（读像素格式 + 桌面名，超长名读掉防错位）
- [x] SetPixelFormat 请求 32bpp RGB888；SetEncodings 请求 raw/copyrect/DesktopSize
- [x] FramebufferUpdate：raw(0) / copyrect(1) / DesktopSize(-223)，16/32bpp 双解码
- [x] PointerEvent(5) / KeyEvent(4)，坐标按源→目标反向映射
- [x] 单网络线程 + PSRAM 帧缓冲 + 序号交接（`vnc_client_take_frame` 不阻塞 UI）
- 踩坑记录：SetPixelFormat 必须是 **20 字节**（1 类型 + 3 填充 + 16 像素格式），
  写成 19 字节会让服务端把随后的 `SetEncodings` 首字节当填充吃掉，此后字节流全错位，
  表现为握手成功但永远收不到帧（服务器日志会把 SetEncodings 记成第二次 SetPixelFormat）。

## V2 DES 实现（不依赖 SDK 的 MBEDTLS_DES_C）
- [x] `des_ecb.c/.h`：标准 DES-ECB 加密，约 200 行（含 8 个 S 盒）
- [x] `tools/des_kat_test.py`：与 pycryptodome 对拍 480 组（随机密钥 / VNC 位反转口令 / 弱密钥）
- [x] FIPS 已知向量 `13 34 57 79 9B BC DF F1` + `01 23 45 67 89 AB CD EF` → `85 E8 13 54 0F 0A B4 05`
- 说明：Kconfig 里 `ENABLE_MBEDTLS_DES_C` 被 `ENABLE_CUSTOM_CONFIG` 隐藏；开启 CUSTOM_CONFIG
  会连带关掉 mbedTLS 的 MFL/VARIABLE_BUFFER 等默认项并触发 `-Werror`，故改为自带实现。

## V3 UI 页面
- [x] `ui_vnc.c`：信息条（状态/分辨率/fps/速率 + CFG/CONN 按钮）
- [x] 画布 320×352 RGB565，最近邻整数缩放 + 黑边居中
- [x] 底部 9 个特殊键：^C ^D ESC TAB ← ↑ ↓ → KBD
- [x] 触摸画布 → PointerEvent；软键盘 → X11 keysym KeyEvent（Enter/DEL/TAB/ESC/可打印）
- [x] HOST / PASSWORD 覆盖层，存 `tal_kv`（`vnc_host` / `vnc_pass`）

## V4 测试服务器与链路
- [x] `tools/vnc_test_server.py`：RFB 3.3/3.7/3.8，Pillow 渲染，脏矩形增量，None + VNC auth
- [x] 板子只能出公网，而同一 Wi-Fi 下与开发机被 **AP 隔离**（互 ping 不通、18s 超时）
- [x] 改用 frp 隧道：独立实例 `tools/t5-frpc-vnc.toml`（5900→13490 / 5901→13491），
      不占用系统 `/etc/frp/frpc.toml`（该文件被其它流程回滚过）

## V5 真机验证与留档
- [x] `firmware/p5_vnc_v0.7.0.bin`（首次构建，含 DES 链接修复）
- [x] v0.7.1 修 SetPixelFormat 20 字节
- [x] v0.7.3 None 认证端到端 PASS
- [x] v0.7.4 VNC auth(DES) 端到端 PASS
- [x] 日志 `logs/p5_vnc_v073.log` / `logs/p5_vnc_v074.log`
- [x] 清理测试凭据（`vnc_test_cfg.h` / `wifi_test_cred.h` / `ssh_test_cfg.h`）后打正式包
- [ ] 真实手指点按画布/软键盘需用户在现场确认（自动化只验证到协议层）

## V6 性能优化（v0.7.6）
- [x] 定位瓶颈：不是带宽（服务器只发脏矩形），是逐像素查表 + 150 ms 帧交接等待
- [x] 1:1 身份映射快路径（整行转换，跳过 xmap/ymap 查表）
- [x] `__vnc_row_to_565`：32bpp RGB888 / 16bpp 无分支行转换
- [x] `VNC_FRAME_WAIT_MS` 150 → 60；VNC 页定时器 100 → 50 ms
- [x] 每 5 s 输出 `VNC perf: fps / kB/s / frames / rx`
- [x] 实测 4 fps → **峰值 20 fps / 平均 16 fps**（12 s 窗口，193 帧，1296 kB）
- [x] 日志 `logs/p5_perf_v076.log`

## V7 干净版
- [x] 删除 `vnc_test_cfg.h`、移除自测自动连接、去掉硬编码目标
- [x] 镜像 `strings` 验证无 `***REMOVED-HOST***` / `t5vnc` / `13491`
- [x] 烧录 `firmware/p5_vnc_v0.7.5_clean.bin`、`firmware/p5_vnc_v0.7.6_clean.bin`
- [x] 启动横幅版本号修正（0.7.0 → 0.7.6，`tuya_kconfig.h` 重新生成）
- [x] `PORTS.md`：登记临时公网映射，只保留 VNC auth，摘除 None(13490)
- [x] 拆除 13491 隧道 + 删除 VPS iptables 放行规则（见 `PORTS.md` 拆除步骤，06:51 完成）
- [ ] 真实 x11vnc / TightVNC 服务端验证（需用户配合，届时按 `PORTS.md` 临时重开）
- [x] `wifi_test_cred.h` / `ssh_test_cfg.h` 清理（v0.7.7，见 V8）

## V8 交付基线（v0.7.7，凭据清零）
- [x] 删除 `wifi_test_cred.h`、`ssh_test_cfg.h`，并断开 `net_app.c` / `ui_settings.c` 的引用
- [x] `net_app.c` 去掉开机自动连测试 Wi-Fi；`ui_settings.c` 去掉测试 SSH 默认值，只读 KV
- [x] `tos.py config set CONFIG_PROJECT_VERSION="0.7.7"` 重新生成 `tuya_kconfig.h`
- [x] 镜像 `firmware/p5_vnc_v0.7.7_clean.bin`（2,643,232 B，MD5 `a7f2d201135b6aa8303d03424755fdf8`）
- [x] 烧录验证：`App version: 0.7.7`、`no saved wifi credential`、`VNC page ... target=` 为空
- [x] strings 逐项 0 匹配：`***REMOVED-WIFI-SSID***` / `***REMOVED-WIFI-PASSWORD***` / `***REMOVED-HOST***` / `13422` / `13491` / `t5vnc`
- [x] 全量扫描（IPv4 / URL / 邮箱 / password 邻近串）并逐条判定，结论写进 `FINAL_FORM.md` §7
- [x] 日志 `logs/p5_v077_boot.log`
- [ ] 手指实测（用户本人，步骤见 `FINAL_FORM.md` 8.1）
- [ ] 真实 x11vnc / TightVNC 联测（用户本人，命令见 `PORTS.md`）

## V9 体验与隐私收尾（v0.7.8）
- [x] 开机自测用 `T5_BOOT_SELFTEST_ENABLE` 编译开关包住，交付默认 0（`CMakeLists.txt`）
- [x] 关闭后日志无 `SELFTEST`、无 5 s 切页、无 30 s `P3 MEM`；启动日志 222 → 126 行
- [x] 开机耗时不变：`App version` 00:00:00 → `P3 UI start ok` 00:00:03（与 v0.7.7 一致）
- [x] SDK 口令掩码：`cif_cntrl.c` 两处、`wifi_v2.c` 两条 `WIFI_LOGV` → `password=****` / `password=(empty)`
- [x] 复查本工程日志：VNC/SSH/Wi-Fi 均无口令原值（只打 `pass=yes/no`、`pass=(set)`）
- [x] `VNC perf` 空闲不打印
- [x] `strings` 复查：`password= %s` 1 → 0；掩码字面量在 cp 分区可查
- [x] 镜像 `firmware/p5_vnc_v0.7.8_clean.bin`（2,638,272 B，MD5 `9abfe9d1645f3c524e108d5222cb65ad`），`Flash OK 50.1s`
- [x] 日志 `logs/p5_v078_boot.log`
- [ ] 用户实连 Wi-Fi 后核对串口只剩 `password=****`（需用户操作，开发侧无固件内凭据）

## V10 SDK 补丁可复现（v0.7.8 收尾）
- [x] `patches/0001-t5-sdk-password-mask.patch`（`git diff` 生成，`git apply -R --check` 通过）
- [x] `patches/README.md` 写升级流程：升级 TuyaOpen 后必须 `git apply`，否则口令重新明文
- [x] `FINAL_FORM.md` §7.6 增加检查项：升级后 `strings` 搜 `password= %s` 必须为 0

## V11 中文字体（v0.7.9）
- [x] 分区余量与字体方案体积评估：16px 2bpp 字模 263 KB，ap 余 2.04 MB、OTA 余 1.43 MB
- [x] 生成 CJK 子集字体（GB2312 一级 3790 字 + ASCII，3,885 字形）→ `src/lv_font_cjk_16.c`
- [x] `ui_font.h` 接入，7 个 `ui_*.c` 共 51 处字体引用全部换为 `lv_font_cjk_16`
- [x] 6 个标签与全部固定文案中文化（技术词 SSH/VNC/Wi-Fi/IP/SSID/MAC 保留英文）
- [x] 底层状态/错误串由 `ui_text.c` 映射成人话（超时/认证失败/主机密钥不符/找不到主机…）
- [x] 超长文本统一 `LV_LABEL_LONG_DOT` + `ui_text_fit()` 字素边界截断，布局微调不降字号
- [x] 启动自检 `FONT CHECK` / `FONT FIT`：128 标签 619 字 missing=0，中文截断 w=208≤210
- [x] 烧录验证：`App version 0.7.9`、中文无方框、开机仍 3 s 出 UI
- [x] 镜像 `firmware/p5_vnc_v0.7.9_clean.bin`（2,929,376 B，MD5 `6e514d6dbd7bb44c7e0daf2753d90a40`，`Flash OK 56.1s`）
- [ ] 用户现场目视确认：逐页无方框/无溢出、超长 SSID 与中文文件名截断合理

## V12 长时间可用性（v0.8.0）
状态图例：`[ ]` 待办，`[~]` 进行中，`[x]` 完成

### V12.1 VNC 断线自愈
- [x] `vnc_client.h`：新增 `VNC_ST_RETRYING` 与 `vnc_client_retry_count/recover_ms/downtime_ms/stack_watermark`
- [x] `vnc_client.c`：线程外层 attempt 循环（最多 3 次重试，退避 1/2/4 s，100 ms 分片可打断）
- [x] 仅"曾 READY 且非用户 close"才重试；初始建连失败仍直接报错
- [x] 耗尽 → IDLE + "重试3次仍失败：<原因>"，线程退出、socket 关闭、可手动重连
- [x] 日志 `VNC RETRY n/3 in Xms` / `VNC SELFHEAL ok attempt=n recover=NNNms`
- [x] `ui_vnc.c` 信息条/提示支持 RETRYING（琥珀色、n/3 文案、耗尽提示）
- [x] `ui_text.c`：`"RETRY" → "重试中"`
- [x] 修复僵尸线程：会话结束显式 `tal_thread_delete` 一次（此前 wrapper 停在等 STOP，每会话泄漏一份任务栈+TCB 且 10ms 轮询耗电）

### V12.2 Wi-Fi 断线自愈
- [x] `net_app.c`：RAM 保存 ssid/pass；断线/失败计数
- [x] `net_app_tick()`：FAIL 时 2/4/8/16/32/60 s 退避重连，成功后清零并记恢复耗时
- [x] `net_app.h`：`net_app_tick()` / `reconnect_count()` / `disconnect_count()` / `last_recover_ms()`
- [x] 交付固件不提供"强制断网"接口（模拟只在浸泡固件内）

### V12.3 息屏与电源
- [x] 新增 `ui_power.c/.h`：1 s 定时器 + AWAKE/DIM(15%)/OFF(0%) 状态机
- [x] 活动源：屏幕 PRESSED、`ui_kbd_action()`、物理键 `button1` 单击、indev 轮询兜底
- [x] 抑制：录音中、VNC 非 IDLE（CONNECTING/HANDSHAKE/READY/RETRYING）不息屏
- [x] 唤醒立即回亮度 100，日志给唤醒延迟 ms
- [x] CFG 页"息屏:N分"循环按钮（KV `idle_min`，默认 5，含"关"）+ "免息屏:开/关"（KV `pwr_exempt`）
- [x] `ui_app.c`：建 1 s 定时器统一调 `net_app_tick()` / `ui_power_tick()` / `soak_app_tick()`

### V12.4 浸泡工具与解析
- [x] `soak_app.c/.h` + `CMakeLists.txt` 的 `T5_SOAK_ENABLE`（默认 0）
- [x] 每 300 s 一次 VNC 会话（开→READY→30 s→关）；每 1800 s 请求切页（UI 线程消费）
- [x] 每 300 s 采样：heap / min-ever / psram / 最大空闲块 / 三处栈水位 / 断连与重连计数 / VNC 成功失败
- [x] 每会话一条 `SOAK sessN heap a->b (+d) psram ...`（用于逐次判断泄漏）
- [x] 每小时 `SOAK h=<小时> heap= largest= min_stack= wifi_reconn=` 固定格式；第 3/6 小时主动 `tal_wifi_station_disconnect()`
- [x] `tools/soak_report.py`：CSV + 每小时 Markdown 表 + 堆斜率判定
- [ ] `soak_cfg.h` 本地凭据，测后删除并 `strings` 复查 4 个串为 0

### V12.5 真机验证与留档
- [x] 烧录前复制 v0.7.9 到 `backup/`（回滚用）
- [x] 构建浸泡镜像 `p5_vnc_v0.8.0_soak_r1.bin`，烧录，起 `vnc_test_server` + `frpc`（13491 临时放行）
- [~] 浸泡 ≥8 h（run4 起于 09:43，进行中）
- [x] B1 会话中杀服务端 1 s 后重启 → 实测 `attempt=2 recover=2133ms` / 另一次 `attempt=3 recover=4127ms`
- [x] B2 会话中杀 frpc 隧道 1 s 后重启 → 实测 `attempt=2 recover=2525ms`
- [ ] B3 Wi-Fi 掉线自愈（浸泡第 3/6 小时自动注入，待 12:43 / 15:43）
- [x] B4 服务端持续不可达 → 3 次退避后回 IDLE+提示 `重试3次仍失败：read server version failed`，UI 不卡；下一会话自动恢复
- [~] C1/C2/C3/C4 息屏实测：DIM/OFF/按键唤醒（注入）已验；真实手指触摸唤醒需用户在场
- [ ] 构建干净镜像 `p5_vnc_v0.8.0_clean.bin`，烧录验证，`strings` 无测试凭据
- [ ] `FINAL_FORM.md` §9 数值表 + `README.md` 已知限制（无电流计量）
- [~] 日志 `logs/soak_v0.8.0_run4.log`（run3 已作废：僵尸线程泄漏缺陷）

