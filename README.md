# T5 随身终端（t5_terminal）

在涂鸦 **T5AI 开发板**（Beken BK7258：Cortex-M33F @480MHz，8MB flash + 16MB PSRAM，RTOS）上做的随身个人终端。
不是 Linux 板，界面用 LVGL 9 直接跑在 RTOS 上。

硬件：3.5" 320×480 RGB565（ILI9488）、GT1151QM 电容触摸、GC2145 摄像头、双麦 + 单喇叭、TF 卡槽、Wi-Fi 6 + BLE 5.4、USB-C 供电。
详细硬件判定与可行性见 [FEASIBILITY_REPORT.md](FEASIBILITY_REPORT.md)，本阶段规格见 [spec.md](spec.md)。

## 许可证

本项目以 **GPL-3.0-or-later** 授权，许可证全文见根目录 [`LICENSE`](LICENSE)（GNU General Public License v3.0）。

- 你可以自由使用、修改、分发本项目。
- 分发本项目或其衍生作品时，必须提供对应的完整源码，并保留本许可证及原有版权声明。
- 如果你希望在闭源产品中使用本项目，需要联系项目作者（GitHub [@01luyicheng](https://github.com/01luyicheng)）获得商业授权。商业授权仅覆盖作者拥有版权的部分；项目中使用的第三方组件仍受各自的许可证约束。

项目编译进固件或在服务端使用的第三方组件与资源沿用各自的许可证，需要保留声明的组件简表如下，完整清单、版权声明与许可证路径见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)：

| 组件 | 许可证 |
|---|---|
| 涂鸦 TuyaOpen SDK / T5AI 平台 | Apache-2.0 |
| LVGL 9.1.0 | MIT |
| mbed TLS 3.1.0 | Apache-2.0 |
| lwIP 2.1.2、littlefs 2.8、wpa_supplicant 2.10 | BSD-3-Clause |
| FreeRTOS Kernel、cJSON、coreHTTP、coreMQTT、backoffAlgorithm | MIT |
| FatFs R0.13 | FatFs License（保留版权声明） |
| Apache NimBLE、CMSIS | Apache-2.0 |
| Noto Sans SC、Montserrat（含 LVGL 内置字体） | SIL OFL 1.1 |
| Font Awesome Free 5.9.0（LVGL 图标字形） | 图标 CC BY 4.0 / 字体 SIL OFL 1.1 |
| DejaVu Sans Mono（`font8x16` 点阵） | Bitstream Vera License |
| `gateway/` 运行依赖（FastAPI、Uvicorn、piper-tts 等） | MIT / BSD-3-Clause / Apache-2.0 / GPL-3.0-or-later 等，详见 `THIRD_PARTY_NOTICES.md` |

## 阶段状态

| 阶段 | 内容 | 状态 |
|---|---|---|
| P0/P1 | 硬件摸底、串口通道、原厂固件备份、编译烧录回滚闭环 | 完成 |
| **P2** | **LVGL 主界面 + 触摸软键盘（4 页面、数字/字母/大小写/符号输入）** | **完成（已烧录验证）** |
| P3 | 录音 16kHz + 回放、相机拍照、TF/LittleFS 文件浏览与增删改 | 部分完成：录音/回放跑通；相机缺件不应答；TF 落盘曾误诊为"卡判死"，实为 `fs_posix_shim` 缺失，v0.12.1 已修复并真机验证（见硬件故障记录） |
| P4 | SSH 客户端 + VT100/ANSI + 软键盘输入（密码/密钥认证） | **完成（已烧录验证，v0.6.2）** |
| **P5** | **VNC/RFB 客户端（RFB 3.3/3.7/3.8，None + VNC auth，raw/copyrect，指针/键盘）** | **完成（交付基线 v0.7.9，已烧录验证）** |
| P7 | TF 打通（巡检防抖、tf_check 体检/端到端自测/格式化救卡流程） | 代码完成 + 巡检/热插拔真机验证；端到端已随 v0.12.1 真机通过（TF CHECK PASS / E2E PASS）。此前"卡判死"是 `fs_posix_shim` 缺失导致的软件误诊（`7edad46`） |
| **P8** | **应用扩展：M1 注册表重构 / M2 启动器 / v0.10 下载+番茄钟 / v0.11 备忘录+电子书+留言机 / v0.12 睡眠盒+计时器** | **编译通过 + 真机启动验证（v0.11/v0.12 镜像已烧录）；触摸交互回归待用户** |
| **v0.13** | **ECS 服务网关 G0–G3 代码落地：服务端 `gateway/`（FastAPI ping/tts/asr/ime，token+限流+docker-compose）+ 板子侧 `gateway_client`/备忘录转写朗读/云输入法候选栏 + 配置页网关分组** | **服务端本地 docker 构建 + pytest 20 passed + 冒烟 7/7 + piper 真实合成验证；板子编译通过。待部署 ECS + 待真机验证** |
| P6 | 电源/电池/外壳（硬件待办，见下） | 未开始 |

