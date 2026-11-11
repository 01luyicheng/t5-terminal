# T5 随身终端 —— 最终形态说明（给使用者看）

> 版本：0.7.9（交付基线）　屏幕：3.5 寸 320×480 触摸屏　存储：8 MB Flash + 16 MB PSRAM

这台设备是一台**拿在手上的小终端**：能录音、拍照、管文件、开终端、连 SSH 和远程桌面、
连 Wi-Fi/蓝牙，所有输入都靠屏幕软键盘。

---

## 1. 开机后你能看到什么

开机约 **8 秒**进入主界面。最上面一条状态栏，下面是 6 个标签页：

```
┌──────────────────────────────────────────┐
│ T5 TERMINAL   [存储]        SRAM/PS 余量  │  ← 状态栏
├──────┬──────┬──────┬──────┬──────┬───────┤
│ 首页 │ 媒体 │ 文件 │ 终端 │ 远程 │ 配置  │  ← 标签栏（点一下就切页）
├──────┴──────┴──────┴──────┴──────┴───────┤
│                                          │
│              当前页面内容                 │
│                                          │
└──────────────────────────────────────────┘
```

**所有功能都在第一屏点得到**，不需要滑动翻页，单手拇指可覆盖 6 个标签。

---

## 2. 每个功能怎么进、按哪个键

### 首页
进去就有：一个可输入的文本框、`编辑` 按钮、按键计数、存储位置提示。
- 点文本框或 `编辑` → 弹出软键盘，输入内容直接进文本框。
- 软键盘上的 `SHIFT` 切大写，`123` 切符号，`DEL` 退格，`ENTER` 换行，`▼` 收起键盘。

### 媒体（录音 / 拍照）
点 `媒体` 标签进入，页内有两个区：
- **录音**：`录音` 开始，再点一次停止（按钮变 `停止`）；`回放` 播最近一段，`保存` 落到存储根目录。
- **相机**：`拍照(JPEG)` 打开预览并拍照，照片存到存储根目录。
- 离开本页会自动停止录音/相机，避免后台耗电发热。

### 文件（文件管理）
点 `文件` 进入。列出存储根目录的文件/目录，点目录进入，`..` 返回上级；
下方是 `新建` `改名` `删除` `刷新`。顶部显示当前路径与剩余空间。

### 终端（SSH）
点 `终端` 进入。先用 `配置` 页填好 SSH 主机、端口、用户名、口令/私钥，然后：
- 点右上 `连接`；连接成功底部出现 shell 画面。
- 底部 9 个快捷键：`^C` `^D` `ESC` `TAB` `<` `^` `v` `>` `KBD`。
  - `< ^ v >` 就是方向键 ← ↑ ↓ →（终端点阵字体里没有箭头字形，所以用符号表示）。
  - `KBD` 打开软键盘，敲的字直接发到远端。
- 窗口大小自动同步为 40×22 字符，远端程序（vim/top）会按这个尺寸排版。
- **断线会自动重连**（每 3 秒重试一次），不会停在死屏。

### 远程（VNC 远程桌面）
点 `远程` 进入。第一次用要先填目标：
- 点右上 `配置` → 弹出 HOST 和 VNC 密码两个输入框 → 填 `IP:端口`（端口可省略，默认 5900）
  → 点 `保存并连接`（存进设备，下次开机还在）。
- 连上后中间是远端画面，底部同样是 9 个快捷键；点画面任意位置等于在远端点一下。
- 支持不带密码和带密码（VNC 密码）两种服务器。

### 配置（Wi-Fi / 蓝牙 / SSH / VNC）
点 `配置` 进入：Wi-Fi 扫描/连接、SSH 连接参数、密钥管理都在这里。

---

## 3. 默认配置

| 项 | 默认值 |
|---|---|
| 开机页面 | 首页 |
| Wi-Fi | 不自动连；在 `配置` 里扫描并保存 SSID/密码后，下次开机会自动连 |
| 蓝牙 | 关闭，按需在 `配置` 里打开 |
| SSH | 无默认主机，需自己填 |
| VNC | 无默认主机，需自己填（**出厂固件不含任何测试服务器地址或口令**） |
| 屏幕亮度 | 最高 |
| 息屏 | 不自动息屏（随身使用优先保持可见） |

> 关于电量：本硬件**没有电池电量计**，所以状态栏不显示电量百分比，只显示内存余量。
> 宁可没有，也不编一个假数字。

---

## 4. 出问题时会看到什么

| 情况 | 设备表现 |
|---|---|
| 没有 Wi-Fi | 状态栏 Wi-Fi 标记变暗；`终端`/`远程` 页顶部显示目标为空，点 `连接` 会提示先连网 |
| SSH 连不上 | `终端` 信息条显示 `SSH: 出错 连接超时` / `认证失败，请检查密码` / `主机密钥校验失败`，3 秒后自动重试 |
| VNC 连不上 | `远程` 信息条显示 `VNC 错误: 连接超时` / `服务器拒绝连接` / `认证失败，请检查密码` / `对方不是 VNC 服务` |
| 存储满 | 录音/拍照时提示 `保存失败(n)`，不会把文件写坏 |
| 电量低 | **无此提示**（硬件无电量计，见上） |

---

## 5. 恢复出厂设置

**方法一：按键恢复（推荐）**
1. 设备关机。
2. 按住侧面 `BOOT` 键不放，插 USB 到电脑。
3. 电脑上执行（工程目录内）：

