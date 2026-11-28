# T5 随身终端（t5_terminal）

在涂鸦 **T5AI 开发板**（Beken BK7258：Cortex-M33F @480MHz，8MB flash + 16MB PSRAM，RTOS）上做的随身个人终端。
不是 Linux 板，界面用 LVGL 9 直接跑在 RTOS 上。

硬件：3.5" 320×480 RGB565（ILI9488）、GT1151QM 电容触摸、GC2145 摄像头、双麦 + 单喇叭、TF 卡槽、Wi-Fi 6 + BLE 5.4、USB-C 供电。
详细硬件判定与可行性见 [FEASIBILITY_REPORT.md](FEASIBILITY_REPORT.md)，本阶段规格见 [spec.md](spec.md)。

## 阶段状态

| 阶段 | 内容 | 状态 |
|---|---|---|
| P0/P1 | 硬件摸底、串口通道、原厂固件备份、编译烧录回滚闭环 | 完成 |
| **P2** | **LVGL 主界面 + 触摸软键盘（4 页面、数字/字母/大小写/符号输入）** | **完成（已烧录验证）** |
| P3 | 录音 16kHz + 回放、相机拍照、TF/LittleFS 文件浏览与增删改 | 部分完成：录音/回放跑通；相机与落盘受缺件限制（见下） |
| P4 | SSH 客户端 + VT100/ANSI + 软键盘输入（密码/密钥认证） | **完成（已烧录验证，v0.6.2）** |
| **P5** | **VNC/RFB 客户端（RFB 3.3/3.7/3.8，None + VNC auth，raw/copyrect，指针/键盘）** | **完成（交付基线 v0.7.9，已烧录验证）** |
| P6 | 电源/电池/外壳（硬件待办，见下） | 未开始 |

## 构建与烧录

```bash
cd src/TuyaOpen && source ./export.sh
cd apps/t5_terminal && tos.py build
# 产物：dist/t5_terminal_0.1.0/t5_terminal_QIO_0.1.0.bin

cd /home/luyicheng/Documents/Trae-CN/temp_20261107_07/t5-board
./tools/tyutool_cli --plain write -d t5ai -p /dev/ttyACM0 -f firmware/p2_ui_v0.1.0.bin
```

日志口 `/dev/ttyACM1` @ **460800 8N1**；CLI/烧录口 `/dev/ttyACM0` @115200，DTR 低 250ms 再高 = 硬件复位。

### 回滚（底线：任何阶段都必须能回到原厂）

原厂整片 dump：`backup/original_flash_acm0.bin`（8,388,608 B，
sha256 `894680f7365f376c1cf49b9bcb9172d4c61eb545c8155c7dacf9a03d830cc0c8`）。
P2 烧录前的可回滚副本：`firmware/pre_p2_original_dump.bin`（同一份镜像）。

```bash
./tools/tyutool_cli --plain write -d t5ai -p /dev/ttyACM0 -f backup/original_flash_acm0.bin -s 0x0
```

已实测：该命令 97.2s 完成，回滚后原厂 `DuckyClaw` 正常启动，LittleFS 12 个文件原样保留。

## flash 预算（8MB = 8,388,608 B）

| 分区 | 偏移 | 容量 | 当前占用 |
|---|---|---|---|
| bootloader | 0x000000 | 68 KB | — |
| tuyaboot | 0x011000 | 68 KB | — |
| cp_app（Wi-Fi/BT/音频协处理） | 0x022000 | 1088 KB | **946 KB（86.9%）** |
| ap_app（应用 + LVGL） | 0x132000 | 3808 KB（上限 3584 KB） | **1,544 KB（v0.7.9，含 263 KB 中文字体，余 ~2,040 KB）** |
| ota | 0x4EA000 | 2940 KB | 空（OTA 暂存） |
| ota_mgr / usr_config | 0x7C9000 / 0x7CB000 | 8 KB / 8 KB | — |
| tuya_data（LittleFS） | 0x7CD000 | **196 KB** | 原厂 12 个文件 |
| sys_rf / sys_net | 0x7FE000 / 0x7FF000 | 4 KB / 4 KB | — |

- P3 整包 `p3_media_v0.1.4.bin` = **2,509,024 B**（含 bootloader/tuyaboot/cp/ap）。
- 应用分区余量 ~2.65 MB。P4 的 SSH + P5 的 VNC 主要是代码，预计各占几十 KB～百 KB 级；
  **主要存储瓶颈在内部 flash**：`usr_config` 实测挂载会断言重启（见下），音频/照片只能走 TF 卡。

## P3 实测数据（v0.1.4，已烧录）