## v0.12 功能清单（14 应用注册表，面向使用者）

界面结构：**5 个固定标签（时钟 / 终端 / 远程 / 应用 / 配置）+ 启动器"应用"页（工具/生活两组 9 格）**。
注册表共 14 应用（`ui_app.h` 的 `UI_APP_ID_COUNT=14`），无标签的应用从启动器格子进入。

| 应用 | 入口 | 一句话说明 |
|---|---|---|
| 时钟 | 标签 1 | 大字时间 + 天气（SNTP 对时 → HTTPS 天气接口，温度/湿度/风速/三日预报）+ 状态栏时钟 |
| 终端 | 标签 2 | SSH 客户端（P4，40×22 VT100/ANSI） |
| 远程 | 标签 3 | VNC/RFB 客户端（P5，16～20 fps） |
| 应用 | 标签 4 | 启动器：分组滚动网格（工具 6 格 / 生活 3 格） |
| 配置 | 标签 5 | Wi-Fi / SSH 等设置 |
| 媒体 | 启动器·工具 | 录音 16kHz 与回放（P3 能力入口） |
| 文件 | 启动器·工具 | TF/LittleFS 文件浏览与增删改 |
| 下载 | 启动器·工具 | HTTP 局域网下载：URL 历史、进度/速率、`.part` 断点保留 |
| 番茄钟 | 启动器·生活 | 25/5/15 分钟状态机 + 7 段数码管大倒计时 + 柱状统计（JSON 存卡） |
| 备忘录 | 启动器·工具 | 语音备忘录：录音列表 / 回放 / 管理 |
| 电子书 | 启动器·工具 | txt 分页阅读：快扫描页表 / 3 槽页缓存 / 断点续读 |
| 留言机 | 启动器·生活 | 玄关语音留言：留言列表 / 录放（目录参数化） |
| 睡眠盒 | 启动器·生活 | 床头白噪音 + 渐亮闹钟（RAMP 唤醒） |
| 厨房计时器 | 启动器·工具 | 多路并行倒计时 + 响铃 |

## v0.13 网关能力（ECS 服务网关，本地已验证 / 待部署 + 待真机）

v0.13 板子变成**纯客户端出站**的终端：连一台阿里云 ECS 网关，按需取用 TTS/ASR/云输入法三项服务。
完整协议、部署与降级设计见 [docs/ecs_gateway_design.md](docs/ecs_gateway_design.md)，服务端见 [gateway/README.md](gateway/README.md)。

- **TTS 播报**：备忘录列表行「朗读」把文本发网关合成 16k/16bit/mono 音频再播报；网关不可达时播本地提示音跳过（未上真机）。
- **语音转写**：备忘录行「转文字」把 10s 录音 WAV 直传网关，结果落盘 `<同名>.txt` 并显示；失败行内提示中文错误（未上真机）。
- **云输入法**：备忘录命名输入框上方拼音候选栏（9 候选），网关失败 1 次直通英文键盘、永不阻塞按键（未上真机）。
- **降级总原则**：网关不可达时按能力位灰置按钮/退回英文，板子键盘永不因网络阻塞。

> 状态说明：以上均为**代码已落地、板子编译通过**；服务端只在本地完成
> docker 构建 + pytest（20 passed）+ 冒烟（7/7 PASS）+ piper 真实合成（16k/16bit/mono）验证，
> **尚未部署到公网 ECS、未开 8443 端口、未做 iptables**，板子也**未上真机**端到端验证。

## 构建与烧录