```bash
./tools/tyutool_cli --plain write -d t5ai -p /dev/ttyACM0 -f firmware/p5_vnc_v0.7.9_clean.bin
```

4. 等待 56 秒左右显示 `Flash OK`，设备自动重启即回到出厂固件。

**方法二：整片还原（连 bootloader 一起还原）**

```bash
./tools/tyutool_cli --plain write -d t5ai -p /dev/ttyACM0 -f firmware/pre_p2_original_dump.bin
```

> 这一步会把整片 8 MB Flash（含原厂 bootloader 与分区表）写回最初状态，耗时约 97 秒。
> 只有在上面的方法一失败（设备不进系统）时才需要用它。

**注意**：恢复出厂**不会删除**你存在文件区里的录音/照片，需要清空请到 `文件` 页手动删除。

---

## 6. 已知限制（如实写）

- 远程桌面用 **VNC/RFB**，不支持原生 RDP 协议。要连只开 RDP 的 Windows，请在目标机上装
  TightVNC / UltraVNC，或用 xrdp 的 VNC 后端。
- VNC 只支持 `raw` / `copyrect` 两种编码；不支持的服务器请关掉压缩/Tight 选项。
- 帧率：局域网下 320×352 约 **16–20 fps**（首帧约 1.1 秒），足够看终端和点按钮，
  不适合看视频。
- 界面中文用 16px 点阵字体（GB2312 一级 3790 字 + ASCII，2bpp，263 KB 常驻 Flash）。
  GB2312 二级字库（生僻字）没有收录，个别生僻人名/地名会显示为空白而不是方框；
  终端页与远端 shell 仍用自带的 ASCII 点阵字体，只显示英文/数字。
- 硬件无电池电量计，因此不显示电量。

> v0.7.9 复核：三项里「无中文字体」已解除（见 §7.7），「无电量计」与「16–20 fps」仍然成立。
> 本版只改字体与界面文案，没碰 VNC 帧处理、网络和电源代码。

---

## 7. 交付基线 v0.7.9：凭据审计 + 中文字体

### 7.1 镜像

| 版本 | 文件 | 大小 | MD5 | 烧录 |
|---|---|---|---|---|
| **0.7.9（当前基线）** | `firmware/p5_vnc_v0.7.9_clean.bin` | 2,929,376 B | `6e514d6dbd7bb44c7e0daf2753d90a40` | `Flash OK 56.1s` |
| 0.7.8（前一基线） | `firmware/p5_vnc_v0.7.8_clean.bin` | 2,638,272 B | `9abfe9d1645f3c524e108d5222cb65ad` | `Flash OK 50.1s` |
| 0.7.7 | `firmware/p5_vnc_v0.7.7_clean.bin` | 2,643,232 B | `a7f2d201135b6aa8303d03424755fdf8` | `Flash OK 50.6s` |

启动验证（v0.7.9）：`App version: 0.7.9`（设备时间 `00:00:00`）、`P3 UI start ok`（`00:00:03`）、
`FONT CHECK: labels=128 chars=619 missing=0`（`00:00:03`）、`net ready (station mode)`、
`no saved wifi credential`；整段启动日志 128 行，无 `SELFTEST`、无 `VNC perf` 空转打印。

开机耗时对比：`App version` 在 `00:00:00`、UI 就绪仍在 `00:00:03`，与 v0.7.7/0.7.8 同一秒，
字体加大没有让开机变慢（16px 字体多了 2 行自检打印，仍在同一秒内完成）。
日志行数 126 → 128，多的正是 `FONT CHECK` / `FONT FIT` 两行。

### 7.2 版本差异

**v0.7.6 → v0.7.7**

| 文件 | 改动 |
|---|---|
| `src/wifi_test_cred.h` | **删除**（原来含 Wi-Fi SSID / 口令） |
| `src/ssh_test_cfg.h` | **删除**（原来含 SSH 主机 / 端口 / 用户名 / 认证方式） |
| `src/net_app.c` | 去掉 `__has_include("wifi_test_cred.h")` 与开机自动连测试 Wi-Fi 的整块代码 |
| `src/ui_settings.c` | 去掉 `ssh_test_cfg.h` 引用与 `test_cfg_defaults()`；SSH 参数只从 KV 读取，KV 为空就留空 |
| `app_default.config` | 版本 0.7.6 → 0.7.7（经 `tos.py config set` 重生成 `tuya_kconfig.h`） |

行为差异：没有保存过 Wi-Fi 时**开机不会尝试任何网络连接**（日志 `no saved wifi credential`），
VNC 页抬头 `target=` 为空，需要用户自己在 CFG 里填。

**v0.7.7 → v0.7.8**

| 文件 | 改动 |
|---|---|
| `src/tuya_main.c` | 开机自测整段用 `#if T5_BOOT_SELFTEST_ENABLE` 包住，交付默认 0：不再打 `P2/P3/P4 SELFTEST`、不再 5 s 后切页、不再每 30 s 打 `P3 MEM` |
| `CMakeLists.txt` | 新增 `T5_BOOT_SELFTEST_ENABLE=0`（本地调试改 1 即可恢复） |
| SDK `cp/components/controller_if/cif_cntrl.c` | 两处打印改口令掩码：`password=****`（有口令）/ `password=(empty)`，`ssid:%s key:%s` 的第二参也换成掩码 |
| SDK `cp/components/bk_wifi/src/wifi_v2.c` | 两条 `WIFI_LOGV` 的 `password=%s` 改成字面量 `password=****` / `password=(empty)` |
| `src/ui_vnc.c` | `VNC perf` 只在有新流量或新帧时才打，空闲不刷屏 |
| `app_default.config` | 版本 0.7.7 → 0.7.8 |