| 项 | 实测 | 说明 |
|---|---|---|
| 录音格式 | 16 kHz / 16 bit / 单声道，帧 640 B / 20 ms | 与板级配置一致 |
| 录音 2 秒 | 63,360 B，峰值 559～2,860 | 麦克风有真实信号（自测自动采集） |
| 可录上限 | 10 s / 320,000 B（PSRAM），录满自动停 | 不落盘也不会丢当前段 |
| 回放 | 2 秒音频入队 955 ms | AO 有约 1 秒缓冲，实际出声约 2 秒；听感需人工确认 |
| 存储挂载 | TF 挂载失败，耗时 2,385 ms，状态 `NONE` | 未插 TF 卡；内部 LittleFS 不可用 |
| 相机 | 3 秒内 0 帧，`gc2145 i2c write err` | 原厂固件日志同样报错，判定模组未接/不应答 |
| 全屏刷新 | 29～30 fps（326 ms / 10 帧） | P2 为 32 fps |
| 内存 | SRAM 空闲 189,424 B；PSRAM 空闲 6,665,808 B | 相机启动后 |

**内部 LittleFS 实测不可用的证据**：`usr_config` 只有 2 个 4K block，`tkl_fs_mount("/"…)`
与 `tkl_fs_mount("/data"…)` 都会在 LittleFS 读取后触发 `Assert at vPortFree_cm:1739` 并重启；
日志见 `logs/p3_boot_v0.1.0_assert.log`。因此 P3 固件**不再尝试挂内部 flash**，
无 TF 时状态栏显示 `NONE`，录音/照片只保留在 PSRAM 并在界面标注"未保存/仅内存"。

## P4 实测数据（v0.6.2，已烧录）

自测流程：开机 → 连 Wi-Fi → 切到终端页 → SSH 连接 → 执行 `stty size; echo T5MARK_OK` →
读屏校验回显与窗口尺寸 → 让远端 `exit` 校验断线检测。日志 `logs/p4_v062.log`。

| 项 | 实测 | 说明 |
|---|---|---|
| TCP 建连 | 17～42 ms | 经 frp 公网映射到本机 sshd |
| SSH 握手（版本→KEXINIT→ECDH→验签→NEWKEYS） | **457～469 ms** | 含 ECDH 与 ECDSA 验签 |
| 首个加密包 | 58～127 ms | 握手结束到收到 service accept |
| 输入回显（发送→屏幕出现结果） | **100～151 ms** | frp 链路 RTT 约 15～24 ms |
| 窗口尺寸 | **服务端 `stty size` 返回 `22 40`** | 界面固定 40×22，pty 自适应生效 |
| 断线检测 | 远端退出后 **<3 s** 进入 ERROR | 终端页可见时按 3 s 退避自动重连 |
| 内存 | SRAM 空闲 158,048 B；PSRAM 空闲 6,392,808 B | 终端页 + 会话运行时 |
| 缓冲 | VT 40×22，单通道，SSH 收发缓冲各 8 KB | 应用分区余量 ~2.5 MB |

### P4 协议支持矩阵

| 层 | 已支持 | 未支持（如实写） |
|---|---|---|
| 密钥交换 | `ecdh-sha2-nistp256` | curve25519（SDK 的 mbedTLS 未编译）、DH group14、sntrup761 |
| 主机密钥 | `ecdsa-sha2-nistp256`、`rsa-sha2-256` | ed25519、证书主机密钥 |
| 加密 | `aes128-ctr` | aes256-gcm、chacha20-poly1305、CBC 系列 |
| 完整性 | `hmac-sha2-256`（Encrypt-and-MAC，非 EtM） | hmac-sha1、umac-64、ETM 变体 |
| 认证 | `publickey`（ECDSA P-256，私钥存 `tal_kv`）、`password` | keyboard-interactive、证书、2FA、agent 转发 |
| 通道 | 单 session + pty + shell；窗口自适应（pty-req 40×22） | 端口转发、X11、SFTP 子系统、多通道 |

**安全边界（不要当成保险箱）**：私钥保存在 `tal_kv`（普通 flash KV 分区，可被物理读取），
没有安全单元/加密存储；熵源来自 SDK 的 CTR-DRBG，未验证独立 TRNG 熵质量。
主机密钥按 TOFU 策略：首次连接记录指纹，指纹变化时报错，不静默接受。

### 网络环境实测（影响"连谁"）

- 板子 → 网关 `.1`、DNS `8.8.8.8:53`、`223.5.5.5:443`、公网 `:443` 均可达；
  但 AP（***REMOVED-WIFI-SSID***）对无线客户端做了隔离/端口过滤：同网段其它主机不可达、高位端口随机超时。
