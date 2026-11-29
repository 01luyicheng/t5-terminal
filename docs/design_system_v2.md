# T5 随身终端 · 组件化设计系统 v2（Design System v2）

> 定位：本文档回答用户的核心反馈——"系统很割裂，明显不是统一规划好再写的代码，而是缝缝补补的系统"。
> 交付三件事：**割裂现状证据清单**（§1）、**ui_ds 组件库 API 与三类页面模板**（§3/§4）、
> **14 页迁移计划与新功能骨架**（§5/§6）。只做设计，不落地功能代码；
> 组件给 API 签名与关键实现骨架，供后续按本文档逐段实现。
>
> 前置阅读：`src/TuyaOpen/apps/t5_terminal/src/ui_theme.h`（波 1 令牌，v2 的地基，保留）、
> `ui_notify.h`（全局事件层，不变）、`ui_app.h`（M1/M2 注册表机制，不变）。

---

## 1. 割裂现状证据清单

以下证据全部来自对 14 个应用页源码的逐页核对
（`ui_weather/ui_dl/ui_pomo/ui_memo/ui_ebook/ui_note/ui_sleep/ui_kitchen/ui_term/ui_vnc/ui_settings/ui_files/ui_media/ui_launcher`
的 create/on_show/on_hide），以及 wip 各波 SELF_REVIEW 的审查记录。

### 1.1 重复实现统计（同一件事写了 N 遍）

| 样板 | 拷贝份数 | 差异 |
|---|---|---|
| 按钮工厂 `btn_new`/`btn_make` | **16 份**（dl/pomo/memo/ebook/note/sleep/kitchen/files/media/settings/term/vnc/sessions/wifi/bt/launcher 各一） | wifi/bt **无按下态**；ebook/sessions 用字面量 `0x4b5f7d` 而非 `UI_COL_PRESSED`；note 无回调参数；wifi/bt 有 `ud` 参数其余没有；圆角有 6/8 两派 |
| 确认/输入弹窗 | **7 份**（memo/note/files/kitchen/pomo/settings/dl） | 见 1.3 表 |
| 列表构建（flex 列 + 行内删钮） | 4 份（memo/note/ebook/files）+ sessions 1 份 | 行高 34/38 两派、容器几何各不相同、行内按钮 40x26/无 |
| 空态文案 | 5 份（memo/note/ebook/files/dl） | 颜色/位置/文案结构各自手写 |
| 状态行/提示行 `status_set`/`hint_set`/`msg_set` | 6 份 | API 名不同、行位 y=24/350/358/374/380/390 各异 |
| 页头（标题行） | 每页手摆 | 标题 y=0/2/8/12 四种；`UI_COL_ACCENT`/`UI_COL_TEXT_HI` 混用 |

14 页 UI 代码共约 **9 900 行**，其中估计 **1 500~1 800 行是互相拷贝的样板**——这就是"缝缝补补"的实体。

### 1.2 逐页结构差异清单（证明"不是统一规划"）

页内容区统一为 320x412（y 相对内容区，下同）。

| 页 | 页头 | 返回键 | 列表 | 确认弹窗 | 空态 | 底部提示行 |
|---|---|---|---|---|---|---|
| ui_dl 下载 | 标题 y=8 | 右上 (252,0) **60x40** | 历史弹窗内行 34 | 历史弹窗：scrim **320x412** + 面板 300x296@(10,58) | "还没有下载历史" | 状态 y=140 + 三行说明 y=248 |
| ui_pomo 番茄钟 | 状态行兼页头 y=8 | 右上 (252,0) 60x40 | 无 | 放弃确认：面板 140 高，按钮 **120x40** | 无 | 无（状态行在顶） |
| ui_memo 备忘录 | 标题 y=2 + 容量头 | 右上 (252,0) 60x40 | (6,46) 308x214 行 34 | 删除确认：scrim **320x412** + 面板 300x150@(10,80)，按钮 **72x36/80x36**（触控不达标） | "暂无录音，点「录音」开始" | 状态 y=24；按钮行 y=296 3 键 96x40 |
| ui_ebook 电子书 | 标题 y=2 | **左上 "书库" (8,1) 52x24**（位置反、触控不达标） | (6,26) 308x326 行 34 | 无 | "暂无书籍" | hint y=350 + 库状态 y=358 |
| ui_note 留言机 | 三视图各自标题 y=2 | **列表内底部 (90,352) 140x44**（语义=回留言视图，非退页） | (6,46) 308x300 行 34 | 删除确认：同 memo 拷贝，按钮同款 36 高 | "暂无留言"（大按钮内双行） | 状态 y=24；3 视图 3 套提示 |
| ui_sleep 睡眠盒 | 标题 y=12 | 右上 (262,0) **50x40** | 无 | 无 | 无 | 状态 y=390 |
| ui_kitchen 厨房 | 标题 y=12 | 右上 (262,0) 50x40 | 无（3 列卡片） | 取消确认：面板 300x140@(10,120) 按钮 130x40 + **命名弹窗**（键盘避让已修） | 无 | hint y=380（上下文动态） |
| ui_files 文件 | 标题 y=2 + 路径行 y=22 | **无**（RESIDENT 经启动器进入，靠 tab/launch 切走） | (6,44) 308x246 行 34 | 新建/重命名/删除共用一弹窗：scrim **320x480 全屏**（挂 screen），按钮 72x40/80x40 | "未检测到 TF 卡…"两行 | 状态 y=374 "就绪" |
| ui_media 媒体 | 无页头（存储行 y=0 兼） | **无** | 无 | 无 | 无 | 回放 y=358 + 拍照 y=380 |
| ui_term 终端 | 信息条（自绘） | 无（tab 页） | 会话覆盖层（ui_sessions 行 **38**） | 无 | sessions 内置空态 | hint 行（自绘） |
| ui_vnc 远程 | 信息条 + 顶部按钮组 46/42/50 宽 | 无（tab 页） | 同 sessions | 配置 overlay（页级非模态） | 同 sessions | hint y≈330 |
| ui_settings 配置 | 无页头（字段区直排） | 无（tab 页） | 无 | 危险确认：scrim **320x480 全屏**（挂 screen）+ 面板 300x150@(10,110)，按钮 **130x40** | 无 | msg 行（自绘） |
| ui_launcher 启动器 | 无页头 | 无 | 格子网格 100x72 | 无 | 无（恒有格子） | 无 |
| ui_weather 时钟 | 无页头（仪表页） | 无（tab 页） | 无 | 无 | "更新失败"并入状态行 | 状态行（底部） |