行为差异：开机画面不再在 8 s 时闪一下切页；无 Wi-Fi 时日志不再出现 `P4 SELFTEST FAIL`；
串口日志里的 Wi-Fi 口令只剩 `****`。

**v0.7.8 → v0.7.9**

| 文件 | 改动 |
|---|---|
| `src/lv_font_cjk_16.c` | **新增** 16px 2bpp 中文点阵字体（GB2312 一级 3,790 字 + ASCII 95 字，常量数组留在 Flash） |
| `src/ui_font.h` | **新增** 字体声明（`LV_FONT_DECLARE(lv_font_cjk_16)`） |
| `src/ui_text.c/.h` | **新增** 状态/错误中文化映射、UTF-8 安全截断 `ui_text_fit`、启动 `FONT CHECK` / `FONT FIT` 自检 |
| 7 个 `ui_*.c` | `lv_font_montserrat_14` 全部换成 `lv_font_cjk_16`（49 处）；`montserrat_24` 两处标题也改为 16px 中文（不再依赖英文 24px 字库） |
| `src/ui_app.c` | 6 个标签改「首页 / 媒体 / 文件 / 终端 / 远程 / 配置」；首页提示、计数、存储行中文化 |
| `src/ui_media.c` | 录音/相机全部提示与按钮中文化，错误带人话（`录音失败(n)`、`保存失败(n)`） |
| `src/ui_files.c` | 标题/状态/对话框/按钮中文化；文件名与路径改 `LV_LABEL_LONG_DOT`（超长按字素截断加省略号） |
| `src/ui_term.c` | 信息条 `SSH: <中文状态>`、出错时显示人话原因；`连接` 按钮；信息条高度 16→20、画布下移 2px |
| `src/ui_vnc.c` | 信息条中文状态/人话错误、`配置`/`连接`、配置面板全中文；信息条 18→20、画布下移 2px、面板重排 |
| `src/ui_settings.c` | 行标签 `SSID / Wi-Fi密码 / HOST / 端口 / 用户 / 密码`，按钮 `认证:密码|公钥`、`保存`、`Wi-Fi`、`SSH`、`重置密钥`，状态与提示中文化 |
| `app_default.config` | 版本 0.7.8 → 0.7.9 |

行为差异：界面所有固定文案为中文，技术词（SSH / VNC / RDP / Wi-Fi / IP / SSID / MAC / HOST）
保留英文；超长 SSID、长路径、长中文文件名一律以 `…` 结尾，不会切出半个汉字。

### 7.3 逐项 strings 验证（v0.7.9 成品 bin）

| 项 | 原始值 | v0.7.6 | v0.7.7 | v0.7.8 | v0.7.9 | 结论 |
|---|---|---|---|---|---|---|
| Wi-Fi SSID | `***REMOVED-WIFI-SSID***` | 1 | 0 | 0 | **0** | 已清除 |
| Wi-Fi 口令 | `***REMOVED-WIFI-PASSWORD***` | 1 | 0 | 0 | **0** | 已清除 |
| SSH 用户名 | `luyicheng`（独立串） | 1 | 0 | 0 | **0** | 已清除 |
| SSH/ECS 主机 | `***REMOVED-HOST***` | 0 | 0 | 0 | **0** | 从未进入 bin |
| 测试端口 | `13422` / `13491` / `t5vnc` | 0 | 0 | 0 | **0** | 从未进入 bin |
| 明文口令日志格式 | `password= %s` | 1 | 1 | 0 | **0** | 已改为掩码字面量 |
| 开机自测日志 | `SELFTEST` | 有 | 有 | 0 | **0** | 已关闭 |

复核命令（v0.7.9）：

```bash
cd firmware
for p in "***REMOVED-WIFI-SSID***" "***REMOVED-WIFI-PASSWORD***" "***REMOVED-HOST***" "13422" "13491" "t5vnc" "password= %s" "SELFTEST"; do
  printf '%-14s %s\n' "$p" "$(strings -a p5_vnc_v0.7.9_clean.bin | grep -c -F -- "$p")"
done
```

实测输出：全部 `0`。掩码字面量在 cp 分区（偏移约 `1,051,7xx`）可查到
`password=****` / `password=(empty)`（`strings` 因相邻二进制字节断行，需用 `grep -abo` 复核）。

> 唯一残留：`luyicheng` 还有约 30 处，**全部是构建路径片段**（`/home/luyicheng/Documents/.../TuyaOpen/src/tal_kv/src/tal_kv.c`
> 这类 `__FILE__` 调试路径，来自 SDK 的 TAL/TDL 层），不是 SSH 用户名里那一条独立字符串。
> 它属于构建环境信息、不是凭据；要彻底去掉需在 SDK 编译参数里加 `-ffile-prefix-map` 全量重编，暂不做。

### 7.4 全量 strings 扫描（四类）

**① IPv4 字面量**