- 因此 P4 真机验证走本机已有的 frp 公网映射（`***REMOVED-HOST***:13422` → 本机 `:22`），
  板子侧 RTT 15～24 ms。局域网直连能力取决于用户所在 AP 是否隔离客户端。

## P5 实测数据（v0.7.4，已烧录）

VNC 页在标签栏第 5 个（`VNC`）。顶部信息条显示状态/远端分辨率/帧率/速率，
右侧 `CFG` 填主机与口令，`CONN` 发起连接；画布 320×352，底部 9 个特殊键
（`^C ^D ESC TAB < ^ v > KBD`），`KBD` 打开软键盘，按键以 X11 keysym 发给远端。

| 项 | None 认证 (v0.7.3) | VNC auth / DES (v0.7.4) |
|---|---|---|
| TCP 建连 | **12 ms** | **14 ms** |
| 握手到 READY | **261 ms** | **140 ms** |
| 首帧 | **1136 ms** | **1077 ms** |
| 3 s 平均帧率 | 2 fps | **4 fps** |
| 3 s 收流量 | 483 kB | 535 kB |
| 帧内容 | 112640/112640 像素非黑 | 同 |
| 内存 | SRAM 154,432 B；PSRAM 5,868,160 B 空闲 | 同 |

### 性能优化后（v0.7.6）

| 指标 | v0.7.4 | v0.7.6 |
|---|---|---|
| 帧率 | 4 fps | **峰值 20 fps / 12 s 平均 16 fps** |
| 12 s 收帧 | — | 193 帧 |
| 12 s 流量 | — | 1296 kB（≈108 kB/s） |
| 首帧 | 1077 ms | 1123 ms |

优化点：1:1 身份映射快路径（跳过逐像素查表、整行转 RGB565）、帧交接等待 150→60 ms、
UI 取帧 100→50 ms。4 fps → 16~20 fps，达到可用阈值；再往上需换 ZRLE/Tight 编码。

### 交付基线（v0.7.9）

`firmware/p5_vnc_v0.7.9_clean.bin`（2,929,376 B），MD5 `6e514d6dbd7bb44c7e0daf2753d90a40`，`Flash OK 56.1s`。
在 v0.7.8 基础上接入 16px 2bpp 中文点阵字体（GB2312 一级 3790 字 + ASCII，约 263 KB 常驻 Flash），
6 个页面标签与全部提示文案中文化；技术词（SSH/VNC/RDP/Wi-Fi/IP/SSID/MAC）保留英文。
启动自检 `FONT CHECK: labels=128 chars=619 missing=0`、`FONT FIT: w=208<=210 utf8-safe`，
开机仍 `00:00:03` 出 UI。
`strings` 逐项 0 匹配：`***REMOVED-WIFI-SSID***`、`***REMOVED-WIFI-PASSWORD***`、`***REMOVED-HOST***`、`13422`、`13491`、`t5vnc`、`password= %s`。
全量扫描结论与"此后不得再进固件"的约定见 [FINAL_FORM.md](FINAL_FORM.md) §7，
面向使用者的完整说明同在该文件。

服务器端交叉验证（`tools/vnc_test_server.py`）：
`SetPixelFormat: bpp=32 depth=24 tc=1 shift=16/8/0`、`SetEncodings: (0, 1, -223)`、
`FBU request full 0,0 320x352`、`PointerEvent mask=1 x=160 y=176`、`PointerEvent mask=0`、
`KeyEvent down=1 keysym=0x0041 (A)`、`KeyEvent down=0` —— 输入链路确认送达。

日志：`logs/p5_vnc_v073.log`（None）、`logs/p5_vnc_v074.log`（DES）。
镜像：`firmware/p5_vnc_v0.7.3.bin`、`firmware/p5_vnc_v0.7.4.bin`。

### P5 协议支持矩阵

| 层 | 已支持 | 未支持（如实写） |
|---|---|---|
| 版本 | RFB 3.3 / 3.7 / 3.8 | — |
| 认证 | None、VNC auth（DES-ECB 挑战响应） | Tight、VeNCrypt/TLS、SSH 隧道 |
| 编码 | raw(0)、copyrect(1)、DesktopSize(-223) | ZRLE、Tight、Hextile、JPEG/RRE |
| 像素格式 | 请求 32bpp RGB888；兼容 16/32bpp 与 mask 慢路径 | 调色板（8bpp ColourMap） |
| 输入 | PointerEvent（按下/移动/抬起）、KeyEvent（keysym） | 剪贴板、文件传输、多显示器 |
| 缩放 | 最近邻整数缩放 + 黑边居中 | 平滑缩放（算力不足） |

