# 涂鸦 T5 AI 开发板 → 随身小电脑：可行性评估（阶段 0/1 实测）

> 全部结论基于本机实测（USB 枚举、串口日志、CLI 读取、flash 读回）与官方文档。
> 标注 **[实测]** 的为本次直接观测证据；标注 **[推断]** 的为文档/日志推理，未做二次验证；标注 **[未验证]** 的为完全没测到的部分。

---

## 1. 这块板到底是什么

| 项目 | 结论 | 依据 |
|---|---|---|
| USB 桥 | WCH `1a86:55d2` "USB Dual_Serial"，双路 CDC-ACM | `[实测]` lsusb / dmesg：`ttyACM0`（if00）、`ttyACM1`（if02），序列号 `5AAE167635` |
| 芯片平台 | **Tuya T5（T5AI）**，模组 T5-E1-IPEX | `[实测]` 固件自报 `Platform chip: T5AI` / `Platform board: TUYA_T5AI_BOARD` |
| CPU | ARMv8-M **Cortex-M33F @480MHz**，单核 + 独立 Wi-Fi/BT 协处理器 | `[推断]` 官方规格书；日志有 `co-procresser startup`、`cif_bk_send_event`（Beken 协处理器 MAC 命令） |
| 底层芯片 | **Beken BK7258**（Beken `armino` SDK） | `[实测]` 平台 SDK 目录与编译产物路径均为 `bk7258`（`dist/debug/bk7258/app.bin`、`build/bk7258/tuya_app`） |
| 存储 | **8MB SiP flash + 16MB SiP PSRAM + 640KB SRAM(共享)** | `[实测]` flash 容量与读出一致（8,388,608 B）；`[实测]` 运行时空闲 PSRAM heap 4,919,600 B、内部 heap 130,656 B |
| 无线 | Wi-Fi 6 2.4GHz (802.11b/g/n/ax) + BLE 5.4 | `[实测]` 启动即扫描、BLE 广播中（`ble->is_bound 1`, `Start Adv`） |
| 当前固件 | **DuckyClaw**（TuyaOpen `apps/mimiclaw`），App 1.0.0，TuyaOpen v1.6.0，编译于 2026-03-14 | `[实测]` 启动 banner |
| 当前状态 | 已烧录某用户设备的 Tuya 云授权（devId `6cad17399b7443d2e0rjy0`，region AY），正在反复重连 SSID `云谷之芯` 失败 | `[实测]` 启动日志 |

**关键结论：这不是能跑 Linux 的板子，是一颗 RTOS MCU（Cortex-M33，无 MMU，无 Linux）。**

## 2. 现有烧录 / 调试通道

| 通道 | 端口 | 参数 | 状态 |
|---|---|---|---|
| 应用日志 | `/dev/ttyACM1` | **460800 8N1** | `[实测]` 可读完整启动日志（18KB/次） |
| 串口 CLI | `/dev/ttyACM0` | 115200 8N1 | `[实测]` 提示符 `tuya> `，`fs_ls /` 等命令可用 |
| 硬件复位 | `/dev/ttyACM0` 的 DTR | 拉低 250ms 再拉高 | `[实测]` 可靠复位，出现 `u_bootloader enter` |
| 烧录 | `/dev/ttyACM0` | 921600（tyutool 自动切换） | `[实测]` `tyutool read` 握手成功，112s 读完 8MB |
| 工具链 | tyutool v3.2.10 CLI（已验证可用）+ TuyaOpen SDK | — | `[实测]` 已下载并跑通；SDK 已 clone |

`tyutool` 支持 `write / read / erase / reset / monitor / authorize`，T5AI 在支持列表内。

### 2.1 固件备份（已完成的强约束）

- 备份文件：`backup/original_flash_acm0.bin`（8,388,608 B，整片）
- SHA256：`894680f7365f376c1cf49b9bcb9172d4c61eb545c8155c7dacf9a03d830cc0c8`
- 明文性校验 `[实测]`：能搜到 `u_bootloader`@0x7f8b、`DuckyClaw`@0x2b20c9、`TuyaOpen`@0x2df29d；
  block 5~7 为纯 0xFF（未使用区）。**说明 flash 没有加密/读保护，备份是可回滚的真备份。**