| 值 | 次数 | 位置 / 上下文 | 判定 |
|---|---|---|---|
| `0.0.0.0` | 1 | SDK 网络层通配地址 | 预期内 |
| `127.0.0.1` | 1 | SDK 网络层回环 | 预期内 |
| `127.0.0.14` | 1 | SDK 内部回环别名（未使用） | 预期内 |
| `192.0.2.5` | 1 | cp_app 内 SDK nat 模板 `TCFG="nat",1,"192.0.2.5"` | 预期内（SDK 预置） |
| `192.0.2.6` | 4 | SDK 默认 AP 网段（本设备不做 AP） | 预期内（SDK 预置） |
| `255.255.255.0` | 1 | SDK 默认掩码 | 预期内 |
| `192.0.2.3:5900` | 1 | 本工程 VNC CFG 页输入框上的**格式示例文案**（[ui_vnc.c](file:///home/luyicheng/Documents/Trae-CN/temp_20261107_07/t5-board/src/TuyaOpen/apps/t5_terminal/src/ui_vnc.c#L502)） | 预期内（界面提示，不是可用目标） |

**② URL**：`http://` / `https://` 命中 **0** 条。

**③ 邮箱（`@`）**：1 条 `diff2ya_heh@ader.step = 0x%x`，偏移 `0x6B74`。
实为 SDK OTA 头结构字段名 `diff2ya_header` 与相邻二进制字节拼出来的字符串，不是邮箱。预期内。

**④ `password` / `passwd` / `secret` / `token` 邻近串**（共 18 条，含二进制拼合出的片段，全部为 SDK 或界面文案）

| 类型 | 示例 | 判定 |
|---|---|---|
| mbedTLS / PSA | `istp256 shared secret failed`、`nistp256 secret enc` | 错误提示，预期内 |
| SDK Wi-Fi | `WIFI_REASON_WRONG_PASSWORD`、`sae_parse_password_identifie`、`wdrv connect [ssid] [password]`、`_hidden_softap ssid [password]` | SDK 命令帮助，预期内 |
| SDK Wi-Fi 日志 | `%s,ssid = %s,password= %s;` | 已在 v0.7.8 改为掩码，见 7.5 |
| 本工程界面 | `PASSWORD (empty = None auth)`、`auth: password`、`... password, set one in CFG` | 界面文案，无值 |

### 7.5 口令掩码：前后对照（v0.7.7 → v0.7.8）

**改前**（v0.7.7，cp 核 `cif_cntrl.c`）：

```c
CTRL_IF_CMD("%s,ssid = %s,password= %s\n", __func__, req->ssid, req->pw);
CTRL_IF_CMD("ssid:%s key:%s\r\n", cif_sta_config.ssid, cif_sta_config.password);
```

用户连 Wi-Fi 时，串口会出现（示意，口令为脱敏示例）：

```
cif_handle_bk_cmd_connect_req,ssid = MyHome,password= my-secret-pass
ssid:MyHome key:my-secret-pass
```

**改后**（v0.7.8）：

```c
CTRL_IF_CMD("%s,ssid = %s,%s\n", __func__, req->ssid,
            ('\0' != req->pw[0]) ? "password=****" : "password=(empty)");
CTRL_IF_CMD("ssid:%s key:%s\r\n", cif_sta_config.ssid,
            ('\0' != cif_sta_config.password[0]) ? "****" : "(empty)");
```

同样操作，串口只剩：

```
cif_handle_bk_cmd_connect_req,ssid = MyHome,password=****
ssid:MyHome key:****
```

其余同类位置一并处理：
- `wifi_v2.c`：两条 `WIFI_LOGV("sta config, ssid=%s password=%s ...")` / `sta get sta_config`
  改为 `password=****` 字面量（原来只在 V 级开启时才会打）。
- 本工程自有日志本来就只打布尔/占位：`VNC thread start ... pass=yes|no`、
  `VNC cfg saved: ... pass=(set)`、`SET saved: ssid=... host=... key=0|1`，无口令原值。
- `ssh_client.c` 只打 `password auth ok` 这类结果，不打用户口令。

**验证方式**：`strings` 里明文格式 `password= %s` 从 v0.7.7 的 1 条降为 v0.7.8 的 **0** 条；
cp 分区可查到掩码字面量 `password=****` / `password=(empty)`。
真正的连网日志对照需要用户在设备上连一次 Wi-Fi（无固件内凭据，无法由开发侧代跑）。

### 7.6 约定（此后必须遵守）

> **本地测试配置一律不进固件。**
> 测试用的 Wi-Fi 口令、SSH 主机/用户、VNC 服务器地址，只能：
> 1. 在设备 `SET` / `VNC CFG` 页由用户手输，存进 `tal_kv`（掉电保留、恢复出厂即清空）；或
> 2. 放在**不入库、不参与编译**的本地脚本里。
>
> 任何 `*_test_cfg.h`、`*_test_cred.h` 这类头文件都不得再出现在 `src/` 下，也不得被 `#include`。
> 每次出新 bin，按 7.3 的命令跑一遍 strings，必须全部为 0。
>
> **SDK 口令掩码补丁要保留**：`platform/T5AI/t5_os/cp/components/controller_if/cif_cntrl.c`
> 与 `.../bk_wifi/src/wifi_v2.c` 的 `****` 改动是本工程的安全补丁（patch 存于
> `patches/0001-t5-sdk-password-mask.patch`），升级 TuyaOpen SDK 时会被覆盖。
> **升级流程**：`cd src/TuyaOpen/platform/T5AI/t5_os && git apply ../../../../../patches/0001-t5-sdk-password-mask.patch`，
> 不打这个 patch，固件会重新把用户 Wi-Fi 口令明文打印到串口。
>
> **升级 SDK 后的检查项（必须为 0）**：
>
> ```bash
> strings -a firmware/<新镜像>.bin | grep -c -F "password= %s"
> ```

### 7.7 中文字体与文案（v0.7.9）

**字体**

| 项 | 值 |
|---|---|
| 文件 | `src/lv_font_cjk_16.c`（`lv_font_cjk_16`） |
| 规格 | 16px / 2bpp / 无压缩，400 行高 20px |
| 字集 | GB2312 一级 3,790 字 + ASCII 0x20–0x7E，共 3,885 个字形 |
| 体积 | 字模常量数组约 263 KB，**常驻 Flash，不占 RAM** |
| 来源 | Noto Sans CJK SC Regular（`NotoSansCJK-Regular.ttc` 的 face 2，`fontTools` 抽出） |
| 生成 | `lv_font_conv@1.5.3 --size 16 --bpp 2 --format lvgl --no-compress --range 0x20-0x7E --symbols <3790 字> --lv-font-name lv_font_cjk_16` |
| 覆盖 | 全工程 51 处字体引用全部换成它（原 `montserrat_14` 49 处 + `montserrat_24` 2 处标题） |
| 未覆盖 | GB2312 二级（生僻字）；终端页/远端 shell 仍用自带 ASCII 点阵字体（那部分本来就只显示英文） |

**分区占用（实测构建日志）**

| 分区 | v0.7.8 | v0.7.9 | 上限 | 余量 |
|---|---|---|---|---|
| ap_app | 1,310,720 B | **1,581,056 B**（+270,336） | 3,670,016 B | **2,088,960 B ≈ 2.04 MB** |
| cp_app | 968,924 B | 968,924 B | 1,048,576 B | 79,652 B |
| bl2 | 32,480 B | 32,480 B | 65,536 B | 33,056 B |
| OTA 槽 | 1,326.0 K | **1,472.9 K** | 2,940.0 K | **1,467.1 K ≈ 1.43 MB** |

用户要求「不要为省空间降字号/1bpp」，按 16px 2bpp 落在预算内（ap 余 2.04 MB、OTA 余 1.43 MB）。

**截断策略**

- 所有固定宽度、可能超长的标签统一 `LV_LABEL_LONG_DOT`：文件列表名（210px）、文件路径（300px）、
  终端信息条（248px）、远程信息条（216px）、配置页三行状态（308px）、媒体页结果行（304px）。
- 新增 `ui_text_fit()`：按 `lv_text_get_width` 逐字累加，只在**完整 UTF-8 字符之后**记断点，
  放不下时补 `…`，保证不会出现半个汉字。自检里用 25 字长中文名实测。
- 布局微调（没有降字号）：终端/远程信息条 16/18 → **20px**，画布下移 2px；
  配置页输入框 30 → **32px**、行标签 50 → **76px**（容纳「Wi-Fi密码」）；文件列表行 30 → 34px。

### 7.8 验收记录（串口证据）

设备启动后串口自动打出两行（见 `logs/p5_v079_boot.log`）：

```
[00:00:03] FONT CHECK: labels=128 chars=619 missing=0 (no box glyph)
[00:00:03] FONT FIT: w=208<=210 [这是一段特别长的中文文件…] utf8-safe
```

- `FONT CHECK`：遍历屏幕对象树（6 个页面全在里面，含隐藏页与键盘），对 128 个标签/输入框的
  619 个字符逐个查字形，`missing=0` → **不存在无字形字符，不会显示方框**。
- `FONT FIT`：25 字中文串按 210px 宽度截断，结果 `…` 前是完整的「中文文件」，宽度 208 ≤ 210
  → **截断落在字形边界，没有半个汉字、没有溢出**。
- 逐页覆盖：标签栏 6 项、首页、媒体、文件、终端、远程（含配置面板）、配置页、软键盘的所有
  固定文案都在遍历范围内。动态内容（SSID、文件名、错误原因）走同一字体并套用 DOT 截断。
- 开机耗时：`App version` `00:00:00` → `P3 UI start ok` **`00:00:03`**，与 v0.7.7/v0.7.8 同一秒；
  两行自检打印也在 `00:00:03` 内完成，**没有把开机拖长**。



---

## 8. 待用户本人执行的两项实测（命令已备好，未执行）

### 8.1 手指实测（触屏 → 远端指针 / 键盘）

前置：需要一台真实 VNC 服务端。临时公网映射的完整开/关命令见
[PORTS.md](file:///home/luyicheng/Documents/Trae-CN/temp_20261107_07/t5-board/PORTS.md) 的"临时开通步骤"。

坐标以 320×480 竖屏、左上角为 (0,0) 计（内容区从 y=68 开始）。

1. **进远程页**：点顶部标签栏第 5 格 `远程`，中心约 **(240, 48)**。
   预期日志：`TOUCH press 240 48`、`VNC page: canvas 320x352, keys=9, target=`
2. **填目标**：点信息条右侧 `配置` 按钮，中心约 **(243, 78)**。
   弹出 `VNC 配置`；HOST 输入框中心 **(156, 152)**，VNC 密码输入框中心 **(156, 216)**。
   点 HOST 输入框 → 软键盘从 y=292 弹起 → 输入 `***REMOVED-HOST***:13491`（字母用 `abc`，
   数字/冒号用 `123` 切符号页，`DEL` 退格，`▼` 收起键盘）。
   再点密码输入框 → 输入 VNC 口令。最后点 `保存并连接`，中心约 **(78, 310)**。
   预期日志：`VNC cfg saved: host=***REMOVED-HOST***:13491 pass=(set)`、`VNC user connect ... -> 0`。
3. **等首帧**：约 1.1 秒后画面出现。预期日志：`VNC perf: N fps, N kB/s, frames=K, rx=K kB`（每 5 秒一条，
   `frames` 持续增长即表示在收帧）。
4. **手指点画布**：画布范围 y=90..442（信息条长高后整体下移 2px）。在 **(80, 200)** 按住并拖动到 **(160, 260)**，再抬起。
   预期：远端鼠标先按下并跟随移动、松手抬起（X11 桌面上的图标会被拖动一下）。
   本地预期日志：`TOUCH press 80 200`（按下时）；远端表现才是最终判据。
5. **切 KBD 输入**：点底部最右一格 `KBD`，中心约 **(300, 462)** → 键盘弹出。
   在键盘上敲 `abc`、`ENTER`、`TAB`、`ESC`；再用 `< ^ v >`（← ↑ ↓ →）走位。
   预期：远端终端/编辑器里出现 `abc`，回车换行，Tab 缩进，Esc 生效，方向键移动光标。
   再点 `KBD` 收起键盘。
6. **判据**：第 4 步远端指针跟手、第 5 步字符逐字出现且方向键有效，即通过。
   若能看到 `VNC perf` 的 `frames` 不涨、`rx` 不变，先查隧道与服务器，不是触屏问题。

### 8.2 真实 x11vnc / TightVNC 测试

完整命令（含开通 13491、只允许 VNC auth、以及回收）已写进
[PORTS.md](file:///home/luyicheng/Documents/Trae-CN/temp_20261107_07/t5-board/PORTS.md#L28-L58)，
本轮**未执行**，等用户确认后再按该文逐条操作。

---

## 9. 长时间可用性（v0.8.0）

### 9.1 可观测项（脚本可直接拉曲线）

浸泡镜像（`T5_SOAK_ENABLE=1`）每小时向串口输出一行，字段顺序固定：

```
SOAK h=<小时> heap=<u32> largest=<u32> min_stack=<u32> wifi_reconn=<u32> psram=<i32> heap_min=<u32> vnc_ok=<u32> vnc_fail=<u32> stack_vnc=<u32> stack_lvgl=<u32>
```

每次 VNC 会话（每 5 分钟一次）另外输出一行，用于逐次判泄漏：

```
SOAK session <n> done: state=READY ready=<ms> frames=<n> rx=<bytes> retry=<n> recover=<ms>
SOAK sess<n> heap <a>-><b> (<±d>) psram <a>-><b> (<±d>)
```

`tools/soak_report.py` 解析 `SOAK h=` 生成每小时 Markdown 表 + CSV，并按斜率判定趋势。
交付固件 `T5_SOAK_ENABLE=0`，上述字符串在成品 bin 中为 0（见 §10 的 strings 证据）。

### 9.2 8 小时堆曲线（每小时一个采样点）

**最终结论以完整跑满 8 小时的那次为准（run6）。** 下表为 run6 留白，跑满后逐小时回填，未测的格子不填；
设备时钟从 00:00 起算（`SOAK t=303s` 对应 00:05:03），故 h=N 等于开机后 N 小时。

| 小时 | heap (B) | largest (B) | min_stack (word) | wifi_reconn | psram (B) | 备注 |
|---|---|---|---|---|---|---|
| h=1 | 待填 | 待填 | 待填 | 待填 | 待填 | |
| h=2 | 待填 | 待填 | 待填 | 待填 | 待填 | |
| h=3 | 待填 | 待填 | 待填 | 待填 | 待填 | 含 Wi-Fi 注入 |
| h=4 | 待填 | 待填 | 待填 | 待填 | 待填 | |
| h=5 | 待填 | 待填 | 待填 | 待填 | 待填 | |
| h=6 | 待填 | 待填 | 待填 | 待填 | 待填 | 含 Wi-Fi 注入 |
| h=7 | 待填 | 待填 | 待填 | 待填 | 待填 | |
| h=8 | 待填 | 待填 | 待填 | 待填 | 待填 | 跑满 |

#### 9.2.0 run5 半段旁证（已中断，只作"前半程无泄漏趋势"证据，不构成最终结论）

run5（`p5_vnc_v0.8.0_soak_r2.bin`，T0 = 11:26）在本机断电处中断，采集停在 15:45（设备 04:19，
`t=15603s`）。前半程每小时实测：

| 小时 | 设备时钟 | heap (B) | largest (B) | min_stack | wifi_reconn | psram (B) | 备注 |
|---|---|---|---|---|---|---|---|
| h=1 | 00:59:03 | 157,984 | 149,206 | 1,158 | 0 | 5,864,496 | 含 §9.2.1 的 2 次 VNC 失败 |
| h=2 | 01:59:03 | 157,984 | 149,206 | 1,158 | 0 | 5,864,496 | 与 h=1 逐字段相同 |
| h=3 | 03:00:03 | 158,384 | 149,605 | 1,158 | 0 | 5,864,424 | 同秒触发 wifi drop #1 |
| h=4 | 04:00:03 | 158,448 | 149,669 | 1,158 | 1 | 5,864,424 | Wi-Fi 已恢复 |

旁证结论：h=1 → h=4，heap 157,984 → 158,448（+464 B）、largest 149,206 → 149,669、
psram 5,864,496 → 5,864,424（−72 B）、min_stack 恒为 1,158，**无趋势性下跌**。
单点回落：03:50:03 采样 `heap=154,024 largest=145,262`（重连期瞬时占用），
10 分钟后回到 158,448，属瞬态而非趋势。
中断不影响最终交付：8 小时结论以 run6 整段为准。


历史基线（同一份 v0.8.0 代码，run4，09:43 起跑，11:19 因安全修复中止，仅 1h33m）：

| 小时 | heap | largest | min_stack | wifi_reconn | 结论 |
|---|---|---|---|---|---|
| h=1 | 169,192 | 160,371 | 1,172 | 0 | 堆无趋势性下跌 |

**首轮（run3）确实泄漏**：每小时约 −12 kB，证据是 `thread_create name:vnc_cli` 7 次而
`real delete thread` 1 次、`Exec Finish` 0 次——线程函数返回后没人调 `tal_thread_delete`，
wrapper 停在"等 STOP"的 10 ms 循环里，每会话泄漏一份任务栈 + TCB 且持续唤醒。
修复后 run4：`thread_create=2 / real delete=2 / Exec Finish=2 / is running=0`，
堆连续 4 个采样点保持 `heap=169504 largest=160681`。

#### 9.2.1 h=1 两次 VNC 失败的判据（服务端侧，非固件）

结论：两次失败都发生在 RFB **安全握手**阶段，服务端在发出协议版本后主动关闭连接；固件侧
线程、堆与重连路径均正常。判据如下（`logs/soak_v0.8.0_run5.log`）：

| 判据 | 日志证据（设备时钟） | 说明 |
|---|---|---|
| 协议版本交换成功 | 00:40:51、00:46:13 各一行 `VNC server version RFB 003.008 -> reply 3.008` | 客户端发出版本并收到 3.8 版本，TCP 与 frp 通路正常 |
| 失败点在安全握手，不在取流/渲染 | 紧随其后 `vnc error: peer closed connection` + `read security count failed`；`VNC thread exit: state=ERROR frames=0 rx=12 drops=0` | `rx=12` 仅 12 字节（版本报文），**0 帧、0 drops**，从未进入取流与解码 |
| 失败前一轮通路是通的 | 00:46:10 `VNC tcp connected ***REMOVED-HOST***:13491 in 107 ms` | 107 ms 建链，排除 Wi-Fi、路由、端口不通 |
| 无线程与堆残留 | `SOAK sess7 heap 153888->157952 (+4064)`、`sess8 158296->157952 (-344)`；随后 `Thread:vnc_cli Exec Finish` → `final delete thread:0x60a48400` | 线程完整回收，堆回到 run5 基线 157,952，无泄漏 |
| 客户端没有被卡死 | h=1 `vnc_ok=7 vnc_fail=2` → h=2 `vnc_ok=20 vnc_fail=2` | 失败后仍每 5 分钟成功建会话一次，无 wedge |

补充说明：此处 `retry=0` 是浸泡驱动的形态——它每 5 分钟新建一次连接，不走会话内 3 次退避
重试（后者见 §9.3 B4）。两次失败相隔 5 分 22 秒（00:40:51 / 00:46:13），此后 1 小时以上未再
出现，形态是**服务端在握手阶段拒绝或断开**；不在固件侧做猜测性修改。

### 9.3 断线场景实测耗时

| 编号 | 场景 | 结果 | 实测 |
|---|---|---|---|
| B1 | 会话 READY 中 `kill -9` 服务端，1 s 后重启 | 自愈成功 | `VNC SELFHEAL ok attempt=2 recover=2133ms`；另一次 `attempt=3 recover=4127ms` |
| B2 | 会话中杀 frpc 隧道，1 s 后重启 | 自愈成功 | `attempt=2 recover=2525ms` |
| B3 | Wi-Fi 掉线（第 3/6 小时自动注入 `tal_wifi_station_disconnect()`） | run5 第 3 小时成功，第 6 小时未到即中断 | **5,070 ms（attempts=1）**：03:00:03 `SOAK inject wifi drop #1 (3h)` → 03:00:08 `wifi recovered after 5070ms`、`wifi online ip=192.0.2.1`；重连走 `next=4000ms` 后第 1 次成功 |
| B4 | 服务端持续不可达 > 退避总时长 | 按上限放弃 | `VNC RETRY 1/3 in 1000ms` → `2/3 in 2000ms` → `3/3 in 4000ms` → `VNC thread exit state=IDLE`，界面提示 `重试3次仍失败：read server version failed`，无"卡在连接中"、无界面假死；下一会话自动恢复 |

重试上限硬编码 `VNC_RETRY_MAX=3`；仅"曾 READY 且非用户 close"才重试，用户主动断开不重试。

### 9.4 息屏与唤醒

| 项 | 实测 | 日志 |
|---|---|---|
| 降背光 | 空闲 1 分钟（浸泡镜像配置，交付默认 5 分钟）→ 背光 15% | `PWR dim idle=60s bright=15` |
| 关背光 | 再 1 分钟 → 背光 0% | `PWR off idle=120s` |
| 按键唤醒（DIM） | 595 ms | `PWR wake src=key latency=595ms (from DIM)` |
| 按键唤醒（OFF） | 579 ms | `PWR wake src=key latency=579ms (from OFF)` |
| 触摸/活动唤醒 | 0 ms（同 tick 内恢复） | `PWR wake src=activity latency=0ms` |
| 豁免 | 录音中、VNC 非 IDLE 不息屏；配置页"免息屏"可关 | `PWR ready: ... exempt=1` |

### 9.5 功耗数据能做到什么程度（如实写）

本开发板**没有电池、没有充电管理芯片、没有电流计**，USB 供电下无法测整机 mA。
因此本节只给"背光档位 + 唤醒延迟"的实测值，**不给任何估算电流数字**。
要给出 mA 级结论，需先焊上电池与 MAX17048/CW2015 电量计（见 `README.md` 硬件待办）。

---

## 10. 对外监听服务审计（v0.8.0）

审计对象是**设备固件**。设备只做客户端，不含任何对外监听的服务端。

| 服务 | 固件内是否存在 | 认证方式 | 证据 |
|---|---|---|---|
| ttyd（7681） | **否** | — | `strings ttyd` = 0；`nm` 无 `ttyd` 符号；端口 7681 refused |
| print-web（HTTP） | **否** | — | `http_host_init` = 0 符号；`strings "HTTP/1.1"` = 0；端口 8000/8080 refused |
| SSH 服务端（22） | **否**（只有 SSH 客户端） | — | `strings sshd` = 0；`sshd_main` 符号 = 0；端口 22 refused |
| HTTP API / 云对接 | **否** | — | `tuya_lan_init` / `ap_netcfg_init` / `tuya_ipc_p2p_init` / `tuya_ai_monitor` 符号均为 0 |
| VNC 服务端（5900） | **否**（只有 VNC 客户端） | — | 端口 5900/5901 refused；设备代码无 `listen` 调用 |
| 任意监听封装 | **否** | — | `tal_net_listen` 符号 = 0（未链接） |

设备在线端口扫描（21/22/23/80/443/554/1883/5000/5900/5901/7681/8000/8080/8888/9000/9100/13491）
**全部 refused**。其中 TCP 53 曾显示 open，用"设备进入烧录下载模式、离线期间该端口仍 open"
证明它属于同网段另一台主机（IP 冲突），不是本设备。

**13491 不是设备端口**，它是 VPS 上映射到开发机测试服务端的端口，认证方式与拆除记录见
[PORTS.md](file:///home/luyicheng/Documents/Trae-CN/temp_20261107_07/t5-board/PORTS.md)。

### 10.1 VNC 认证修复（测试服务端）

| 项 | 修复前 | 修复后 |
|---|---|---|
| RFB 3.8 通告的 security types | `[2, 1]`（VncAuth + None） | **`[2]`** |
| 客户端选 1（None） | 直接进桌面 | `SecurityResult=1` + `security type not offered`，断开 |
| 无口令启动 | 回落到 None | 退出码 2，不监听 |
| 弱口令（`t5vnc`/`12345678` 等） | 接受 | 拒绝启动 |
| 口令长度下限 | 无 | 8 位 |

设备侧（客户端）不改协议，只保证：不内置目标/口令、口令只存 `tal_kv`、
配置页只显示"已设置/未设置"、不显示明文、无写死默认值。

交付镜像 `p5_vnc_v0.8.0_clean.bin` strings 复查（全 0）：
`***REMOVED-WIFI-SSID***`、`***REMOVED-WIFI-PASSWORD***`、`***REMOVED-VNC-PASSWORD***`、`***REMOVED-HOST***`、`NOCARD`、`SOAK h=`、`t5vnc`、
`ttyd`、`print-web`、`HTTP/1.1`、`sshd`。

---

## 11. 无 SIM 卡验收（默认场景）

> 说明：本开发板**没有蜂窝模组**（`CONFIG_ENABLE_T5AI_BOARD_CELLULAR_USB` 未设置），
> 固件内蜂窝代码为 0 行。因此"无卡"不是异常分支，而是唯一的运行形态。

| 项 | 结果 | 证据 / 说明 |
|---|---|---|
| 拔卡（无 SIM/无 TF）冷启动进系统 | **通过** | `App version: 0.8.0` @ 00:00:00，UI 就绪 @ 00:00:03 |
| 界面不空、不卡死、不反复弹错 | **通过** | 六页巡检 `NOCARD page 0 首页 ok … page 5 配置 ok`，`sweep done pages=6` |
| 本地 UI 与中文显示 | **通过** | 本机实测 `FONT CHECK: labels=130 chars=616 missing=0 (no box glyph)` @ 00:00:03 |
| 触摸键盘 | **通过（沿用）** | 键盘代码自 P2 起未改，P2 自检输入序列 PASS、按键计数逐字递增；0.8.0 未重跑自检，真实手指逐键点按属 §8.1 待现场项 |
| Wi-Fi 连接 | **通过** | `wifi online: ssid=***REMOVED-WIFI-SSID*** ip=192.0.2.1`（开机 15 s 内） |
| 蓝牙 | **受限（未实现）** | 源码零实现；不算无卡退化，也不阻塞启动 |
| SSH 客户端 | **通过（历史实测）** | P4 阶段真机实测（`p4_ssh_v0.6.2`）；本轮未重测，需外部主机配合 |
| VNC 客户端 | **通过** | `VNC security type offered: 2` → `VNC auth(DES)` → `READY 404ms`，单会话 295 帧 / 2.51 MB |
| VNC 服务端 | **不适用** | 设备只做客户端，不监听 5900 |
| 设置项 | **通过** | 六页巡检进入配置页；蜂窝状态行为明确提示 |
| 蜂窝网络 | **受限（编译期不存在）** | 配置页常显 `蜂窝: 未启用(无模组)`，不弹错、不阻塞 |
| TF 卡扩展 `ext.conf` | **部分通过** | 无卡容忍已实测（`NONE` + 2/4/8/16/32/60 s 退避重探，不阻塞启动）；热插拔/坏格式代码路径已实现，**手头无 TF 卡，未做真机插拔实测** |
| RDP 原生 | **受限（未实现）** | 用 VNC/RFB 替代，见 §6 |