结论：**返回键 5 种形态（右上 60x40 / 右上 50x40 / 左上 52x24 / 底部 140x44 / 无），
弹窗 4 种几何（面板高 140/150/296、scrim 412/480）、scrim 挂载 2 种规矩（s_root / screen）、
按钮高度 24/28/30/32/36/40 六档、状态行 6 个 y 位**。没有任何一层是先约定再实现。

### 1.3 色值纪律崩坏（ui_theme 波 1 只收编了一半页面）

- **ui_ebook**：全页字面量（`0x7dd3fc/0x64748b/0x111827/0x1e293b/0x2563eb/0x93c5fd/0x0f766e/...`），未 include 令牌。
- **ui_files/ui_media/ui_sleep/ui_kitchen/ui_note**：按丁字面量色彩 `0x0f766e`（自造青绿）、`0x7c3aed`（紫）、`0xb45309`（棕）、`0x0891b2`（青）、`0x7f1d1d`（暗红）、`0x60a5fa`（又一处浅蓝）、`0xf59e0b`（琥珀）——**色板外的第 7/8 种蓝、第 4 种红**，正是 ui_theme.h 头注所描述的问题在波 2 之后又复发。
- **ui_launcher**：自定义 `LCH_COL_*` 宏复制 ui_theme 取值而不 include（改色时它会脱队）。
- **ui_weather**：同上，`WUI_COL_*` 自立门户。

### 1.4 "各写各的"导致的真实交互 bug（SELF_REVIEW 历史）

| # | bug | 根因（各写各的环节） | 出处 |
|---|---|---|---|
| 1 | 配置页键盘跨页残留：切走后键盘仍显示且回调打进隐藏页 | 键盘 bind/unbind 是**每页自担义务**，settings 的 on_hide 当年是 NULL；全项目键盘调用点 31 处（vnc 10/kitchen 6/term 4/dl 4/chat 3/settings 2/files 2）全靠每页自觉 | wip_wave3b SELF_REVIEW §14.3 |
| 2 | 厨房命名弹窗与软键盘几何冲突："确定"下半截被键帽盖住 | 弹窗 y 位置每页手拍，无"键盘避让"统一规范；修复靠逐页几何推算 | wip_wave3b §14.4 |
| 3 | 息屏后第一次触摸"既点亮又误触" | 按下打点分散在各页 scr_pressed_cb / 触摸链路无统一唤醒拦截 | wip_wave3b §14.2 |
| 4 | 备忘录回放掐断白噪音又续上；白噪音占通道致厨房铃/番茄铃几乎不响 | 音频通道让路语义三方（kitchen/pomo/memo）各自实现、口径不一 | wip_wave3b §14.1/14.5 |
| 5 | 弹窗打开期间列表重建导致按索引误删（G2） | "弹窗期快照待删项"的教训没有沉淀为组件，memo/note/files 各自重新实现一遍"按名快照" | wip_wave3 SELF_REVIEW 表 |
| 6 | 命名弹窗快捷钮双回调 | 每页自写 btn_new + user_data 组合的坑各自踩一遍 | wip_wave3b SELF_REVIEW §6 问题 5 |
| 7 | 触控目标大量 <40px（media 六钮 70x36、files 八钮 70x32、ebook 返回 52x24、memo/note 弹窗按钮 36 高） | 无按钮组件，尺寸随手写；ui_theme 只立标准不强制 | 各页 create 段 |
| 8 | pomo RING 态"可点但无效"按钮态机 | 无禁用态组件，各页手写显隐/换色态机 | ui_pomo.c 波 2a 注释 |

**推论**：问题的根不是某个页写得差，而是**每个交互决策（按钮怎么画、弹窗怎么挂、键盘谁收、
返回去哪、空态说什么）都发生在"各页实现时"而不是"系统设计时"**。v2 要做的就是把这批决策
从 14 个页面里抽出来，变成一次实现、处处内置。

---

## 2. 设计目标与原则

1. **页面代码只写"这一页特有的事"**：数据获取、业务回调、特殊控件（数码管/画布）。
   骨架、按钮、列表、弹窗、空态、提示行、键盘收起、返回语义，一律调组件。
2. **令牌唯一权威**：`ui_theme.h` 保留为地基，`ui_ds` 是它唯一的消费者；
   应用页禁止出现字面量色值/尺寸（审计口径见 §6.2）。
3. **纪律内置而非约定**：触控 ≥40、DOT 截断、按下/禁用态、弹窗遮罩、键盘避让、
   字表核对——做进组件实现里，应用想写错都难。
4. **最小侵入**：不改 M1/M2 注册表（`ui_app_desc_t` 原样）、不改 `ui_notify`、
   不改 `ui_kbd` 对外 API。shell 通过"应用 on_show/on_hide 转调一行"接入生命周期，
   不向注册表加字段。
5. **渐进迁移**：组件库先立、单页试点、批量跟进；未迁移页面与已迁移页面并存编译
   （ui_ds 不依赖任何应用，应用按需 include）。

### 2.1 分层架构

```
┌─ 应用页 ×14（+新页）        只写业务与特殊控件
├─ ui_ds（新增组件库）         骨架/按钮/列表/弹窗/空态/状态行/格子/文本框
├─ ui_theme（保留，地基）      色板/间距/触控/弹窗规范令牌
├─ ui_kbd / ui_text（保留）    键盘与文案工具（ui_ds 内部消费）
├─ ui_notify（保留，不变）     全局事件区 + 响铃弹回
└─ ui_app M1/M2（保留，不变）  状态栏/标签栏/注册表/按需生命周期
```

依赖方向单向：应用 → ui_ds → ui_theme/ui_kbd/ui_text；ui_ds 之间不互相依赖页面。

---

## 3. 组件库 API（ui_ds.h / ui_ds.c）

新增文件：`src/TuyaOpen/apps/t5_terminal/src/ui_ds.h`、`ui_ds.c`。
预计 ui_ds.h ~250 行（含注释），ui_ds.c ~900 行。

### 3.0 公共类型与纪律常量