```bash
cd src/TuyaOpen && source ./export.sh
cd apps/t5_terminal && tos.py build
# 测试开关可用环境变量覆盖：T5_SOAK_ENABLE=1 T5_NOCARD_TEST=1 T5_TF_FORMAT_ENABLE=1 ../../.venv/bin/python ../../tos.py build
# 产物：dist/t5_terminal_0.13.0/t5_terminal_QIO_0.13.0.bin

cd /home/luyicheng/Documents/projects/t5-board
./tools/tyutool_cli --plain write -d t5ai -p /dev/ttyACM0 -f dist/t5_terminal_0.13.0/t5_terminal_QIO_0.13.0.bin
```

日志口 `/dev/ttyACM1` @ **460800 8N1**；CLI/烧录口 `/dev/ttyACM0` @115200，DTR 低 250ms 再高 = 硬件复位。

### 回滚（底线：任何阶段都必须能回到原厂）

原厂整片 dump：`backup/original_flash_acm0.bin`（8,388,608 B，
sha256 `894680f7365f376c1cf49b9bcb9172d4c61eb545c8155c7dacf9a03d830cc0c8`）。
该文件是本地备份，不入库（见“排除清单”）。

```bash
./tools/tyutool_cli --plain write -d t5ai -p /dev/ttyACM0 -f backup/original_flash_acm0.bin -s 0x0
```

已实测：该命令 97.2s 完成，回滚后原厂 `DuckyClaw` 正常启动，LittleFS 12 个文件原样保留。

### USB 间歇断连时的分段烧录法（P7/P8 起的常态手法）

板载 USB 有间歇断连问题（见硬件故障记录），整包一次烧录易在中途被打断。改用 `dd`
把 QIO 整包按分区对齐切三段，逐段独立烧录，每段失败就地重试：

```bash
# 1) dd 切三段（偏移对齐分区表；以 v0.12 为例）
dd if=t5_terminal_QIO_0.12.0.bin of=seg1_boot.bin bs=1 count=$((0x22000))            # 0x0      139,264 B
dd if=t5_terminal_QIO_0.12.0.bin of=seg2_cp.bin  bs=1 skip=$((0x22000)) \
    count=$((0x132000-0x22000))                                                      # 0x22000  1,114,112 B
dd if=t5_terminal_QIO_0.12.0.bin of=seg3_ap.bin  bs=1 skip=$((0x132000))             # 0x132000 起到包尾（AP 段）

# 2) 逐段烧录，每段独立校验，失败重试到成功
./tools/tyutool_cli --plain write -d t5ai -p /dev/ttyACM0 -f seg1_boot.bin -s 0x0
./tools/tyutool_cli --plain write -d t5ai -p /dev/ttyACM0 -f seg2_cp.bin  -s 0x22000
./tools/tyutool_cli --plain write -d t5ai -p /dev/ttyACM0 -f seg3_ap.bin  -s 0x132000
```

- AP 段偏大时可再切子段（如 0x132000 / 0x261000 两子段）；重试记录见 `logs/t5_ap_flash.log`
  （`try#1 failed → try#2 OK → AP SEGMENTS DONE`）。
- 实例：`firmware/p9_tlsfix_seg_ap.bin`（2,083,456 B）即 v0.12 TLS 修复版的 AP 段切片，
  分段烧录真机验证无回归（commit 05ae48e）。
- 校验可用各段字节数 + 烧录工具回读，或整包烧完后再做一次启动日志核对（`FONT CHECK` 等）。

## 配置与凭据

Wi-Fi、SSH/VNC 主机与口令、AI/网关密钥、设备 SSH 私钥等存在 **flash 的独立 KV 分区**
（`tal_kv`，应用侧凭据统一经 `cfg_store` 读写）。普通烧录只覆盖 bootloader/cp/ap 分区，
**不会清除 KV**；只有**全片擦除**（如 `tyutool erase`、烧整片 dump）、换板或换 flash 才会丢。
一旦丢了，就得在软键盘上重新输入 Wi-Fi 口令、SSH 主机与 API 密钥。

备份与恢复入口：**设置 → 备份与恢复**。

- **备份到 TF 卡**：输入两遍口令（至少 4 个字符），卡上生成
  `/sdcard/t5/config/t5-config-backup.json`。页面显示“上次备份 日期，N 项”
  （只解析文件头，不解密）。
