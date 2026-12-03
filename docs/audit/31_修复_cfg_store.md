# 阶段 2-B 修复报告：`cfg_store` 配置存储公共层（凭据收口）

> 日期：2026-12-03
> 基线：`src/TuyaOpen/apps/t5_terminal/src/`（真实构建源），版本 0.13.0
> 范围：仅收口"凭据类"读写；普通设置留在原处（见 §5）
> 验证：`tos.py build` **BUILD SUCCESS**，未烧录 / 未占串口 / 未联网，**未真机验证**

---

## 1. 一句话结论

凭据读写从 **10 个文件、20 个直接 `tal_kv_*` 调用点** 收口到 `cfg_store` 的 5 个 API；
网关 token 的 `"********"` 落盘事故与 AI 配置索引错位事故均已修复，并从机制上让
"掩码字符串写回"变成**不可能**（两个写入口都拒绝全星号输入）。
`tal_kv_init` 现在全仓只有一个调用点且带 `static bool` 幂等保护。

---

## 2. 凭据读写点调研表

分类口径："凭据类"= 密码 / token / API key / 私钥 / 含口令的整串记录。
调用点坐标为改动前基线。

| # | 文件:行（基线） | KV key | 内容 | 收口后 API |
|---|---|---|---|---|
| 1 | `net_app.c:74` | — | `tal_kv_init(seed,key)` | `cfg_store_init()`（幂等） |
| 2 | `net_app.c:518` | `wifi_cfg` | Wi-Fi SSID + 口令 | `cfg_store_set_cred_if_changed()` |
| 3 | `net_app.c:544` | `wifi_cfg` | 同上（读） | `cfg_store_get_cred()` |
| 4 | `net_app.c:600` | `wifi_cfg` | 删除 Wi-Fi 凭据 | `cfg_store_set_cred(key,NULL,0)` |
| 5 | `gateway_client.c:153/176` | `gw_token` | 网关 token（读） | `cfg_store_get_cred()` |
| 6 | `gateway_client.c:192` | `gw_token` | 网关 token（写） | `cfg_store_set_cred_if_changed()` |
| 7 | `gateway_client.c:208` | `gw_token` | `gw_has_token()` 探测 | `cfg_store_get_cred()` |
| 8 | `llm_client.c:104/126` | `llm_key` | LLM API key（读） | `cfg_store_get_cred()` |
| 9 | `llm_client.c:162` | `llm_key` | LLM API key（写） | `cfg_store_set_cred_if_changed()` |
| 10 | `llm_client.c` `llm_has_key()` | `llm_key` | 探测 | `cfg_store_get_cred()` |
| 11 | `ui_settings.c:330` | `ssh_cfg` | SSH host/port/user/**密码**/use_key（读回填） | `cfg_store_get_cred()` |
| 12 | `ui_settings.c:537` | `ssh_cfg` | 同上（保存） | `cfg_store_set_cred_if_changed()` |
| 13 | `ui_settings.c:666` | `ssh_key_ec` | 重置 SSH 主机私钥（删除） | `cfg_store_set_cred(key,NULL,0)` |
| 14 | `ui_vnc.c:171/193` | `vnc_pass` | VNC/RDP 口令（读） | `cfg_store_get_cred()` |
| 15 | `ui_vnc.c:185/213` | `vnc_pass` | VNC 口令（写） | `cfg_store_set_cred_if_changed()` |
| 16 | `session_store.c:150` | `sess_list` | 会话表，**每条含自己的口令**（整串读） | `cfg_store_get_cred()` |
| 17 | `session_store.c:255` | `sess_list` | 同上（整串写） | `cfg_store_set_cred()` |
| 18 | `session_store.c:230` | `sess_list` | 空表删除 | `cfg_store_set_cred(key,NULL,0)` |
| 19 | `session_store.c:404` | `vnc_pass` | VNC 凭据兜底读 | `cfg_store_get_cred()` |
| 20 | `session_store.c:412` | `ssh_cfg` | SSH 凭据兜底读（含密码） | `cfg_store_get_cred()` |
| 21 | `key_app.c:206` | `ssh_key_ec` | SSH 主机私钥 PKCS#8 DER（二进制写） | `cfg_store_set_cred_if_changed()` |
| 22 | `key_app.c:222` | `ssh_key_ec` | 同上（二进制读） | `cfg_store_get_cred()` |
| 23 | `fs_app.c:147` | `vnc_pass` | ext.conf 首次写入 VNC 口令 | `cfg_store_get_cred()` 探测 + `cfg_store_set_cred()` |
| 24 | `tuya_main.c:75` | — | 启动期 KV 初始化 | `cfg_store_init()`（新增，先于 gw/net/key） |