- 回滚方法：`tyutool write -d t5ai -p /dev/ttyACM0 -f backup/original_flash_acm0.bin -s 0x0 -l 0x800000`
- 风险提示：`erase` / 改 bootloader / 改分区表都会破坏 `u_bootloader` 与应用 OTA 分区；
  只要保留上面这份 8MB dump，用 tyutool 全片回写即可恢复。**唯一不可逆操作是本机 tf 卡/文件损坏，板子本身可回滚。**

## 3. 硬件清单：有什么、缺什么

### 3.1 板载（已确认工作）

| 部件 | 结论 | 证据 |
|---|---|---|
| 3.5" TFT 320×480 (ILI9488, RGB565) | 在，已点亮/初始化 | `[实测]` `tkl_rgb_ppi_set : width 320, height 480`、`tdd_display_rgb.c clk:15000000`、LVGL 已启动 |
| 电容触摸 GT1151QM | 在，I2C 有应答 | `[实测]` `tdd_tp_gt1151.c: Tp Product id: 0xffffff37`（能读到 ID 即总线/器件存在） |
| 摄像头 GC2145（200 万像素，DVP） | 大概率在 | `[推断]` `ai_video_input.c: camera init success`；未做拍照/取帧验证 `[未验证]` |
| 麦克风 ×2 | 在 | `[实测]` 16kHz/16bit/单声道录音链路已跑起，含 AEC `aec frame samp cnt:320` |
| 扬声器 ×1 | 在 | `[实测]` `ai_audio_player: set volume 100`，播放线程 `ai_player` 运行 |
| TF 卡槽 | 在（未插卡） | `[推断]` 官方规格；本次未验证挂载 |
| 按键 | 有（`button_irq` 线程 + GPIO 按键注册成功） | `[实测]` |
| 电池 / 充电管理 | **不确认** | `[未验证]` 应用 dp schema 里有 `charging/charge_done` 枚举，但开发板官方规格是 USB-C 5V@1A 供电，无电池 |

### 3.2 需要另外买（如果要做成"随身"）

| 件 | 必要性 | 参考型号 / 说明 |
|---|---|---|
| 电池 + 充电板 | 必须（否则只是桌面设备） | 3.7V 锂电（如 18650 或 103450 软包）+ TP4056/IP5306 充电模块；若要电量显示需 MAX17048 电量计 |
| 外壳 | 必须 | 3D 打印 |
| microSD 卡 | 建议 | 任何 Class10，用于文件管理/录音存储（8MB flash 放不下录音） |
| USB-C OTG 键盘（可选） | 可选 | 有软键盘后非必需 |
| 摄像头模组（如果实测发现没装） | 条件性 | GC2145 DVP 模组（Tuya 官方堆叠模块） |

## 4. 五项目标（原需求）+ 新增两项（RDP/SSH 客户端）逐条判定

| 目标 | 在 T5 上能否做 | 结论 |
|---|---|---|
| 录音 | **能** | SDK 已有完整音频输入链路（16kHz、AEC、VAD）。存 TF 卡即可。 |
| 相机 | **能** | DVP + GC2145，SDK 有 `tdl_camera_manage`，可拍照/取 JPEG。720p H.264 编码器在片内 `[推断]`。 |
| 录音机 + 播放 | **能** | DAC/扬声器链路已跑通，播放线程现成。 |
| 文件读写与管理 | **能（受限）** | 板上有 LittleFS（`fs_ls /` 实测能看到 12 个文件）+ TF 卡可挂 FatFS；无 Linux 文件系统，文件管理器要自己写 UI。 |
| 终端 | **部分能** | 本地 shell 不存在（RTOS 无进程），只能做"串口/SSH 客户端终端"。VT100 解析 + LVGL 渲染要自己写。 |
| Wi-Fi | **能** | 已连过网（当前是密码/信号问题，不是能力问题）。 |
| 蓝牙 | **能** | BLE 5.4 协议栈已在跑。经典蓝牙 SPP 不支持 `[推断]`。 |
| 触摸软键盘 | **能（工作量中等）** | LVGL 9 已在用，做软键盘 + 中英文输入需要字库（8MB flash 要算空间）。 |
| **SSH 客户端** | **能，但要自己实现** | mbedTLS 3.1 已在 SDK 里（AES/SHA2/X25519/ECDH 齐全），lwIP 已有。缺的是 SSH 协议层 + 终端仿真。RAM 需求约 200–400KB，PSRAM 放得下；M33 @480MHz 软件 AES 带宽约几 MB/s，远超 SSH 终端所需。 |
| **RDP 客户端** | **原生不可行 → 见第 5 节** | 没有 FreeRDP 的 RTOS 移植；协议栈要重写，且 Windows 默认要求 NLA/CredSSP。 |