- **从 TF 卡恢复**：先确认覆盖本机配置，再输入口令；逐键覆盖，值相同的键跳过。
  恢复成功后提示“已恢复 N 项，重启后生效”，并给出“立即重启”确认。
- **备份文件是加密的**：PBKDF2-HMAC-SHA256（20000 次）派生密钥，AES-256-CBC 加密，
  HMAC-SHA256 校验完整性；卡被拔走或换人拿到也读不出明文。写入先写临时文件再改名，
  中途拔卡不会留下半个备份（文件上限 64 KB）。
- **忘记口令无法恢复**：文件里不存口令，也没有后门；只能重新逐项配置。
- 备份范围是显式白名单：Wi-Fi、SSH 主机/口令/私钥、AI 密钥、网关令牌、VNC、
  多会话表、天气坐标、息屏与铃声音量、睡眠盒、留言人，以及 `hostkey_*` 主机指纹
  （按全局 SSH 配置与会话表里的已知主机导出；已从会话表删除的旧主机不导出）。
  HTTPS TOFU 指纹（`weather_pin`/`llm_pin`/`gw_pin`）、下载历史、阅读断点、
  厨房计时常用时长等运行态/缓存不备份。

## flash 预算（8MB = 8,388,608 B）

| 分区 | 偏移 | 容量 | 当前占用 |
|---|---|---|---|
| bootloader | 0x000000 | 68 KB | — |
| tuyaboot | 0x011000 | 68 KB | — |
| cp_app（Wi-Fi/BT/音频协处理） | 0x022000 | 1088 KB | **946 KB（86.9%）** |
| ap_app（应用 + LVGL） | 0x132000 | 3808 KB（上限 3584 KB） | **2,035 KB（v0.12.0，AP 段切片实测 2,083,456 B，含 263 KB 中文字体，余 ≈1.73 MB / 46.5%）** |
| ota | 0x4EA000 | 2940 KB | 空（OTA 暂存） |
| ota_mgr / usr_config | 0x7C9000 / 0x7CB000 | 8 KB / 8 KB | — |
| tuya_data（LittleFS） | 0x7CD000 | **196 KB** | 原厂 12 个文件 |
| sys_rf / sys_net | 0x7FE000 / 0x7FF000 | 4 KB / 4 KB | — |

- P3 整包 `p3_media_v0.1.4.bin` = **2,509,024 B**（含 bootloader/tuyaboot/cp/ap）；
  v0.12 整包 `t5_terminal_QIO_0.12.0.bin` = **3,336,864 B**（实测文件字节数）。
- 应用分区余量以 **P7/P8 实测数据节的 flash 占用表为准（v0.12 余 ≈1.73 MB）**；
  旧档 ~2.65 MB（P3 期）/~2,040 KB（v0.7.9）已过时。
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
| 缓冲 | VT 40×22，单通道，SSH 收发缓冲各 8 KB | 应用分区余量 ~2.5 MB（P4 当时口径；现值见 flash 占用更新） |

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
  但 AP（`your-ssid`）对无线客户端做了隔离/端口过滤：同网段其它主机不可达、高位端口随机超时。
- 因此 P4 真机验证走本机已有的 frp 公网映射（`your-host:13422` → 本机 `:22`），
  板子侧 RTT 15～24 ms。局域网直连能力取决于用户所在 AP 是否隔离客户端。

## P5 实测数据（v0.7.4，已烧录）

VNC 页在标签栏第 3 个（`远程`；M2 改版前曾是第 5 个 `VNC`）。顶部信息条显示状态/远端分辨率/帧率/速率，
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
`strings` 逐项 0 匹配：`your-ssid`、`your-password`、`your-host`、`13422`、`13491`、`your-vnc-password`、`password= %s`。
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
   （VNC auth 版：`--port 5901 --bind 0.0.0.0 --password your-vnc-password`）。
2. 若板子与开发机被 AP 隔离（本项目环境下互 ping 不通），走 frp：
   `frpc -c tools/t5-frpc-vnc.toml`（5900→13490 / 5901→13491；**不改系统 `/etc/frp/frpc.toml`**）。
3. 烧录 `firmware/p5_vnc_v0.7.4.bin` → 复位 → 日志出现 `P5 SELFTEST PASS`。
4. 手动使用时把 `VNC` 页 `CFG` 里的 HOST 填成 `IP:端口` 即可。