合计 **24 个接管点**（其中 20 个原直接 `tal_kv_*`，4 个为幂等/删除/启动新增）。

---

## 3. API 清单（5 个，刻意保持小）

`src/TuyaOpen/apps/t5_terminal/src/cfg_store.h`

```c
int cfg_store_init(void);
int cfg_store_get_cred(const char *key, void *buf, size_t cap, size_t *out_len);
int cfg_store_set_cred(const char *key, const void *data, size_t len);
int cfg_store_set_cred_if_changed(const char *key, const void *data, size_t len);
const char *cfg_store_mask(const char *cred);
```

| API | 语义要点 |
|---|---|
| `cfg_store_init` | `static bool inited` 保护，`tal_kv_init` 全仓只调一次 |
| `cfg_store_get_cred` | 二进制安全；`buf=NULL` 探测长度；cap 不足返回 `NOSPACE` 并给所需长度；成功且有余量时补 `'\0'` |
| `cfg_store_set_cred` | 二进制安全；`len==0` = 删除；**拒绝全星号掩码** |
| `cfg_store_set_cred_if_changed` | 先读旧值比较，相同不写 flash；**拒绝全星号掩码** |
| `cfg_store_mask` | 非空返回固定 `"********"`，空返回 `""`；仅供标签/状态展示 |

返回码：`CFG_STORE_OK/NOT_FOUND/PARAM/MASK/NOSPACE/KV`。

---

## 4. 掩码铁律与两处事故修复

### 4.1 铁律（唯一口径）

> **读出的凭据只在展示时掩码；写回时若用户未修改则保持原值；绝不把掩码字符串写回 KV。**

落地为三层：

1. **机制层**：`cfg_store_set_cred` / `cfg_store_set_cred_if_changed` 都调用 `__is_mask()`，
   输入恰为 8 个 `*` 时返回 `CFG_STORE_ERR_MASK`，不落盘。即使 UI 再写错，也污染不了 KV。
2. **API 层**：推荐入口 `cfg_store_set_cred_if_changed`——UI 回填真值（控件 password
   模式显示圆点），用户没改 → 字节相同 → 不写。
3. **UI 约定**：输入框留空 = "保持原值"（`NULL`/空 token 不写），`cfg_store_mask()`
   只用于标签，不用于输入框回填。

### 4.2 事故一：网关 token `"********"` 被当真值落盘

- **原**（`ui_settings.c:845-848`）：
  ```c
  lv_textarea_set_text(s_gw_token_ta, "********");   /* 8 个星号进了输入框 */
  ```
  `gw_save_cb` / `gw_test_apply` 把输入框内容原样提交，`gw_cfg_save` 对非空 token 无条件
  `tal_kv_set` → 真 token 被静默替换为 `********`，之后网关全部 401。
- **新**：回填真值 `lv_textarea_set_text(s_gw_token_ta, token)`；该控件已
  `lv_textarea_set_password_mode(true)`，视觉仍是圆点。写入走
  `cfg_store_set_cred_if_changed`，未改不落盘；误传掩码则被 API 拒绝。
- **为什么不再发生**：字面 `"********"` 已从全部 UI 代码删除（grep 仅剩 cfg_store
  内部常量与注释）；即使复制粘贴旧写法，写入口也会返回 `ERR_MASK`。

### 4.3 事故二：AI 配置弹窗索引错位一格