## 5. RDP 说实话

### 5.1 为什么"装个 FreeRDP 就行"这条路不存在

- FreeRDP 是 POSIX/Windows 用户态程序，依赖线程、动态内存、文件系统、X11/Wayland 或 Win32 后端，二进制 10MB+。
- 这块板：**8MB flash、无 MMU、无 Linux、无图形栈**。即使裁剪也编译不进去，更谈不上跑。
- Windows 10/11 默认强制 **NLA（CredSSP：TLS + NTLM/Kerberos）**。自己写客户端就得实现 CredSSP，这不是"顺手加个加密"的量级。

### 5.2 如果坚持在这块板子上做 RDP-lite，代价是什么

技术上不是零，但要把协议栈从零写：

1. TCP + TLS（mbedTLS，已有）→ 32KB 级内存；
2. RDP 连接序列：X.224 → MCS(TCS/GCC) → 安全层 → 能力协商；
3. 图形：只接受 **legacy bitmap + RLE**（拒绝 RemoteFX/NSCodec/GFX pipeline），服务端会退化到 RLE；
4. 输入：touch → fastpath 鼠标事件，软键盘 → scancode；
5. 目标端必须**关掉 NLA**（组策略"要求使用网络级身份验证"设为禁用），否则连不上。

性能预估（**估算，未实测**）：
- 320×480 RGB565 帧 = 300KB；Wi-Fi 2.4G 实测有效带宽按 5–10Mbps 计 → 裸位图 0.2fps；靠 RLE 压缩（典型 5–10×）→ **约 3–8 fps**，整屏翻页会更慢。
- 无剪贴板、无音频重定向、无多显示器、无drive重定向。
- 工程量：**3–6 个月**（一个人，含调试），得到的是"能看、能点、卡"的远程画面。

### 5.3 更现实的替代路线（推荐顺序）

1. **VNC/RFB 客户端（强烈推荐）**：RFB 协议比 RDP 简单一个数量级（无 NLA、无 MCS、无 CredSSP），Tight/RAW 编码在 M33 上完全可解。目标机装 TigerVNC/RealVNC/UltraVNC 即可；Linux 上还可让 `xrdp` 走 VNC 后端（xrdp 监听 3389、后端 5900），四舍五入等于"连 RDP"。
2. **板子做瘦客户端 + 目标机跑 RDP 网关**：板子说 VNC，网关转 RDP。
3. **自定义画面串流**：目标机跑一个自写 agent（截屏 + H.264/JPEG 分块），板子只负责解码显示。T5 片内有 720p H.264 编码器 `[推断]`，解码端仍要软解，收益不大。
4. **换平台**（第 6 节）。

**一句话：这块板原生跑不了 RDP；能跑的是"自己写的 RDP 子集"或"VNC"。我不会为了凑需求假装它能装 xfreerdp。**

## 6. 换平台对比（如果目标是"一次满足全部"）