## P7/P8 实测数据（v0.9～v0.12）

### P7 TF 打通（代码完成，巡检/热插拔逻辑真机验证）

- 巡检防抖修复（`fs_app.c`：探测失败**连续 3 次、间隔 1 s** 才判拔卡）真机验证通过：
  日志出现 `fs_app TF removed after 3 probe fails, wait hotplug` → 回插后
  `hotplug mount ok after=2000ms`、挂载耗时 **117～118 ms**（此前"无卡挂载超时 2,385 ms，
  插卡后应显著缩短"的假设实测成立）。日志 `logs/p7_tf_check_dyn.log`。
- `tf_check.c`：TF 体检（列目录+容量）、端到端自测、`T5_TF_FORMAT_ENABLE=1` 格式化救卡流程
  已收编（编译开关照抄 `T5_SOAK_ENABLE` 惯例，见 `src/t5_terminal/CMakeLists.txt`）。
  端到端体检当时因误诊"卡判死"未跑通（`TF CHECK FAIL: root not accessible in 45s`）；
  `7edad46` 修复 `fs_posix_shim` 后已随 v0.12.1 真机通过（`TF CHECK PASS`×2 / `TF E2E PASS`×2），无需换卡。
- 镜像 `firmware/p7_tf_v0.9.0_check.bin`（烧录 Flash OK 58s，commit 7755ff8）。

### P8 应用扩展（v0.10～v0.12：编译通过 + 真机启动验证）

v0.11/v0.12 镜像已分段烧录上板；启动日志层面页面建成、自检通过，触摸交互回归待用户。

| 项 | 实测 | 来源 |
|---|---|---|
| 启动器 | `launcher built: 2 groups, 9 cells`（工具 6 格 + 生活 3 格；v0.11 为 7 格） | `logs/p9_tlsfix.log` / `logs/p8_v011_selftest.log` |
| 字体自检 | `FONT CHECK: labels=212 chars=843 missing=0 (no box glyph)`（v0.11 为 208/835） | 同上 |
| 息屏策略 | 时钟页前台 `PWR page idle override: 60s`（页面级息屏覆盖）；dim=60s bright=15、off=120s | 同上 / `logs/p8_format_v011.log` |
| 终端页无回归 | `TERM page: canvas 320x352, 40x22 cells` | `logs/p9_tlsfix.log` |
| 时钟页天气 | `weather page built (big font line=52)` | `logs/p8_v012_boot.log` |
| 内存 | 启动后 `sram_free=115672 psram_free=6911320` | 同上 |

### 天气全链路首次打通（SNTP → TLS → JSON，2026-11-29）

`logs/p9_tlsfix.log`（v0.12 TLS 修复版，分段烧录）：

1. SNTP 对时成功：`weather sntp: 1795918774 (utc)`（= 2026-11-29 10:19:34 CST）。
2. TLS 证书钉扎 + 握手成功（修复 -0x7680 后）。
3. JSON 解析成功：`weather ok: 2C 晴 wind=1km hum=42? days=3 off=28800s`
   ——温度 2°C、晴、风速 1 km/h、湿度 42%（`?` 为串口转义噪声，疑为 `%`）、三日预报、UTC+8 时区。

此前 v0.12 首烧的失败过程留档：`logs/p8_v012_boot.log` / `logs/p8_tls16k.log` 中
`weather tls: handshake failed: -0x7680`，60 s 退避重试同样失败（见已知限制的真机 bug 2）。
llm 客户端挂同款 TLS 修复重新编译，真机对话链路尚未实测（日志无 llm 记录）。

### flash 占用更新（v0.12 实测）

| 项 | 数值 | 口径 |
|---|---|---|
| QIO 整包 `t5_terminal_QIO_0.12.0.bin` | 3,336,864 B | 本机构建产物实测字节数 |
| 其中 AP 段 | 2,083,456 B | `firmware/p9_tlsfix_seg_ap.bin` 分段切片实测 |
| AP 分区（0x132000–0x4EA000） | 3,895,296 B | 分区表推算 |
| **AP 余量** | **≈1,811,840 B ≈1.73 MB（约 46.5%）** | 上两行相减 |