```c
#include "ui_theme.h"
#include "lvgl.h"

/* 触控纪律（唯一豁免：键盘键帽 34~36、列表行 UI_ROW_H 34，均为既有批准口径） */
#define UI_DS_BTN_H      40    /* 按钮唯一合法高度（组件强制） */
#define UI_DS_BACK_W     60    /* 返回键宽 */
#define UI_DS_ROW_H      UI_ROW_H
#define UI_DS_STATUS_H   24    /* 底部提示行高 */

/* 语义色枚举：状态行/列表徽标/进度条统一入口，禁止再传 0xhex */
typedef enum {
    UI_DS_ST_INFO = 0,   /* UI_COL_TEXT_MID */
    UI_DS_ST_ACCENT,     /* UI_COL_ACCENT   */
    UI_DS_ST_OK,         /* UI_COL_OK       */
    UI_DS_ST_WARN,       /* UI_COL_WARN     */
    UI_DS_ST_ERR,        /* UI_COL_ERR_TEXT（只用于文字） */
    UI_DS_ST_DIM,        /* UI_COL_TEXT_LO  */
} ui_ds_st_t;

/* 字表纪律：debug 构建下组件对写入标签的文案逐字核对 lv_font_cjk_16 字表，
 * 缺字形打 PR_WARN("<glyph-miss> U+XXXX")——把 wip_weather SELF_REVIEW §7 的
 * 人工流程变成组件默认行为。应用直用 lv_label 的（自绘区）仍需自查。 */
bool ui_ds_text_ok(const char *utf8);
```

实现要点：`ui_ds_text_ok` 在 `LV_USE_LOG`/debug 宏开启时才真正逐字查
（`lv_font_get_glyph_dsc`），release 构建编译为常量 true，零开销。

### 3.1 页骨架 ui_ds_page_shell

统一页骨架 = 页头（标题 + 右上返回 + 可选主操作槽）+ 内容区容器 + 底部提示行。

```c
/* 返回语义：按需页→启动器；启动器进入的 RESIDENT→回启动器（对象常驻不销毁）；
 * tab 页无返回 */
typedef enum {
    UI_DS_BACK_LAUNCHER = 0, /* 右上 60x40 "返回" → ui_app_launch(UI_APP_ID_LAUNCHER)。
                              * on_hide 由注册表回调链自然执行（收键盘等） */
    UI_DS_BACK_CLOSE,        /* 右上 60x40 "关闭" → ui_app_launch(UI_APP_ID_LAUNCHER)。
                              * media/files 等"启动器进入的常驻页"专用。注意不能用
                              * ui_app_close：其对 RESIDENT 是 no-op（ui_app.c
                              * __app_close_exec "resident no-op"），回启动器 =
                              * 前台切走、对象保持常驻（"建一次反复显隐"语义不变）。
                              * 现状两页无任何退出钮、标签栏又无高亮可依，
                              * 这是补上的真交互洞 */
    UI_DS_BACK_NONE,         /* tab 页（term/vnc/settings/weather/launcher）：无返回键 */
    UI_DS_BACK_CB,           /* 自定义（二级页回父页，如极客工具箱子页），cb 必填 */
} ui_ds_back_t;

typedef struct {
    const char  *title;               /* 页头标题（字表纪律由组件核对） */
    ui_ds_back_t back;
    void       (*on_back)(void);      /* BACK_CB 时必填 */
    const char  *primary_text;        /* 页头主操作槽（可选）：如 dl 的"历史"、gw 的"测连" */
    void       (*primary_cb)(void);
} ui_ds_page_cfg_t;

typedef struct ui_ds_page ui_ds_page_t;

/**
 * 建页骨架。parent = 注册表给的 page 容器（320x412）。
 * 布局（收敛 §1.2 全部差异）：
 *   header  y 0..40   标题（x=8 垂直居中）| 主操作槽（x<=246）| 返回键 (252,0) 60x40
 *   body    y 44..376 内容区容器（320x332，应用往里放控件）
 *   status  y 380..404 底部提示行（TEXT_LO，DOT 截断，初始为空）
 * 返回键按下自动：先关本页弹窗（若开着）→ 否则执行 back 语义。
 */
ui_ds_page_t *ui_ds_page_shell(lv_obj_t *parent, const ui_ds_page_cfg_t *cfg);

lv_obj_t *ui_ds_page_body(ui_ds_page_t *pg);     /* 内容区容器（应用控件挂这里） */
void ui_ds_page_set_title(ui_ds_page_t *pg, const char *title);   /* 动态标题（时钟/文件路径） */
void ui_ds_page_status(ui_ds_page_t *pg, const char *text, ui_ds_st_t st);
void ui_ds_page_status_fmt(ui_ds_page_t *pg, ui_ds_st_t st, const char *fmt, ...);

/* 生命周期一键接入：应用在注册表 on_show/on_hide 里各写一行。
 * on_hide 统一做：ui_kbd_unbind（若本页绑定过）+ 关闭本页弹窗 + 清状态行 —— 直接
 * 消灭 §1.4 bug#1/#2 这类"漏收键盘"；on_show 统一做：状态行复位为初始文案。 */
void ui_ds_page_on_show(ui_ds_page_t *pg);
void ui_ds_page_on_hide(ui_ds_page_t *pg);

/* 会话型专用：连接成功后工作区全屏接管（header/status 隐藏、body 铺满 412）；
 * 断开/失败自动恢复。term/vnc/dl 的"连接后沉浸"统一从这里走。 */
void ui_ds_page_workspace(ui_ds_page_t *pg, bool immersive);
```

关键实现骨架：

```c
struct ui_ds_page {
    lv_obj_t *root;      /* 挂 parent 的无样式容器，全部子件挂它（弹窗也挂它） */
    lv_obj_t *header, *body, *status_lbl;
    lv_obj_t *back_btn, *primary_btn;
    ui_ds_page_cfg_t cfg;
    ui_ds_modal_t *modal;   /* 本页当前弹窗（0/1 个，防重入） */
    bool kbd_bound;         /* 本页是否有 textfield bind 过键盘 */
};

ui_ds_page_t *ui_ds_page_shell(lv_obj_t *parent, const ui_ds_page_cfg_t *cfg)
{
    ui_ds_page_t *pg = ds_zalloc(sizeof(*pg));
    pg->root = deco_new(parent, 0, 0, 320, 412);      /* remove_style_all + 不可滚 */
    pg->cfg  = *cfg;

    if (cfg->title) {
        ds_label(pg->header, 8, 12, 236, cfg->title, UI_COL_ACCENT);  /* DOT */
    }
    if (cfg->primary_text) {
        pg->primary_btn = ds_btn(pg->header, 178, 4, 64, cfg->primary_text,
                                 UI_DS_BTN_SECONDARY, cfg->primary_cb);
    }
    switch (cfg->back) {
    case UI_DS_BACK_LAUNCHER:
        pg->back_btn = ds_btn(pg->header, 252, 0, UI_DS_BACK_W, "返回",
                              UI_DS_BTN_GHOST, back_launch_cb); break;
    case UI_DS_BACK_CLOSE:
        pg->back_btn = ds_btn(pg->header, 252, 0, UI_DS_BACK_W, "关闭",
                              UI_DS_BTN_GHOST, back_close_cb); break;
    case UI_DS_BACK_CB:
        pg->back_btn = ds_btn(pg->header, 252, 0, UI_DS_BACK_W, "返回",
                              UI_DS_BTN_GHOST, cfg->on_back); break;
    default: break;
    }
    pg->body   = deco_new(pg->root, 0, 44, 320, 332);
    pg->status_lbl = ds_label(pg->root, 8, 380, 304, "", UI_COL_TEXT_LO);
    return pg;
}
```