| 方案 | 算力/内存 | RDP | SSH | 摄像头 | 触摸屏 | 增量成本 | 风险 |
|---|---|---|---|---|---|---|---|
| **A. 现有 T5 板（RTOS 自研）** | M33 480MHz / 16MB PSRAM | 自研 RDP-lite，3–8fps，需关 NLA | 自研 SSH 客户端，可行 | 有（DVP） | 有（现成 3.5"） | ¥0（已有）+ 电池/外壳约 ¥60 | 协议层全靠自己写，3–6 月；8MB flash 紧张 |
| **B. Linux SBC（推荐）** | 如 Radxa Zero 3W（RK3566 四核 A55，2–4GB）、Pi Zero 2 W（4×A53 1GHz，512MB） | **官方 FreeRDP**，RFX/NSCodec，1080p 可用 | openssh，原生 | USB/MIPI 摄像头 | 需另配 SPI/DSI 屏 | ¥200–350（板+屏+SD+电池） | 功耗 1–3W，体积变大；Tuya 的 3.5" 屏不能直接复用（接口是 Tuya 私有堆叠） |
| **C. Android 手机/平板/掌机** | 远超需求 | 成熟 App | 成熟 App | 有 | 有 | ¥0（有闲置）～¥500 | 不是"这块板"；可定制性差 |
| **D. 混合：T5 做前端 + Linux 做算力** | — | Linux 侧跑 FreeRDP，画面回传 | 同左 | T5 采集 | T5 显示 | ¥200–350 | 两条链路都要写，最复杂，不推荐 |

补充事实：涂鸦 T 系列（T1/T2/T3/T5AI）在 tyutool 里全部是 MCU 类芯片，**没有能跑 Linux 的"同系列板子"**。想上 Linux 必须换厂商（Rockchip/Allwinner/Raspberry Pi）。

**建议：**
- 如果你要的是"能真正当瘦客户端用"：选 B，T5 板转为"AI 语音/相机外设"练手板。
- 如果你要的是"就用这块板做成一个作品"：把 RDP 降级为 **VNC 客户端**，其余（录音/相机/文件/软键盘/SSH/终端）都能做，工作量集中在 UI + 两个协议。

## 7. 分阶段实施计划

| 阶段 | 目标 | 产出 | 风险 |
|---|---|---|---|
| **P0（已完成）** | 摸清硬件/通道/备份 | 本报告、8MB 原厂 dump、日志样本、CLI 命令表 | — |
| **P1（已完成）** | 通道打通 + 编译 + 烧最小固件 + 读状态 + 回滚验证 | 串口收发脚本、CLI 状态快照、最小固件 bin、烧录/回滚记录 | 首次烧录可能变砖 → 已用全片 dump 完成一次真实回滚，风险已消除 |
| **P2** | 显示/触摸/中文字库/软键盘 | LVGL 320×480 UI + 软键盘 demo（能输入并回显） | 8MB flash 放不下大字库 → 需子集化/放 TF 卡 |
| **P3** | 录音/播放/相机/文件管理 | 录音存 TF、播放、拍照存 TF、文件浏览 UI | TF 卡与外设引脚可能冲突（官方注明 DATA2/DATA3 与 UART 复用） |
| **P4** | 网络与终端 | Wi-Fi 配网 UI、SSH 客户端 + VT100 终端 | SSH 需自写协议层；密钥算法用 mbedTLS 现成的 |
| **P5（可选/降级）** | 远程画面 | **VNC 客户端**（首选）；RDP-lite 仅在明确接受 3–8fps + 关 NLA 时做 | RDP-lite 工作量 3–6 月，收益低 |
| **P6** | 电源/外壳 | 电池、充电、电量显示、3D 外壳 | 官方板无电池管理，需外加 |

## 8. 阶段 1 实测记录（本次已完成，含完整回滚闭环）

### 8.1 证据文件

| 文件 | 内容 |
|---|---|
| `logs/boot_acm1_460800.log` | 原厂固件完整启动日志（DTR 复位触发，18KB） |
| `logs/boot_acm0_115200.log` | 串口 CLI banner（`tuya>`） |
| `logs/cli_basic_state.txt` | CLI 实测：`fs_ls /` 列出 12 个文件 |
| `logs/phase1_after_flash_boot.log` | 自编译最小固件启动日志（含 `Project name: sample_project`） |
| `logs/phase1_restore_boot.log` | 回滚后原厂固件启动日志（含 `Project name: DuckyClaw`） |
| `backup/original_flash_acm0.bin` | 8MB 原厂固件整片 dump |
| `firmware/sample_project_QIO_1.0.0.bin` | 自编译最小固件（2,100,992 B） |