> 修正：v0.7.9 时期的"占用 1,544 KB / 余 ~2,040 KB"与本档早期"P4 余 ~2.5 MB / P3 余 ~2.65 MB"
> 均为旧估算；v0.10/M2 批次提交时的口径（3,242,784 B / 余 ~48.9%、3,225,024 B / 余 ~1.79 MB）
> 与本表同源可复核。审查复核确认 AP 实际余量在 1.7 MB 量级——更早手记"AP 余 860 KB"的估算有误。

### 开发 → 审查 → 修复 → 复审闭环（各批次统计）

| 批次 | 内容 | 轮次与问题数（全部修复并复审） |
|---|---|---|
| wip_weather | 时钟页天气 | 自查修 8 项 → 二轮外部审查 16 项（13 代码 + 3 文档）修复复验 → P9 真机 2 bug 修复 |
| M2 | 启动器 + 5 tab 重构 | 审查 8 项修复（commit 832c037） |
| wip_wave2 | v0.10 下载 + 番茄钟 | 外部审查 5 项全修；拷入保真零 diff（commit 7a2ee0e） |
| wip_wave2b | v0.11 备忘录 + 电子书 | 自查修 10 项 → 二轮审查 18 项（致命 3 / 严重 3 / 一般 5 / 建议 7）全修 |
| wip_wave3 | v0.11 留言机 | 审查 11 项（严重 3 / 一般 5 / 建议 3）全修；v0.11 集成审查 1 项（P9.2 自清窗口） |
| wip_wave3b | v0.12 睡眠盒 + 计时器 | 自查修 11 项 → 三轮审查 13 项全修；P8.4 五项销毁往返验证 |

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
- **无 TF 卡时启动慢 2.4 s**：`tkl_fs_mount("/sdcard")` 失败重试耗时 2,385 ms，属 SD 初始化超时。
  P7 插卡实测挂载 117～118 ms（`logs/p7_tf_check_dyn.log`），"插卡后显著缩短"实测成立；
  无卡时仍按 2/4/8/16/32/60 s 退避重探，**不阻塞启动**。
- **TF 卡扩展（`/sdcard/t5_term/ext.conf`）**：`wifi_ssid` / `wifi_pass` / `vnc_host` / `vnc_port` / `vnc_pass`
  只在 KV 为空时填充；卡缺失、坏格式、热插拔都不影响启动。热插拔已真机实测（拔卡连续 3 次探测
  失败判离、回插 2 s 重挂载成功）；坏格式案例在当时被误判为"卡判死"，真因见下一条。
- **TF 卡"判死"是软件误诊，已修复**：`7edad46` 证实 T5 构建未定义 `ENABLE_FILE_SYSTEM`，
  `tal_fs.c` 落入面向内部 flash 的 littlefs 后备分支，对 `/sdcard` 目录访问 100% 失败——
  **卡与板子硬件（SDIO/FATFS）完全正常**。修复方式为应用层 `fs_posix_shim.h` 名字映射
  （22 个 `tal_fs_*` 映射到 `tkl_*`，调用点零改动），v0.12.1 真机 `TF CHECK PASS`×2 +
  `TF E2E PASS`×2、removed 0 次。录音落盘 / 文件管理 / 下载 / 番茄钟统计随之恢复，
  无需换卡。
- **触摸交互回归待用户**：v0.9～v0.12 新页面（时钟天气 / 启动器 / 下载 / 番茄钟 / 备忘录 /
  电子书 / 留言机 / 睡眠盒 / 计时器）已随镜像真机启动（页面建成、`FONT CHECK` / `launcher built`
  自检通过），但手指点按、软键盘、滑动等交互未做人工回归。
- **无蜂窝模组**：`CONFIG_ENABLE_T5AI_BOARD_CELLULAR_USB` 未启用，固件内蜂窝代码为 0 行。
  "不插 SIM 卡"是默认运行形态，配置页只显示 `蜂窝: 未启用(无模组)`，不弹错、不阻塞。
- **功耗数据只能给背光档位**：无电池、无充电芯片、无电流计，**不给 mA 估算数字**；
  息屏收益只用"背光 100% → 15% → 0% + 唤醒延迟"实测值说明（见 `FINAL_FORM.md` §9.4/§9.5）。
- **相机模组不应答**：GC2145 I2C 0x2C 无 ACK，预览 0 帧；代码与自动重试已就绪，硬件到位即可通过。
- **文件管理未端到端验证**：FILES 页的新建/重命名/删除依赖真实存储，无卡时无法上板验证，
  仅有编译期与自测代码链路检查。