要点：
- **弹层规矩组件化**：弹窗统一挂 `pg->root`（按需页天然满足 M1"只挂自身 page"）；
  settings 这类 RESIDENT 全屏页在 cfg 里没有额外动作——它的 page 容器就是 tab 容器，
  弹窗挂它同样合法，**"挂 screen"特例被废除**（现状 ui_settings/ui_files 挂 screen 的
  写法在迁移时一并归一，行为无差异：screen 与 tab 容器同屏同几何）。
- 返回键按下先关弹窗，再执行导航——统一"弹窗打开期间返回=关弹窗"的语义
  （现状各页不一致，见 §6.2 回归项 4）。
- 主操作槽宽 64px 起（>=40 触控），与返回键之间留 8px 间隔；不需要时为 NULL。

### 3.2 按钮 ui_ds_btn

```c
typedef enum {
    UI_DS_BTN_PRIMARY   = 0,  /* UI_COL_PRIMARY 底白字：每屏至多 1 个主操作 */
    UI_DS_BTN_SECONDARY,      /* UI_COL_BORDER 底白字：次操作/工具钮 */
    UI_DS_BTN_GHOST,          /* 透明底 BORDER 描边 MID 字：返回键/弱操作 */
    UI_DS_BTN_DANGER,         /* UI_COL_DANGER 底白字：删除/放弃/重置 */
    UI_DS_BTN_SUCCESS,        /* UI_COL_OK 语义替换（仅"在线/就绪"类强调，少用） */
} ui_ds_btn_style_t;

/* 快捷档（默认高 UI_DS_BTN_H=40）：
 *   ui_ds_btn        行内/流式（宽度取文本自适应+左右 pad 12，x 由调用方对齐）
 *   ui_ds_btn_at     绝对坐标（迁移期兼容现状布局，尺寸调用方给但高 <40 会被抬到 40） */
lv_obj_t *ui_ds_btn(lv_obj_t *parent, const char *text, ui_ds_btn_style_t style, void (*cb)(void *));
lv_obj_t *ui_ds_btn_at(lv_obj_t *parent, int x, int y, int w,
                       const char *text, ui_ds_btn_style_t style, void (*cb)(void *));

/* 内置态（替换各页手写 stop_btn_apply / "重命名"变灰 / FILES 宏）：
 * 禁用 = UI_COL_DISABLED 底 + TEXT_LO 字 + 清 CLICKABLE；启用恢复 style 底白字 */
void ui_ds_btn_set_enabled(lv_obj_t *btn, bool en);
void ui_ds_btn_set_text(lv_obj_t *btn, const char *text);
```

实现要点：
- 按下态 `LV_STATE_PRESSED → UI_COL_PRESSED` 一次写死（wifi/bt 缺按下态的问题在组件层消失）；
- 高度 `<40` 直接抬到 40 并 PR_WARN（debug）——files/media 迁移后按钮行重排即可达标；
- 回调签名统一 `void (*)(void *)`（user_data 用 `lv_obj_set_user_data` 传），
  消灭"双回调"类坑（wip_wave3b §6 问题 5）的多种写法；
- 语义色不允许调用方再传 `0xhex`——**这一条从 API 形状上堵死色板外颜色**。

### 3.3 文本框 ui_ds_textfield

会话型/弹窗输入共用；键盘 bind/收起内建（§1.4 bug#1 的根治点）。

```c
/* 单行文本框：PANEL 底、BORDER 常态描边、聚焦 PRIMARY 描边（波 2a 规范收敛）；
 * 聚焦自动 ui_kbd_bind(ta)；组件登记到所属 page，on_hide 由 shell 统一 unbind */
lv_obj_t *ui_ds_textfield(ui_ds_page_t *pg, lv_obj_t *parent, int x, int y, int w, int h,
                          const char *placeholder, uint32_t max_len, bool password);
char *ui_ds_textfield_text(lv_obj_t *ta, char *buf, uint32_t cap); /* 换行→空格（KV 纪律） */
```

### 3.4 列表 ui_ds_list

```c
typedef struct {
    const char *text;        /* 主文本（右端 DOT 截断，组件内建） */
    const char *right;       /* 右侧副文本（大小/时刻），可 NULL */
    bool        danger_del;  /* 行尾"删"钮（40x26 视觉、热区扩 40 高） */
    void       *ud;           /* 应用数据（回调带回指针本体，禁传行索引，见下） */
} ui_ds_list_item_t;

typedef struct {
    const char *empty_text;  /* 空态文案（NULL=默认"暂无内容"）；空态自动挂 ui_ds_empty */
    const char *head_text;   /* 可选副头行（路径/容量，y 44..66），NULL=无 */
    void (*on_click)(const ui_ds_list_item_t *it);  /* 点行 */
    void (*on_del)  (const ui_ds_list_item_t *it);  /* 点行内"删" */
} ui_ds_list_cfg_t;

typedef struct ui_ds_list ui_ds_list_t;

ui_ds_list_t *ui_ds_list(ui_ds_page_t *pg, lv_obj_t *parent, int x, int y, int w, int h,
                         const ui_ds_list_cfg_t *cfg);
void ui_ds_list_set_items(ui_ds_list_t *ls, const ui_ds_list_item_t *items, int n);
void ui_ds_list_clear(ui_ds_list_t *ls);          /* 置空态 */
const ui_ds_list_item_t *ui_ds_list_item(ui_ds_list_t *ls, int idx);
```

关键实现要点：
- 行高恒 `UI_ROW_H(34)`（已批准豁免），行底 CARD、按下态 PRESSED；pad_row 3、容器
  PANEL 底 BORDER 描边——把 memo/note/files/ebook 四份拷贝的公共参数写死；
- **回调传 `item` 指针而非 index**：弹窗打开期间列表重建不再错位（G2 教训组件化）。
  应用侧在打开确认弹窗前仍应把关键字段（文件名）快照进自己的静态缓冲——
  组件注释与模板文档都写明这一条（删除语义 = 按名，非按位置）；