- **原**（`ui_chat.c:206-207`）：
  ```c
  lv_textarea_set_text(lv_obj_get_child(panel, 1), host);   /* 服务地址填进 key 框 */
  lv_textarea_set_text(lv_obj_get_child(panel, 2), model);  /* 模型名填进服务框 */
  ```
  `cfg_save_cb` 按 child 1=key、2=host、3=model 取值，保存一次就把 KV 里的
  `llm_key` 写成旧服务地址、`llm_host` 写成旧模型名。
- **新**：严格对齐创建顺序
  ```c
  lv_textarea_set_text(lv_obj_get_child(panel, 2), host);
  lv_textarea_set_text(lv_obj_get_child(panel, 3), model);
  ```
  key 框（child 1）按掩码铁律**不回填**，占位文案"留空=不修改"，保存时空值不写。
- **为什么不再发生**：回填索引与取值索引现在都指向 host=child2 / model=child3；
  key 永不被当值回填，保存时 `llm_save_cfg` 空 key 走"保持原值"分支。

---

## 5. 普通设置：明确未收口（及理由）

按任务约束，本阶段不动普通设置，避免大改：

| 模块 | KV key | 性质 |
|---|---|---|
| `ui_power.c` | 亮度 / 息屏时长 / 免息屏 | 普通设置 |
| `ui_settings.c` | `bell_vol` 铃声音量档 | 普通设置 |
| `gateway_client.c` | `gw_host` 网关地址 | 服务地址，非凭据 |
| `llm_client.c` | `llm_host` / `llm_model` | 服务地址 / 模型名 |
| `ui_vnc.c` | `vnc_host` / `vnc_proto` | 目标地址 / 协议 |
| `ui_dl.c` | `dl_hist` 下载历史 | 普通状态 |
| `ui_note.c` | `note_who` 留言人 | 普通设置 |
| `family_note.c` / `ui_app.c` | `family_heard_last` 已听记账 | 普通状态 |
| `ebook.c` / `kitchen.c` / `sleepbox.c` | 阅读断点 / 菜谱 / 睡眠配置 | 普通设置 |
| `ssh_client.c` | `hostkey_<host>` 主机密钥指纹 | **TOFU 信任锚**，非密码 |
| `t5_http.c` | `gw_pin` / `llm_pin` / 天气 pin | **TOFU 信任锚**，阶段 2-A 已收口 |

说明：`hostkey_*` 与 TOFU 指纹虽与安全相关，但语义是"信任锚"而非"用户凭据"，
且已有 `t5_http` 统一层；本阶段不二次搬运。

---

## 6. KV 幂等保护（审计 17 号复核项）

`cfg_store.c`：

```c
static bool s_inited = false;

int cfg_store_init(void)
{
    if (s_inited) return CFG_STORE_OK;
    /* SDK 的 tal_kv_init 不幂等：重复调用会重新派生 seed/key、重建 mutex 并
     * 二次 lfs_mount，旧句柄泄漏；已落盘凭据在新密钥下不可读。 */
    rt = tal_kv_init(&(tal_kv_cfg_t){.seed = CFG_STORE_KV_SEED, .key = CFG_STORE_KV_KEY});
    ...
    s_inited = true;
}
```

- 原 `net_app.c:__net_app_kv_init()` 的 `s_kv_inited` + 直接 `tal_kv_init` 删除，改为调
  `cfg_store_init()`。
- `tuya_main.c` 在 `gw_client_init()` **之前**显式调用 `cfg_store_init()`，保证网关后台
  线程、`net_app`、`key_app` 读凭据前 KV 已就绪。
- 失败策略保持与原实现一致：不阻塞开机，但同样置 `s_inited=true`，不再重试。

---

## 7. 加密：保持现状，收口到一处

- 当前凭据落盘加密仍由 SDK `tal_kv` 内部完成（seed/key 派生自固件内置常量），
  **不引入新密钥方案**（安全决策，属用户/安全负责人）。
- 应用层不叠加 `des_ecb`：该模块只服务 VNC Auth 协议的 DES 挑战应答，不用于存储。
- `cfg_store.c` 内 `__cred_encode()` / `__cred_decode()` 是**全仓唯一的凭据编解码入口**，
  当前为恒等拷贝。头文件注释已写明：
  > 当前密钥派生自固件常量，能 dump flash 者可解（审计 11 号 P2），改进入口在此。