### 两个真机 bug 记录（2026-11-29 修复，有教学价值）

1. **`tal_thread_create` 不接受 NULL handle**：weather/llm 工作线程创建时传了 NULL 句柄指针，
   `tal_thread.c:180 Para null` 静默返回——**线程从未启动，编译期无任何警告**，只有真机日志里
   一行 `weather: thread create failed` 能看出来（证据 `logs/p8_v011_boot.log:48-49`）。
   修复：改传真实句柄指针（`tal_thread_create(&s_thread, ...)`），修复后日志可见
   `Thread:weather_cli Exec Start`（`logs/p8_v012_boot.log:93-95`）。
2. **mbedtls 3.1.0 在 VERIFY_REQUIRED 且未挂 CA 链时无条件拒绝**：证书钉扎（TOFU 指纹回调）
   场景下 `ca_chain == NULL`，握手本地直接返回 **-0x7680 = `MBEDTLS_ERR_SSL_CA_CHAIN_REQUIRED`**
   （`src/TuyaOpen/src/libtls/mbedtls-3.1.0/include/mbedtls/ssl.h:89`）。这是**本地校验拒绝，
   不是对端 fatal alert**——按 alert 对照表排查会走弯路，先查 ssl.h 错误码定义
   （失败证据 `logs/p8_v012_boot.log:177`、`logs/p8_tls16k.log:183/214`）。
   修复：weather/llm 挂模块级哑 CA 空链（永不参与 parse），TOFU 指纹校验与安全语义不变
   （commit 05ae48e）。

## 硬件待办（明确，不在软件里假装）

**本开发板没有电池，也没有充电管理芯片。软件不显示电量、不做省电策略的假数据。**

| 项 | 说明 |
|---|---|
| 电池 + 充电 | 必须外加：3.7V 锂电 + TP4056 或 IP5306 充电/升压模块（USB-C 5V@1A 供电现状只能桌面用） |
| 电量计（可选） | 若要显示电量：MAX17048（I2C）或 CW2015；接入后 P6 再做 UI |
| 外壳 | 3D 打印；单手可握目标尺寸约 150×90×20 mm |
| TF 卡 | **已澄清：不是硬件故障**。`7edad46` 证实为 `fs_posix_shim` 缺失的软件误诊，原卡在 v0.12.1 真机 `TF CHECK`/`E2E` 均通过；换卡不再是待办（见硬件故障记录） |
| 摄像头模组 | **缺件/不应答**：GC2145 DVP 模组（I2C 0x2C 无 ACK，原厂固件同样报错）；
装好后固件会自动重试，无需改代码 |
| 散热 | 连续高负载会发热，测试按"短时、间歇"执行 |

## 硬件故障记录（如实写）

| 项 | 现象 | 判定 | 处置 |
|---|---|---|---|
| **TF 卡（32GB 莹石）** | 可挂载但随即被巡检判离（`TF removed after 3 probe fails` 循环）；格式化救卡 `mkfs rc=0`
（cost 1,141～1,158 ms）后 FAT 区读取仍不可靠，`CMD13 SEND_STATUS err:-3902` 反复出现
（`logs/p8_format_v011.log`、`_r2/_r3.log`） | **误诊为"卡体损坏"，实为软件问题**——`7edad46` 证实
`tal_fs.c` 落入 littlefs 后备分支，卡与 SDIO/FATFS 硬件正常；`fs_posix_shim.h` 修复后
v0.12.1 真机 TF CHECK/E2E 通过 | 无需换卡；保留此条作为"软件误诊写进硬件故障表"的教学案例 |
| **板载 USB 间歇断连** | 烧录/运行期每 10～40 s 整树断连并循环复位；烧回 v0.8.1 对照实验复现，
**与固件无关**，纯硬件/电源问题（commit 7755ff8） | USB 供电/连接器间歇故障 | 换线后断连频率下降
（定性观察，未量化）；固件操作改用**分段烧录法**规避（见构建与烧录节），烧录期间不做长传输 |

### TF 换卡与收编指引

换普通 Class 10 卡后两条路任选其一（**注意：当前已无换卡需求**，TF"判死"已证实为 `fs_posix_shim` 软件误诊，此节仅作换卡时的操作参考）：