- 行内"删"钮点击事件 `lv_obj_stopPropagation` 语义用子对象命中天然隔离（与现状一致）；
- 空态/副头行由组件自动挂/摘，应用不再手写"暂无录音"分支。

### 3.5 弹窗 ui_ds_modal（确认/输入）

统一 §1.2 的 7 份手写弹窗：黑 60% 遮罩 + 300 面板 + 72x40 按钮 + 危险态红。

```c
typedef struct {
    const char *title;        /* 面板首行（TEXT_HI） */
    const char *msg;          /* 次行（危险弹窗=ERR_TEXT，输入弹窗忽略） */
    const char *ok_text;      /* NULL="确定" */
    bool        danger;       /* true：面板描边/确认钮 DANGER 红（删除/放弃/重置） */
    void      (*on_ok)(void *ud);    /* 点确定（回调返回后弹窗自动关闭） */
    void      (*on_cancel)(void *ud);/* 点取消/点遮罩/返回键（可 NULL=只关闭） */
    void       *ud;
    /* 输入弹窗（prompt）：非 NULL 时面板改为键盘避让布局 */
    const char *prompt_prefill;  /* 预填（重命名场景），NULL=空 */
    uint32_t    prompt_max;      /* 上限字节数 */
} ui_ds_modal_cfg_t;

ui_ds_modal_t *ui_ds_modal_open(ui_ds_page_t *pg, const ui_ds_modal_cfg_t *cfg);
void ui_ds_modal_close(ui_ds_modal_t *m);
bool ui_ds_modal_active(ui_ds_page_t *pg);   /* 返回键/业务回调先查它 */
```

关键实现要点：
- **几何唯一**：遮罩 = 本页 320x412 满幅（黑，`UI_MODAL_SCRIM_OPA`，CLICKABLE 吃掉下层
  点击）；面板 300 宽（`UI_MODAL_PANEL_W`）居中 y=110（确认型，高按内容 150）；
  确认/取消按钮 **72x40 起**（`UI_MODAL_BTN_W/H`），取消底 `UI_COL_MODAL_CANCEL`。
  memo/note 的 36 高按钮、kitchen/pomo/settings 的 130 宽大钮全部归一；
- **键盘避让内置**（wip_wave3b §14.4 的教训）：prompt 型弹窗固定挂顶部 y=8、
  输入框/快捷行/确定钮的纵向布局按"键盘顶=292"的几何写死在组件里，
  不依赖键盘 show 时序——kitchen 手工推算的成果升级为所有输入弹窗的默认值；
- **防重入**：`ui_ds_modal_open` 先关旧弹窗（现状 7 份各自 `dlg_close()` 幂等头的统一）；
- **遮罩点击=取消**、返回键=取消（shell 侧查 `ui_ds_modal_active`）；
- on_ok 回调**先关弹窗再执行业务**（沿用 settings confirm_ok_cb 的正确顺序），
  应用在 on_ok 里操作列表数据是安全的（列表已无遮罩期重建竞态窗口）。

### 3.6 空态 / 加载态

```c
lv_obj_t *ui_ds_empty(lv_obj_t *parent, const char *text);   /* 居中主文案 TEXT_LO */
lv_obj_t *ui_ds_empty2(lv_obj_t *parent, const char *text, const char *sub); /* + 副行（如"插入后自动检测，无需重启"） */
lv_obj_t *ui_ds_loading(lv_obj_t *parent, const char *text); /* 同款 + "…"呼吸（250ms 透明度动画，低功耗） */
void ui_ds_placeholder_bind(lv_obj_t *holder, lv_obj_t *ph); /* 可选：holder 有内容时自动摘除 */
```

样式：主文案 TEXT_MID 居中（y=容器中-24），副文案 TEXT_LO；不给图标（省字表/图标
字形核对负担）。memo/note/ebook/files/dl 五份空态文案全部换到这里。

### 3.7 状态行（shell 内建，补充 API）

底部提示行由 shell 拥有（`ui_ds_page_status`），无需单独建。仅补充：

```c
/* 仪表型页面想在 body 内放第二行上下文提示（如 kitchen 快捷键提示）时用 */
lv_obj_t *ui_ds_hint(lv_obj_t *parent, int x, int y, int w, const char *text);
```

### 3.8 启动器格子 ui_ds_cell（红点徽标）

```c
/* 100x72 卡片：图标(montserrat_24 FA 区段) + 16px 中文名 + 可选红点徽标。
 * 现状 ui_launcher 的 cell_create 直接换用本组件（含按下态/描边/圆角统一）。 */
lv_obj_t *ui_ds_cell(lv_obj_t *parent, const char *icon_sym, const char *name,
                     int app_id, void (*extra_cb)(int app_id)); /* extra_cb=NULL 时默认 ui_app_launch */

void ui_ds_cell_set_badge(lv_obj_t *cell, int n);  /* n>0：右上红点（ERR 圆点 12px + 数值>9 显"9+"） */

/* 红点数据源：启动器注册 provider 表，1s 心跳统一刷新（ui_notify 不改动）。
 * v1 接两个：UI_APP_ID_NOTE → family_note_has_unheard()；UI_APP_ID_DL → http_dl 有完成未看。 */
typedef int (*ui_ds_badge_fn)(void);
void ui_ds_badge_register(int app_id, ui_ds_badge_fn fn);
```

### 3.9 ui_ds 文件清单与行数估算

| 单元 | 估算行数（.c，不含注释） | 说明 |
|---|---|---|
| 公共样式助手（deco/label/pressed 三件套） | 80 | 全组件共用 |
| ui_ds_btn | 90 | 5 style x 按下/禁用 |
| ui_ds_textfield | 80 | 聚焦联动键盘 |
| ui_ds_list | 200 | 行构建/空态/截断 |
| ui_ds_modal / prompt | 230 | 确认+输入两型 |
| ui_ds_empty / loading | 70 | |
| shell（page/header/body/status） | 180 | |
| ui_ds_cell / badge | 80 | |
| 合计 | **~1 000 行（.c）+ ~250 行（.h）** | 一次性投入 |

---

## 4. 信息架构统一

### 4.1 应用页三类模板