### 为什么没做原生 RDP

RDP 需要 TLS + CredSSP/NLA + `X.224`/`MCS`/`GCC` 私有 PDU 栈 + RemoteFX/NSCodec 等编解码器，
在本 SDK 的 mbedTLS 配置下工作量与风险都远超收益。因此用 **RFB/VNC 覆盖远程桌面需求**：
连 Windows 需在目标机装 VNC 服务端（TightVNC/UltraVNC），或用 xrdp 的 VNC 后端。
这是明确的取舍，不是遗漏。

### P5 复现方式（真机验证）

1. 开发机：`python3 tools/vnc_test_server.py --port 5900 --bind 0.0.0.0`
   （VNC auth 版：`--port 5901 --bind 0.0.0.0 --password t5vnc`）。
2. 若板子与开发机被 AP 隔离（本项目环境下互 ping 不通），走 frp：
   `frpc -c tools/t5-frpc-vnc.toml`（5900→13490 / 5901→13491；**不改系统 `/etc/frp/frpc.toml`**）。
3. 烧录 `firmware/p5_vnc_v0.7.4.bin` → 复位 → 日志出现 `P5 SELFTEST PASS`。
4. 手动使用时把 `VNC` 页 `CFG` 里的 HOST 填成 `IP:端口` 即可。

## PSRAM（16MB）与内存实测

- 物理 16MB PSRAM；SDK 划分 PSRAM heap **8832 KB**，其余留给帧缓冲/缓存。
- 运行时（P3 v0.1.4 启动后，UI 已建、相机探测完）：
  - 内部 SRAM 空闲 **200,536 B**（UI 刚建好）/ **189,424 B**（相机启动后）
  - PSRAM 空闲 **7,518,880 B** → **6,665,808 B**（约 6.36 MB）
- P3 新增 PSRAM 占用：录音缓冲 320 KB、预览 canvas 115 KB、相机 YUV 双缓冲 2×115 KB、
  JPEG 暂存 ~64 KB；相机停止后 YUV 双缓冲**故意不释放**（避免回调线程悬空指针），常驻 230 KB。
- LVGL 双缓冲：320×480×2B×2 ≈ **600 KB**（PSRAM）。
- LVGL 任务栈 8 KB（PSRAM），自测线程 4 KB（PSRAM），播放线程 4 KB（PSRAM）。
- CPU：Cortex-M33F 单核 480MHz；全屏同步刷新实测 P2 **32 fps**、P3 **29～30 fps**
  （304 → 326 ms / 10 帧，5 标签 + 状态栏存储位带来的下降）。
  屏上右下角还有 LVGL perf monitor 实时 FPS/CPU。

## 已知限制（如实写）

- **无 Linux、无 MMU**：不能装 xfreerdp / OpenSSH。SSH 与 VNC 都是自写协议层（mbedTLS 已在 SDK 内）。
- **RDP 原生不可行**，降级为 VNC/RFB 客户端；要连 Windows 可用 xrdp（服务端 RDP，VNC 后端）。
- **P2 界面为纯 ASCII**：Montserrat 无 CJK 字库。中文输入/显示需在 P3 加子集字体（会吃 flash，需子集化）。
- 触摸：驱动读到的 product id 为 `0x38353131`（I2C 有应答，链路正常）；坐标读取需真手指点按确认，
  日志会打印 `TOUCH press x y`（debug 级）。
- **内部 LittleFS 兜底做不了**：`usr_config` 只有 8 KB，挂载即 `Assert at vPortFree_cm:1739` 重启
  （证据 `logs/p3_boot_v0.1.0_assert.log`）。原计划的"无 TF 时用内部 flash"已取消，
  无卡时状态栏为 `NONE`，录音/照片只留 PSRAM 并标注未保存。
- **无 TF 卡时启动慢 2.4 s**：`tkl_fs_mount("/sdcard")` 失败重试耗时 2,385 ms，属 SD 初始化超时，
  插卡后应显著缩短（需实测补充）。挂载失败后按 2/4/8/16/32/60 s 退避重探，**不阻塞启动**。
- **TF 卡扩展（`/sdcard/t5_term/ext.conf`）**：`wifi_ssid` / `wifi_pass` / `vnc_host` / `vnc_port` / `vnc_pass`
  只在 KV 为空时填充；卡缺失、坏格式、热插拔都不影响启动。**本轮手头无 TF 卡，热插拔与坏格式未做真机实测**。