1. **烧"格式化救卡"镜像自动收编**：在 v0.12 树上重新编译 format 镜像——
   `T5_TF_FORMAT_ENABLE=1 ../../.venv/bin/python ../../tos.py build`
   （编译开关：开机 15 s 体检 → 警告 10 s → 自动 mkfs → 跑全量端到端自测）。
2. **PC 直接格式化 FAT32 后插入**：fs_app 巡检自动挂载收编（P7 热插拔逻辑已真机验证）。

镜像范例：`firmware/t5_terminal_QIO_0.11.0_format.bin`（3,270,432 B，救卡镜像）。
**注意：它基于 v0.11 树构建（且未入库），换卡后建议按上面第 1 条在 v0.12 树重新编译 format 镜像**
——应用代码与 tf_check 自 v0.11 起均有更新。

## 目录

```
t5-board/
├── README.md                 本文件
├── FEASIBILITY_REPORT.md     硬件/协议可行性评估（P0/P1 实测）
├── spec.md / tasks.md        P2 规格与任务
├── backup/original_flash_acm0.bin   原厂 8MB 整片 dump（本地文件，不入库）
├── logs/                     启动日志、CLI 抓取（p7_/p8_/p9_ 为 v0.9～v0.12 真机日志；本地文件，不入库）
├── tools/tyutool_cli         tyutool v3.2.10 CLI
├── src/t5_terminal/          git 内源码镜像（自构建源同步；构建源为 src/TuyaOpen/apps/t5_terminal/src/）
└── src/TuyaOpen/             SDK（不入库，见仓库收录范围）；应用构建源在 apps/t5_terminal/src/
```

---

## 仓库收录范围

本仓库只保留自研部分（应用源码 `src/*.c`、补丁 `patches/`、构建与日志工具 `tools/*.py`、文档与规格）。
**固件二进制不入库**（已从仓库与历史中全部移除）：需要可烧录镜像时，按“构建与烧录”自行编译，
或到 GitHub Releases 下载对应版本。

以下内容已在 `.gitignore` 中排除，需按说明重建：

| 未入库 | 原因 | 重建方式 |
|---|---|---|
| `src/TuyaOpen/`（约 5G） | 涂鸦官方 SDK 及子模块 | `git clone` TuyaOpen 官方仓库到 `src/TuyaOpen/`，按 `patches/0001-t5-sdk-password-mask.patch` 打补丁 |
| `backup/*.bin`、`firmware/` 下镜像与切片（约 11M） | 原厂整片 dump、构建产物与 `*seg*`/`*_format`/`*_selftest`/`*_tls16k` 实验变体 | 原厂 dump 只能从同批次板子重新读取；固件用 TuyaOpen 工具链重新编译或从 Releases 下载 |
| `logs/` | 运行时串口日志 | 重新烧录后 `tools/capture_log.py` 采集 |
| `tools/tyutool_cli`、`tools/tyutool.tar.gz` | 第三方烧录工具二进制 | 从涂鸦 tyutool 官方发布页下载 v3.2.10 |

## 产物在哪

- 可烧录固件：自行编译到 `dist/t5_terminal_<版本>/`，或到 GitHub Releases 下载（不入库）
- 应用源码：`src/t5_terminal/`（git 内镜像，已与构建源同步）与构建源 `src/TuyaOpen/apps/t5_terminal/src/`
- 构建记录与验证结论：`README.md` 阶段表、`FEASIBILITY_REPORT.md`

## 排除清单（单文件 >100 MB 或仓库总量 >1 GB 的内容不入库）

| 对象 | 大小 | 本机路径 | 重建 / 备份 |
|---|---|---|---|
| src/TuyaOpen/ | 5.0 G | 同目录 src/TuyaOpen/ | 可重建（clone TuyaOpen 后打 patches/0001 补丁）
| backup/ | 11 M | 同目录 | 不可再生（原厂整片 dump），需本地备份
| logs/ | 2.6 M | 同目录 | 不可再生（串口日志），需本地备份
| tools/tyutool_cli、tools/tyutool.tar.gz | 18 M | 同目录 | 可从涂鸦 tyutool 发布页下载 v3.2.10

> 规则：单文件 >100 MB 一律不入库；仓库总量控制在 1 GB 内；不使用 Git LFS；固件二进制走 GitHub Releases。