| 模板 | 页 | 骨架规范 |
|---|---|---|
| **列表型** | 备忘录/留言机(列表视图)/电子书(书库)/文件/下载 + 未来网关记录/极客工具箱 | `shell + 副头行 + ui_ds_list + 底部按钮行(2~4 键) + status`。<br>规范：点行=进入/选中；删除一律行内"删"钮 + `ui_ds_modal(danger)` 确认；操作反馈一律 `ui_ds_page_status`；空态由 list 自动挂；按钮行 y=296..336（列表 h 收短）或 344..384 |
| **仪表型** | 番茄钟/厨房/睡眠盒/时钟/媒体(预览区) | `shell + 显示区(自绘大字/段码/进度条/画布) + 控制区(主操作 1 钮 304x40 + 次操作行) + status`。<br>状态语义色规范：**运行/专注=PRIMARY 或 ACCENT、暂停/待机=WARN、到点/响铃=ERR_TEXT 文字+确认按钮、完成=OK、停止=TEXT_LO**。<br>段码底色统一 `UI_COL_BORDER`（现状 0x475569/0x60a5fa 两派收敛） |
| **会话型** | 终端/远程/下载 | `shell(primary_slot=连接) + 配置区(textfield ×N + 会话入口钮) + 状态区(单行 DOT) + status`；连接成功 `ui_ds_page_workspace(true)` 全屏接管，断开/失败自动恢复。<br>键盘行为：textfield 聚焦弹键盘；raw 回调模式（term/vnc）仍走 `ui_kbd_set_raw_cb`，但 owner 登记/收回由 shell on_hide 统一兜底 |

三类模板的共同底线（写进每页迁移自查表）：
1. 页头唯一来源 = shell；标题/返回/主操作槽样式不改；
2. 一切确认走 `ui_ds_modal`；一切反馈走 `ui_ds_page_status`；一切可点对象来自 `ui_ds_btn`；
3. `on_show/on_hide` 第一行调用 `ui_ds_page_on_show/on_hide`；
4. 新中文文案先过字表审计（§6.2）。

### 4.2 全局元素规范

- **状态栏（28px，ui_app.c，保留）**：标题(左 ACCENT) / 时钟(中 TEXT_HI) /
  事件区+存储徽标(右)。ui_notify 已完成，v2 不动。
- **标签栏（40px，保留）**：5 tab；激活 = PRIMARY 底白字、未激活 = CARD 底 TEXT_MID。
  现状 `__app_switch_to` 里的字面量 `0x2563eb/0xffffff/0x1e293b/0x94a3b8` 收进
  `ui_theme` 新增的 `UI_COL_TAB_ACT_BG/FG`、`UI_COL_TAB_BG/FG` 四个宏（波 1 增量，
  只改 ui_app.c 一处）。
- **启动器**：格子全部 `ui_ds_cell`；红点徽标经 `ui_ds_badge_register` 数据源驱动；
  分组结构不变（工具/生活/未来"网关"组）。
- **导航总图**：

```
状态栏(全局) ─────────────────────────────────────────────
标签栏: 时钟 │ 终端 │ 远程 │ 应用 │ 配置     ← 5 个 RESIDENT tab 页
                      │
                      └ 应用tab = 启动器 ─┬─ 媒体/文件(RESIDENT, 关闭键回)
                                          ├─ 工具组: 下载/备忘录/电子书/计时器/
                                          │          服务网关*/极客工具箱*
                                          └─ 生活组: 番茄钟/留言机/睡眠盒
                                           （全部 ON_DEMAND，返回键回启动器）
```

---

## 5. 迁移计划

### 5.1 14 页映射表

行数变化为行数级估算（迁移后含 `ui_ds_page_on_show` 等转调行）；风险列给出需要
重点回归的点。

| 页 | 现状结构 | 目标组件组合 | 行数 | 风险与注意 |
|---|---|---|---|---|
| ui_memo 备忘录 | 手写根容器+标题+返回+列表+删除弹窗+状态行 | shell(BACK_LAUNCHER)+list(on_del)+modal(danger)+btn 行 3 键+status | 692→**~520** (−170) | 弹窗按钮 36→40 后面板高度不变（y 100→96）；行内删钮热区扩大后与相邻行命中区回归 |
| ui_note 留言机 | 三视图手写+克隆 memo 弹窗 | shell 仅列表视图用；留言/收听视图保留自绘大按钮（规格要求 240x150），视图切换用 ui_ds_btn；列表/弹窗/空态组件化 | 1011→**~830** (−180) | 三视图切换逻辑不动；列表"返回"=回留言视图（视图内按钮，非页面返回，保留） |
| ui_ebook 电子书 | 书库列表+阅读视图全字面量色 | shell(BACK_LAUNCHER)+list（书库视图）；**阅读视图保留自绘**（热区/正文/进度条），但色值并入令牌；返回键 52x24→shell 统一 60x40 | 641→**~560** (−80) | 阅读视图无返回键（阅读中退出走书库钮），shell 标题随书名 `set_title`；字面量清零是本页重点 |
| ui_files 文件 | 手写路径行+列表+8 钮两行+共用弹窗(挂 screen)；**无退出钮** | shell(BACK_CLOSE)+list+modal(输入/删除两型)+btn 行（8 钮→重排 40 高两行） | 772→**~600** (−170) | 弹窗从 screen 挂到 page 容器（几何同屏无差异）；70x32 按钮全部 40 高→按钮行重排；新增右上"关闭"补退出洞 |
| ui_dl 下载 | 手写表单+历史弹窗+进度区 | shell(BACK_LAUNCHER, primary="历史")+textfield+btn+modal(历史列表=list 组件放弹窗内)+status | 608→**~520** (−90) | 历史弹窗 300x296 面板内嵌 list 组件（弹窗内容区挂 list，非标准 150 高面板——modal 支持 content 用户区） |
| ui_kitchen 厨房 | 3 列卡片+取消/命名弹窗 | shell(BACK_LAUNCHER)+btn 全部换用+modal×2（取消确认/命名 prompt）；列卡片自绘保留 | 818→**~700** (−120) | 命名弹窗键盘避让由 prompt 型内置（几何与 §14.4 修复后一致，回归确认）；段码区不动 |
| ui_pomo 番茄钟 | 整页 overlay 态机+数码管+放弃弹窗 | shell(BACK_LAUNCHER)+btn+modal(giveup)；数码管/overlay 自绘保留 | 622→**~560** (−60) | RING 态按钮显隐态机保留（业务态机不是 UI 样板）；overlay 与 shell header 的点击层叠顺序回归 |
| ui_sleep 睡眠盒 | 手写行布局+0x0f766e 满页 | shell(BACK_LAUNCHER)+btn 全换；行布局自绘保留 | 678→**~600** (−80) | 色值清零（0x0f766e×5→SECONDARY、0x7f1d1d→DANGER、0x60a5fa→ACCENT） |
| ui_media 媒体 | 无页头+6 钮 70x36 彩虹色；**无退出钮** | shell(BACK_CLOSE, title="媒体")+btn 行重排（4+2 键全 40 高）；预览画布不动 | 479→**~440** (−40) | 按钮行 y 272/316 → 268/314（40 高重排）；存储行并入 shell 副头；新增右上"关闭"补退出洞 |
| ui_term 终端 | 信息条+canvas+会话覆盖层 | shell(BACK_NONE, title="终端")+btn+textfield；连接成功 workspace 全屏；ui_sessions 保留（池化覆盖层，v2.1 再评估 list 化） | 516→**~470** (−45) | raw 键盘 owner 兜底由 shell on_hide 接管（term 原先靠 on_show 重设，回归"切 tab 回来 raw 仍有效"） |
| ui_vnc 远程 | 信息条+配置 overlay+触摸转发 | shell(BACK_NONE, title="远程", primary="连接")+textfield+btn；连接后 workspace | 885→**~800** (−85) | 配置 overlay（非模态页级层）不强制 modal 化，保留但挂 shell body；10 处键盘调用收敛 |
| ui_settings 配置 | 全屏表单+字面量 tab 色+危险确认(挂 screen) | shell(BACK_NONE, title="配置")+textfield+modal(danger)+btn；tab 色收进 ui_theme 新宏 | 820→**~740** (−80) | 表单区自绘保留；"忘记"等危险操作统一 danger modal；on_hide 转调一行（§14.3 回归） |
| ui_launcher 启动器 | 自定义 LCH 宏+格子手写 | cell 全换 ui_ds_cell+红点徽标+badge provider（note/dl 两源） | 210→**~180** (−30) | 格子按下态/描边观感与现状对齐；新增"网关"组入口一并落 |
| ui_weather 时钟 | 自立 WUI 宏，全自绘仪表 | shell 不强加（tab 页无返回，页头可省）——**只并入令牌**（WUI_COL_* 删除，引用 ui_theme）+status 走 shell 或保留自绘行 | 707→**~690** (−20) | 大字/图标/3 天简报不动；本页是"令牌收编"样板，不接组件也不算欠账 |