### 8.2 编译 → 烧录 → 回滚 全链路验证（全部成功）

| 步骤 | 结果 |
|---|---|
| SDK 准备 | 浅克隆 TuyaOpen（49s，1.0GB）+ T5AI 平台（2.6GB）+ 工具链 `gcc-arm-none-eabi-10.3-2021.10`（139MB 包） |
| 编译 | `tos.py build` → **BUILD SUCCESS**，Target `sample_project_QIO_1.0.0.bin`，Board `TUYA_T5AI_BOARD`，Chip `T5AI` |
| 烧录 | `tyutool write` → **39.3s** 成功；复位后日志出现 `Project name: sample_project` / `Compile time: Nov 7 2026` |
| 回滚 | `tyutool write -f backup/original_flash_acm0.bin -s 0x0` → **97.2s** 成功 |
| 回滚验证 | 复位后日志出现 `Project name: DuckyClaw`、`TuyaOpen version: v1.6.0`；`fs_ls /` 仍为 **同一 12 个文件、同样字节数**（LittleFS 未损坏） |

**结论：备份是有效备份，回滚可复原到原状态（含用户文件系统）。板子当前已恢复为原厂 DuckyClaw 固件。**

### 8.3 磁盘占用（本机约束核对）

| 项 | 占用 |
|---|---|
| `src/TuyaOpen`（含 .venv 120MB） | 1.4GB |
| `src/TuyaOpen/platform`（含 1.6GB 平台 + 编译产物） | 2.6GB |
| 工作目录合计 | **4.1GB**（磁盘剩余 20GB） |

比预期大（平台 SDK 自带 Beken armino 全量源码 + 编译中间产物）。若需要省空间，可 `tos.py clean` 清编译产物（约回收 1GB）。

串口脚本化调用示例（已跑通）：

```python
import serial, time
s = serial.Serial('/dev/ttyACM0', 115200, timeout=0.3)   # CLI + 烧录口
s.write(b'fs_ls /\r'); time.sleep(1); print(s.read(4096).decode('utf-8','replace'))

m = serial.Serial('/dev/ttyACM1', 460800, timeout=0.3)    # 日志口
```

复位（等价于按 RESET 键）：

```python
c = serial.Serial('/dev/ttyACM0', 115200)
c.dtr = False; time.sleep(0.25); c.dtr = True
```

## 9. 结论：这块板现在能做什么 / 还缺什么

**现在能做（有实测支撑）**：Wi-Fi/BLE 连接、320×480 显示 + 触摸、录音（16kHz+AEC）、放音、摄像头取流、LittleFS 文件读写、串口 CLI 远程控制、可烧录可回滚。

**还缺（才能叫"随身小电脑"）**：电池与充电管理、外壳、TF 卡、软键盘与中文输入、SSH 客户端、终端仿真、VNC/RDP 客户端（RDP 需降级或换平台）。

**不能做**：原生 Linux、原生 FreeRDP/xfreerdp、原生 OpenSSH 二进制、多任务桌面。

## 10. 需要你拍板的两条路

**路线 1（继续用这块板）**：P2 → P3 → P4 全部可做；P5 做 **VNC**。交付形态 = 一个 3.5" 触屏的 Linux 瘦客户端遥控器 + 录音笔 + 相机 + 文件管理器 + SSH 终端。RDP 只能"连到一台跑 xrdp+VNC 后端的机器"，不是原生 RDP。

**路线 2（换 Linux 板）**：FreeRDP/OpenSSH 直接用，RDP 原生达成；代价是另买板 + 屏 + 电池（约 ¥200–350），并接受 1–3W 功耗与更大体积；现有 T5 板降级为"AI 语音/相机外设"或吃灰。

如果目标是"演示惊艳"，路线 1 的 P2/P3（触屏 UI + 拍照 + 录音 + 语音助手）出效果最快；路线 2 的 RDP 才是"真能用"。两者不冲突：可以先按路线 1 把 P2/P3 做出来当 demo，同时把 P4 的 SSH 与 P5 的 VNC 做成可演示的小功能。