- **无蜂窝模组**：`CONFIG_ENABLE_T5AI_BOARD_CELLULAR_USB` 未启用，固件内蜂窝代码为 0 行。
  "不插 SIM 卡"是默认运行形态，配置页只显示 `蜂窝: 未启用(无模组)`，不弹错、不阻塞。
- **功耗数据只能给背光档位**：无电池、无充电芯片、无电流计，**不给 mA 估算数字**；
  息屏收益只用"背光 100% → 15% → 0% + 唤醒延迟"实测值说明（见 `FINAL_FORM.md` §9.4/§9.5）。
- **相机模组不应答**：GC2145 I2C 0x2C 无 ACK，预览 0 帧；代码与自动重试已就绪，硬件到位即可通过。
- **文件管理未端到端验证**：FILES 页的新建/重命名/删除依赖真实存储，无卡时无法上板验证，
  仅有编译期与自测代码链路检查。

## 硬件待办（明确，不在软件里假装）

**本开发板没有电池，也没有充电管理芯片。软件不显示电量、不做省电策略的假数据。**

| 项 | 说明 |
|---|---|
| 电池 + 充电 | 必须外加：3.7V 锂电 + TP4056 或 IP5306 充电/升压模块（USB-C 5V@1A 供电现状只能桌面用） |
| 电量计（可选） | 若要显示电量：MAX17048（I2C）或 CW2015；接入后 P6 再做 UI |
| 外壳 | 3D 打印；单手可握目标尺寸约 150×90×20 mm |
| TF 卡 | **缺件（实测未插卡）**：Class10 microSD；录音/拍照/文件管理的实际存储介质 |
| 摄像头模组 | **缺件/不应答**：GC2145 DVP 模组（I2C 0x2C 无 ACK，原厂固件同样报错）；
装好后固件会自动重试，无需改代码 |
| 散热 | 连续高负载会发热，测试按"短时、间歇"执行 |

## 目录

```
t5-board/
├── README.md                 本文件
├── FEASIBILITY_REPORT.md     硬件/协议可行性评估（P0/P1 实测）
├── spec.md / tasks.md        P2 规格与任务
├── backup/original_flash_acm0.bin   原厂 8MB 整片 dump
├── firmware/                 各阶段镜像 + 烧录前可回滚镜像
├── logs/                     启动日志、CLI 抓取
├── tools/tyutool_cli         tyutool v3.2.10 CLI
└── src/TuyaOpen/             SDK（apps/t5_terminal 为本次应用）
```

---

## 仓库收录范围

本仓库只保留自研部分（应用源码 `src/*.c`、补丁 `patches/`、构建与日志工具 `tools/*.py`、文档与规格）。

以下内容已在 `.gitignore` 中排除，需按说明重建：

| 未入库 | 原因 | 重建方式 |
|---|---|---|
| `src/TuyaOpen/`（约 5G） | 涂鸦官方 SDK 及子模块 | `git clone` TuyaOpen 官方仓库到 `src/TuyaOpen/`，按 `patches/0001-t5-sdk-password-mask.patch` 打补丁 |
| `firmware/`、`backup/*.bin`（约 158M） | 编译产物与原厂整片 dump | 用 TuyaOpen 工具链重新编译；原厂 dump 只能从同批次板子重新读取 |
| `logs/` | 运行时串口日志 | 重新烧录后 `tools/capture_log.py` 采集 |
| `tools/tyutool_cli`、`tools/tyutool.tar.gz` | 第三方烧录工具二进制 | 从涂鸦 tyutool 官方发布页下载 v3.2.10 |

## 产物在哪

- 可烧录固件：`firmware/`（不入库）
- 应用源码：`src/t5_terminal/` 与 `src/*.c`
- 构建记录与验证结论：`README.md` 阶段表、`FEASIBILITY_REPORT.md`

## 排除清单（单文件 >100 MB 或仓库总量 >1 GB 的内容不入库）

| 对象 | 大小 | 本机路径 | 重建 / 备份 |
|---|---|---|---|
| src/TuyaOpen/ | 5.0 G | 同目录 src/TuyaOpen/ | 可重建（clone TuyaOpen 后打 patches/0001 补丁）
| backup/ | 11 M | 同目录 | 不可再生（原厂整片 dump），需本地备份
| logs/ | 2.6 M | 同目录 | 不可再生（串口日志），需本地备份
| tools/tyutool_cli、tools/tyutool.tar.gz | 18 M | 同目录 | 可从涂鸦 tyutool 发布页下载 v3.2.10

> 规则：单文件 >100 MB 一律不入库；仓库总量控制在 1 GB 内；不使用 Git LFS / release 附件。