合计：**约 −1 200 行净减**（14 页 9 859 行 → ~8 660 行）。

### 5.2 迁移顺序（依赖/风险排序）

```
M3.0 组件库落地（ui_ds.c/h + 自测壳）
     └─ 试点：ui_memo（结构最典型：列表+弹窗+按钮行+空态全覆盖）
        验收通过才放行批量
M3.1 列表型批量：ui_note → ui_ebook → ui_files → ui_dl
     （files 的 BACK_CLOSE/modal 挂载变化风险最高，放本批末）
M3.2 仪表型批量：ui_pomo → ui_kitchen → ui_sleep → ui_media
     （kitchen 的 prompt 键盘避让回归；media 按钮重排）
M3.3 会话型+配置：ui_term → ui_vnc → ui_settings
     （workspace 全屏接管与 raw 键盘兜底在此验证）
M3.4 启动器+全局：ui_launcher（cell/badge）+ ui_weather 令牌收编
     + ui_app.c tab 色宏收编
```

依赖理由：按钮/弹窗/列表是所有页的公共前置；memo 覆盖三大样板最适合作试点；
files/settings 的"弹窗挂载变化"和 term/vnc 的"workspace 接管"放后批，避免组件库
早期不稳时踩最深的水。新功能（下节）在 M3.0 之后随时插入，不等批量完成。

### 5.3 新功能页面骨架草案（直接用 ui_ds 写，不产生新债）

#### 5.3.1 服务网关页 ui_gw（新增 ON_DEMAND 页，列表型+状态卡）

对应 `docs/ecs_gateway_design.md` §5.3 的配置/测连/指纹重置需求，
独立成页（而非挤进 settings）以承载状态与用量展示。

```
ui_ds_page_shell("服务网关", BACK_LAUNCHER, primary=测连)
├─ body
│   ├─ 状态卡 (8,44,304x64)  CARD 底：gw_available() ?
│   │      "在线 · 上次测连 14:32" (OK) / "离线 · 10:05 ping 超时" (ERR)
│   ├─ HOST 行      ui_ds_textfield(占位 "IP:8443"，预填 KV)
│   ├─ TOKEN 行    ui_ds_textfield(password=true, 掩码显示)
│   ├─ [保存配置] [指纹重置(DANGER→ui_ds_modal)]  ← 按钮 SECONDARY/DANGER 各一
│   └─ 用量提示行  ui_ds_hint："转写/朗读经 ECS，TTS 限 60 字"
└─ status：测连结果（"测连成功 code=0" OK / 中文错误 ERR，沿 llm 页文案风格）
```

回调骨架：

```c
static void gw_test_cb(void *ud)   /* 页头主操作槽 */
{
    gw_ping_async();               /* gateway_client 后台线程 */
    ui_ds_page_status(s_gw_pg, "测连中…", UI_DS_ST_INFO);
}
static void gw_reset_fp_cb(void *ud) /* danger modal on_ok：按名/按类型快照后再执行 */
{
    gw_fp_reset();
    ui_ds_page_status(s_gw_pg, "指纹已重置，请重新测连", UI_DS_ST_WARN);
}
/* gateway_client 的 GW_DONE/GW_ERROR 经 ui_notify_post(INFO/ERROR, -1)，
 * 页面 1s tick 里查 gw_last_result() 快照刷状态行（同 ui_dl 惯例） */
```

TTS/转写入口按 ecs_gateway_design §5.3 挂在既有页，用组件落点：

- **备忘录行内"转文字"**：`ui_ds_list_item_t` 的行尾按钮扩展（`danger_del` 旁加
  `action_text`）或行点击菜单，转写结果进 `<同名>.txt` 并刷新 right 副文本；
  按钮置灰 = `ui_ds_btn_set_enabled(btn, gw_available())`（降级 §7 表自动生效）。
- **"朗读"按钮**：备忘录按钮行第 4 键（btn 行 3→4 键重排），未转写灰置。
- **天气播报（v1.1）**：时钟页页头主操作槽放"播报"（shell 的 primary 槽正好复用）。

#### 5.3.2 云输入法候选栏（ui_kbd 扩展，非页面组件）

```
ui_kbd 上方候选栏（高 28，挂键盘容器顶）：9 候选横排 + 翻页
API 草案：ui_kbd_set_candidate_provider(ui_kbd_cand_fn fn, void *ud)
  —— raw 拼音流 500ms 静默或空格触发 → fn 回填候选 → 点候选上屏/回车上屏原文
降级：fn=NULL 或 gw_available()==false → 候选栏隐藏，直通英文（ecs 设计 §7 口径）
候选栏按键命中区 28px 高 <40：属键盘豁免域（指法密度，与键帽同口径）
```