- 未来换算法 / 换 KDF / 换密钥来源，只需改这两个函数，调用方零改动。

---

## 8. 附带修正（同一根因，不改行为）

`key_app.c::__key_load()`：读取返回 `CFG_STORE_ERR_NOSPACE`（存储里有值但缓冲读不全）
时返回 `OPRT_COM_ERROR` 而非 `OPRT_NOT_FOUND`。原实现把"读失败"与"无密钥"压进同一
fallback，会静默重建并覆盖一把好钥（审计 03 号 P2）。此改动只影响异常分支，正常路径不变。

---

## 9. 镜像同步清单（绝对路径 cmp）

- 真实构建源：`/home/luyicheng/Documents/projects/t5-board/src/TuyaOpen/apps/t5_terminal/src/`
- 同步镜像：`/home/luyicheng/Documents/projects/t5-board/src/t5_terminal/`

镜像为平铺目录（源文件 + `CMakeLists.txt` + `app_default.config`）。本次同步：

```
checked=112 mismatches=0 extra=0
```

即：**110 个源文件（含新建 cfg_store.c/.h）+ 2 个构建配置 = 112 项，逐字节 cmp 全量零不一致，
镜像无多余文件**。

本次变更文件（构建源）：

```
cfg_store.c            新增
cfg_store.h            新增
fs_app.c
gateway_client.c
key_app.c
llm_client.c
net_app.c
session_store.c
tuya_main.c
ui_chat.c
ui_settings.c
ui_vnc.c
```

---

## 10. 编译结果

命令（串行、持锁）：

```
cd /home/luyicheng/Documents/projects/t5-board/src/TuyaOpen
source ./export.sh
cd apps/t5_terminal
flock /tmp/t5_build.lock ../../.venv/bin/python ../../tos.py build
```

结果：

```
====================[ BUILD SUCCESS ]===================
 Target : t5_terminal_QIO_0.13.0.bin
 Output : .../dist/t5_terminal_0.13.0
BUILD_RC=0
```

版本 `0.13.0` 未变（`app_default.config: CONFIG_PROJECT_VERSION="0.13.0"` 未改）。
逐文件替换过程中每步都单独编译，全部 SUCCESS。

---

## 11. 未真机验证声明

**本阶段全部结论仅到代码链路 + 编译通过。板子离线，未烧录、未运行、未做任何真机回归。**
以下行为均为静态推断，需真机确认：

1. 掩码回归：密码控件圆点渲染是否随 LVGL 主题正确显示（尤其 `s_gw_token_ta` 回填真值后）。
2. `cfg_store_get_cred` 的 `'\0'` 追加与 UTF-8 截断边界（凭据均为 ASCII，理论无风险）。
3. `session_store` 改用 2904B 静态缓冲后，会话表满 8 条边界行为。
4. `key_app` 读取私钥后，mbedTLS 解析对新缓冲的兼容性（DER 内容未变，应无影响）。
5. `tal_kv_init` 只调一次后，`fs_app` 的 ext.conf 时序（原靠开机 sleep 5s 等 KV）是否改善。

### 建议回归点（按优先级）

1. **保存网关 token 后重进设置页**：token 框应只显示圆点，点"测连"/"保存网关"后
   KV 中 token 不变（可对比 `gw_has_token` 与日志 token=kept）。
2. **AI 配置保存**：打开弹窗应为"服务地址框=当前 host、模型框=当前 model、key 框空"；
   直接保存后再打开，三值不互换；对话仍能成功。
3. **SSH 密码回显**：设置页保存 SSH 后重启，`load_ssh_cfg` 能回填 host/port/user/pass；
   会话页用该凭据连接成功。
4. **Wi-Fi**：保存后重启自动连接；`net_app_forget` 后重启不自动连。
5. **VNC**：设置页改口令后连接成功；RDP 会话走同一口令槽位仍可连。
6. **密钥重置**：确认弹窗后重启生成新公钥，旧公钥被拒。
7. **首启无 KV**：`key_app` 生成新钥并落盘，重启后指纹不变（`cfg_store` 幂等生效）。