#### 5.3.3 极客工具箱 ui_geek（新增 ON_DEMAND 页，列表型二级导航）

```
ui_ds_page_shell("工具箱", BACK_LAUNCHER)
└─ body: ui_ds_list，表驱动条目（图标+名称+状态副文本）：
    ├─ TF 卡测速      → 子页（仪表型：进度+结果）
    ├─ 网络诊断       → 子页（列表型：ping/网关/DNS 逐行结果）
    ├─ 屏幕与触摸自测  → 直调 ui_selftest 对应段，status 反馈
    ├─ 浸泡日志导出   → modal 确认(danger=否, 普通确认) → 写 TF → status 结果
    └─ 存储清理       → 列表型子页（按目录聚合大小 + 行内"清"danger modal）
/* 二级页导航：子页 shell 用 BACK_CB（on_back = 重建工具箱列表），不做页面栈；
 * ON_DEMAND 页对象全部挂自身 root（M1 规矩不变） */
```

---

## 6. 实施与验收

### 6.1 工作量估算

| 阶段 | 内容 | 工作量 | 行数变化 |
|---|---|---|---|
| M3.0 | ui_ds.c/h + 字表审计脚本（~80 行 python，扫 ui_ds_/页面字面量）+ ui_memo 试点 | 组件库 2~3 天 + 试点 0.5 天 | +1 300 / −170 |
| M3.1 | 列表型 4 页批量 | 每页 0.5~1 天，共 3 天 | −520 |
| M3.2 | 仪表型 4 页批量 | 共 2.5 天 | −300 |
| M3.3 | 会话型 3 页 | 共 2.5 天 | −210 |
| M3.4 | launcher/weather/tab 宏 | 共 1 天 | −50 |
| **合计** | | **~11.5 个工作日（≈2.5 周，含真机回归窗口）** | **净 −1 200 行左右** |

新功能页（gw/geek）另计：用组件后每页预计 **250~400 行**（含业务），
比按现状写法省 30~40% 样板。

### 6.2 迁移验收标准

**A. 行为回归清单（每页迁移后逐项过）**

1. 入口正常：tab 页/启动器格子进入，标题与返回键形态正确（右上 60x40 或无）。
2. 返回语义：按需页"返回"→启动器；media/files"关闭"→回启动器（对象仍常驻）；
   tab 页无返回键；**弹窗打开时按返回=先关弹窗**。
3. 确认弹窗：遮罩出现且吃掉下层点击；点遮罩=取消；确定只执行一次（连点不重入）；
   危险操作红色识别明确。
4. 删除链路：行内"删"→弹窗→确定后列表与存储一致；**弹窗期间列表定时器重建不误删**
   （G2 回归项：按名快照仍生效）。
5. 键盘：输入框聚焦弹键盘；on_hide/切 tab/按需页销毁后键盘收起、回调不悬垂
   （§14.3 回归项）；输入弹窗键盘不遮挡确定钮（§14.4 回归项）。
6. 空态/加载态：无数据文案正确；TF 插拔后 files/memo/ebook 自动恢复列表。
7. 禁用态：不可用按钮灰置且点击无效（未录音时"停止"、gw 不可用时"转文字"）。
8. 生命周期：按需页 close→launch 反复重建不崩（destroy 幂等、指针置 NULL）；
   RESIDENT 页显隐往返状态不脏。
9. 息屏唤醒第一次触摸不误触（§14.2 回归项）。
10. 长文本 DOT 截断不溢出；错误提示=原因+下一步（ui_theme 文案规范）。

**B. 观感统一检查表（grep 级机器可查）**

1. `grep -En '0x[0-9a-fA-F]{6}' ui_<page>.c` → **零命中**（色值只存在于 ui_theme.h 与
   ui_ds.c/画布像素 buffer 例外清单：media 相机画布底 0x0d1420 一类登记豁免）。
2. 按钮高度 ≥40（键盘键帽/列表行豁免口径外零例外）；返回键统一 (252,0) 60x40。
3. 弹窗面板宽恒 300；按钮 ≥72x40；遮罩 60% 黑；遮罩几何恒 320x412。
4. 状态行位置恒 y=380（body 内提示行除外，须用 ui_ds_hint）。
5. 字体只允许 lv_font_cjk_16（正文）与 montserrat（数字/图标）；term/vnc 终端画布区例外。
6. 新增中文文案 100% 过字表审计脚本（脚本复用 lv_font_cjk_16.c 头部 `--symbols` 串）。
7. 页面文件不再包含本地 `btn_new/label_new/status_set` 同名私有工厂（grep 归零）。

### 6.3 对波 1 / 波 2 已做打磨的兼容说明

| 资产 | 处置 |
|---|---|
| `ui_theme.h` | **原样保留**，是 ui_ds 的唯一取值来源；新增 4 个 tab 色宏（§4.2）属增量，不动既有取值。应用页 include 它的继续有效，迁移后多数页面可以不再直接 include（经组件间接消费） |
| `ui_notify.h/c` | **不变**。启动器红点走应用侧 provider（`ui_ds_badge_register`），不给 ui_notify 加 API；RING/ALARM 弹回链路不受迁移影响 |
| M1/M2 注册表 | **不变**。`ui_app_desc_t` 不加字段；shell 在 create 内部自建；on_show/on_hide/destroy 的应用回调签名不变，只多一行转调 |
| `ui_kbd.h` API | **不变**。ui_ds_textfield/modal 是它的消费者；候选栏（5.3.2）是唯一新增挂点，走增量 API |
| `ui_text.h` | 不变；ui_ds 的截断/字表逻辑优先复用 `ui_text_fit` |
| `ui_sessions` | 保留（term/vnc 池化覆盖层，8 行固定控件防碎片的语义成立）；v2.1 再评估是否 list 化 |
| 波 2 的交互修复成果 | 全部保留并升级为组件默认值：键盘避让几何（§14.4）、弹窗先关再执行（settings 先例）、按下态/聚焦描边（波 2a 规范）、按名快照（G2） |
| 迁移期间并存 | ui_ds 不依赖任何应用页，未迁移页照常编译；批量期每页独立提交、独立回归，出问题单页回滚 |

---

## 7. 附：组件库落地顺序内的自测壳

ui_ds.c 附带一个 `ui_ds_selftest(lv_obj_t *parent)`（挂 ui_selftest 的 P 段之后调用，
仅自测镜像编译）：依次铺 shell/list(含空态)/btn 五态/modal 确认+prompt，
串口输出各组件几何断言结果——组件库本身的回归不依赖某个应用页迁移，
试点页验收时它应先全绿。
