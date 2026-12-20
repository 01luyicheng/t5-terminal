/**
 * @file ui_ds.h
 * @brief 设计系统 v2 组件库（ui_ds）：页骨架/按钮/列表/弹窗/空态/提示行/格子
 *
 * 设计文档：docs/design_system_v2.md §3/§4。分层：应用页 → ui_ds →
 * ui_theme/ui_kbd/ui_text；ui_ds 不依赖任何应用页，未迁移页面照常编译。
 *
 * 纪律内置（应用想写错都难）：
 *   - 触控目标 >=40px（豁免：列表行 UI_ROW_H 34，既有批准口径；键盘键帽
 *     r10 起为 40px 已达标，不再是豁免项）；
 *   - 按钮 API 形状上禁传色值（语义枚举，见 ui_ds_btn_style_t）；
 *   - 按下态/禁用态/DOT 截断/弹窗遮罩/键盘避让 全部组件内实现；
 *   - 列表回调传 item 指针禁传行索引（G2 误删教训组件化；
 *     应用侧打开确认弹窗前仍应把关键字段快照进自己的缓冲——删除=按名非按位）；
 *   - 字表纪律：debug/自测构建下组件逐字核对 lv_font_cjk_16 字表（ui_ds_text_ok），
 *     缺字形打 PR_WARN（把 wip_weather SELF_REVIEW §7 的人工流程变成默认行为）。
 *
 * 弹层规矩（M1/M2 强制）：弹窗统一挂 shell 的 page 根容器（按需页天然满足
 * "只挂自身 page"；RESIDENT tab 页的 page 容器即 tab 容器，同样合法）——
 * "挂 screen"特例废除。
 */

#ifndef __UI_DS_H__
#define __UI_DS_H__

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"
#include "ui_theme.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 纪律常量（唯一合法尺寸档，组件强制） ---------------- */

#define UI_DS_BTN_H    40       /* 按钮唯一合法高度 */
#define UI_DS_BACK_W   60       /* 返回键宽：(252,0) 60x40 */
#define UI_DS_ROW_H    UI_ROW_H /* 列表行高（触控豁免既有口径） */
#define UI_DS_STATUS_H 24       /* 底部提示行高 */

/* 语义色枚举：状态行/提示行统一入口，禁止再传 0xhex */
typedef enum {
    UI_DS_ST_INFO = 0, /* UI_COL_TEXT_MID */
    UI_DS_ST_ACCENT,   /* UI_COL_ACCENT   */
    UI_DS_ST_OK,       /* UI_COL_OK       */
    UI_DS_ST_WARN,     /* UI_COL_WARN     */
    UI_DS_ST_ERR,      /* UI_COL_ERR_TEXT（只用于文字） */
    UI_DS_ST_DIM,      /* UI_COL_TEXT_LO  */
} ui_ds_st_t;

/**
 * @brief 字表纪律：核对 utf8 全部字符都在 lv_font_cjk_16 字表内
 *
 * UI_DS_TEXT_AUDIT_EN=1（自测/调试构建，见 ui_ds.c）时逐字查字形，缺字形打
 * PR_WARN("<glyph-miss> U+XXXX") 并返回 false；release 构建恒 true 零开销。
 * 组件内所有标签自动过检；应用直用 lv_label 的（自绘区）仍需自查。
 */
bool ui_ds_text_ok(const char *utf8);

/* ---------------- 页骨架 ui_ds_page_shell（§3.1） ---------------- */

/** 返回语义：按需页→启动器；启动器进入的 RESIDENT→回启动器；tab 页无返回 */
typedef enum {
    UI_DS_BACK_LAUNCHER = 0, /* 右上 60x40 "返回" → ui_app_launch(LAUNCHER)，
                              * on_hide 由注册表回调链自然执行（收键盘等） */
    UI_DS_BACK_CLOSE,        /* 右上 60x40 "关闭" → ui_app_launch(LAUNCHER)。
                              * media/files 等常驻页专用（ui_app_close 对
                              * RESIDENT 是 no-op，回启动器=前台切走、对象
                              * 常驻，"建一次反复显隐"语义不变） */
    UI_DS_BACK_NONE,         /* tab 页：无返回键 */
    UI_DS_BACK_CB,           /* 自定义（二级页回父页），on_back 必填 */
} ui_ds_back_t;

typedef struct {
    const char *title;            /* 页头标题（字表纪律由组件核对；常量串） */
    ui_ds_back_t back;
    void (*on_back)(void);        /* BACK_CB 时必填 */
    const char *primary_text;     /* 页头主操作槽（可选）：如 dl 的"历史" */
    void (*primary_cb)(void);     /* 主操作回调（无参） */
    /* 可选返回拦截器（M3.0 增量，设计文档迭代点）：返回键在"关弹窗"之后、
     * 默认导航之前调用；返回 false = 已处理、不执行默认导航。
     * 场景：memo 录音中按返回先弹挽留弹窗（见 ui_memo.c back_gate_cb） */
    bool (*back_gate)(void);
    const char *status0;          /* 初始状态行文案（on_show 复位用，可 NULL=空） */
} ui_ds_page_cfg_t;

typedef struct ui_ds_page ui_ds_page_t;

/**
 * @brief 建页骨架。parent = 注册表给的 page 容器（320x412）
 *
 * 布局（收敛全页差异）：header y0..40（标题 x8 垂直居中 | 主操作槽 | 返回键
 * (252,0) 60x40）；body y44..376（320x332，应用控件挂这里）；status y380..404
 * （TEXT_LO，DOT 截断）。返回键按下自动：先关本页弹窗（若开着）→ 再过
 * back_gate（若配）→ 否则执行 back 语义。
 * @note cfg 内字符串为引用语义（组件不拷贝），请传常量串/静态缓冲。
 */
ui_ds_page_t *ui_ds_page_shell(lv_obj_t *parent, const ui_ds_page_cfg_t *cfg);

lv_obj_t *ui_ds_page_body(ui_ds_page_t *pg);  /* 内容区容器（应用控件挂这里） */
/** 页根容器（320x412，M3.2 增量）：满页弹层（睡眠盒响铃弹层）挂它——与
 * modal 遮罩同层规矩（M1"弹层只挂自身 page"），盖住 header/status/body */
lv_obj_t *ui_ds_page_root(ui_ds_page_t *pg);
void ui_ds_page_set_title(ui_ds_page_t *pg, const char *title); /* 动态标题 */
/* 底部状态行（shell 拥有）：DOT 截断 + 语义色 */
void ui_ds_page_status(ui_ds_page_t *pg, const char *text, ui_ds_st_t st);
void ui_ds_page_status_fmt(ui_ds_page_t *pg, ui_ds_st_t st, const char *fmt, ...);

/** 生命周期一键接入：应用在注册表 on_show/on_hide 里各写一行。
 * on_hide 统一做：ui_kbd_unbind（若本页有输入框绑定过）+ 关闭本页弹窗 +
 * 清状态行——消灭"漏收键盘/回调悬垂"类历史 bug；on_show 统一做：状态行
 * 复位为 cfg->status0。 */
void ui_ds_page_on_show(ui_ds_page_t *pg);
void ui_ds_page_on_hide(ui_ds_page_t *pg);

/** 会话型专用：连接成功后工作区全屏接管（header/status 隐藏、body 铺满
 * 412）；断开/失败传 false 恢复。term/vnc/dl 的"连接后沉浸"统一走这里 */
void ui_ds_page_workspace(ui_ds_page_t *pg, bool immersive);

/** 删除整页：删 shell 根容器（连带弹窗/列表等全部子件）并释放 shell 结构。
 * 按需页 destroy 回调里调用，调用后 pg 指针不可再用。 */
void ui_ds_page_delete(ui_ds_page_t *pg);

/* ---------------- 按钮 ui_ds_btn（§3.2） ---------------- */

/**
 * 9 语义 style（每屏至多 1 个 PRIMARY 主操作；色值由组件内定，API 形状上
 * 堵死色板外颜色）：
 *   PRIMARY   UI_COL_PRIMARY 底白字（确定/主操作）
 *   SECONDARY UI_COL_BORDER  底白字（次操作/工具钮）
 *   GHOST     透明底 BORDER 描边 MID 字（返回键/弱操作）
 *   DANGER    UI_COL_DANGER  底白字（删除/放弃/重置）
 *   SUCCESS   UI_COL_OK_DEEP 底白字（"开启/运行中"状态；浅绿只用于文字）
 *   WARN      UI_COL_AMBER   底白字（M3.2 增量，仪表型"暂停/忙碌/取消"警示钮，
 *             §4.1 状态语义色"暂停/待机=WARN"的按钮承载）
 *   CARD      UI_COL_CARD   底白字（M3.3 增量，会话型键条键帽：term/vnc
 *             底部 ^C/^D/ESC/方向键 8 键原 UI_COL_CARD 底白字收编）
 *   TEAL      旧样式名，取值同 SECONDARY（石板灰次按钮）
 *   PURPLE    旧样式名，取值同 SECONDARY（石板灰次按钮）；需要表达"选中"：
 *             页面上没有 PRIMARY 主操作按钮时用 PRIMARY；有主操作按钮时用
 *             SECONDARY 表示选中、GHOST 表示未选（见下方色彩纪律）
 *   MUTED     UI_COL_DISABLED 底白字（可点的"停止"类灰钮——保留点按通道，
 *             与 ui_ds_btn_set_enabled(false) 的不可点禁用态区分：灰底但
 *             事件仍通）
 *
 * 色彩纪律（一屏之内按钮底色各表一个含义）：蓝 = 主操作/选中；
 * 绿 = 开启/运行中；橙 = 暂停/注意；红 = 录音/删除/危险；石板灰 = 其余
 * 次要操作；深灰 = 停止/不可用。不要再新增带色样式。同一屏有 PRIMARY 主操作
 * 按钮时，分段选择器（单选组）的选中态用 SECONDARY、未选态用 GHOST，否则
 * 一屏会出现多个蓝按钮、分不清哪个是主操作（计时器页、睡眠盒页按此执行）。
 */
typedef enum {
    UI_DS_BTN_PRIMARY = 0,
    UI_DS_BTN_SECONDARY,
    UI_DS_BTN_GHOST,
    UI_DS_BTN_DANGER,
    UI_DS_BTN_SUCCESS,
    UI_DS_BTN_WARN,
    UI_DS_BTN_CARD,   /* 键帽 */
    UI_DS_BTN_TEAL,   /* 旧样式名：同 SECONDARY */
    UI_DS_BTN_PURPLE, /* 旧样式名：同 SECONDARY */
    UI_DS_BTN_MUTED,  /* M3.5：可点灰钮（停止类，事件仍通） */
} ui_ds_btn_style_t;

/** 统一回调签名 void(*)(void *user_data)：user_data 取
 * lv_obj_get_user_data(btn)（应用建钮后 set_user_data 传入）。
 * 单一事件通道，消灭"双回调"类坑。 */
typedef void (*ui_ds_btn_cb_t)(void *user_data);

/** 行内/流式按钮：宽随文本自适应（左右 pad 12），高恒 40，x 由布局对齐 */
lv_obj_t *ui_ds_btn(lv_obj_t *parent, const char *text, ui_ds_btn_style_t style,
                    ui_ds_btn_cb_t cb);
/** 绝对坐标按钮：高恒 40（<40 一律抬到 40，触控纪律组件强制） */
lv_obj_t *ui_ds_btn_at(lv_obj_t *parent, int x, int y, int w, const char *text,
                       ui_ds_btn_style_t style, ui_ds_btn_cb_t cb);
/** 信息条/键条内嵌按钮（M3.3 增量，ui_ds_btn_at 的低高豁免变体）：
 * h 允许 24~39 豁免带（<24 仍抬到 24），仅限两类既有批准场景，勿作他用：
 *   1) 信息条 32 高规范内嵌按钮（波 2b/2c 审查口径：32 高信息条内的按钮
 *      不强制 40；term 会话/连接 72/80x32、vnc 会话/配置/连接 46/42/50x32）；
 *   2) 底部键条键帽（term/vnc 9 键条 34x32，键条区 y376..412 仅 36px，
 *      几何上放不下 40 高；ui_kbd 键帽 r10 起已达 40px，不再引用其旧豁免）。
 * style/按下态/白字/字表核对全走组件（与 40 高按钮同待遇）；h>=40 时等价
 * ui_ds_btn_at（仍建议直接用 ui_ds_btn_at）。 */
lv_obj_t *ui_ds_btn_bar_at(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                           ui_ds_btn_style_t style, ui_ds_btn_cb_t cb);
/** 禁用态：UI_COL_DISABLED 底 + TEXT_LO 字 + 清 CLICKABLE；启用恢复 style 底。
 * 替换各页手写"变灰/可点但无效"态机（pomo RING 教训） */
void ui_ds_btn_set_enabled(lv_obj_t *btn, bool en);
void ui_ds_btn_set_text(lv_obj_t *btn, const char *text);
/** 运行时切 style（M3.2 增量，仪表型三态钮）：主钮"开始/暂停/继续"、单选组
 * 选中态等按业务态切语义底色；文字色同步，禁用恢复也按新 style 取值 */
void ui_ds_btn_set_style(lv_obj_t *btn, ui_ds_btn_style_t style);

/* ---------------- 文本框 ui_ds_textfield（§3.3） ---------------- */

/** 单行文本框：PANEL 底、BORDER 常态描边、聚焦 PRIMARY 描边（波 2a 规范）。
 * 聚焦自动 ui_kbd_bind(ta)；登记到所属 page，on_hide 由 shell 统一 unbind
 * （键盘收起不再依赖每页自觉——§1.4 bug#1 根治点）。pg 可 NULL（无页骨架
 * 场景，键盘自理）。 */
lv_obj_t *ui_ds_textfield(ui_ds_page_t *pg, lv_obj_t *parent, int x, int y, int w, int h,
                          const char *placeholder, uint32_t max_len, bool password);

/** 取文本框内容：换行→空格（KV 纪律），安全截断到 buf 容量 */
char *ui_ds_textfield_text(lv_obj_t *ta, char *buf, uint32_t cap);

/* ---------------- 列表 ui_ds_list（§3.4） ---------------- */

typedef struct {
    const char *text;       /* 主文本（超长 DOT 截断，组件内建；常量/静态串） */
    const char *right;      /* 右侧副文本（大小/时刻），可 NULL */
    bool        danger_del; /* 行尾"删"钮（40x26 视觉，热区扩满行高） */
    void       *ud;         /* 应用数据（回调带回 item 本体，禁传行索引） */
} ui_ds_list_item_t;

typedef struct {
    const char *empty_text; /* 空态文案（NULL=默认"暂无内容"），自动挂摘 */
    const char *head_text;  /* 可选副头行（路径/容量），NULL=无 */
    void (*on_click)(const ui_ds_list_item_t *it); /* 点行 */
    void (*on_del)(const ui_ds_list_item_t *it);   /* 点行内"删" */
    /* 行内"编辑"钮（r11 增量，与 on_del 同签名）：非 NULL 时每行右侧画一个
     * 描边灰小钮（40x26，与行内"删"同尺寸同位规则），点击把该行 item 传给
     * on_edit；与 on_del 并存时"编辑"排在"删"左边。两个回调都空 = 行为与
     * 旧版完全一致。 */
    void (*on_edit)(const ui_ds_list_item_t *it);
} ui_ds_list_cfg_t;

typedef struct ui_ds_list ui_ds_list_t;

/** 建列表：行高恒 UI_ROW_H、行底 CARD、按下态 PRESSED、pad_row 3、容器
 * PANEL 底 BORDER 描边。几何由调用方给（x,y,w,h 相对 parent）。
 * @note cfg 为引用拷贝；item.text/right 指针同样引用应用侧存储。 */
ui_ds_list_t *ui_ds_list(ui_ds_page_t *pg, lv_obj_t *parent, int x, int y, int w, int h,
                         const ui_ds_list_cfg_t *cfg);

/** 重建列表（内部拷贝 items）。n==0 自动显示空态。弹窗打开期间调用安全：
 * 回调传 item 指针（重建后指针失效，应用须按名快照——G2 教训） */
void ui_ds_list_set_items(ui_ds_list_t *ls, const ui_ds_list_item_t *items, int n);
void ui_ds_list_clear(ui_ds_list_t *ls);                 /* 置空态 */
const ui_ds_list_item_t *ui_ds_list_item(ui_ds_list_t *ls, int idx); /* 只读访问 */
/** 副头行文本（容量/路径动态刷新；head 未建时首次调用自动建并压缩滚动区） */
void ui_ds_list_head_set(ui_ds_list_t *ls, const char *text);
/** 运行时改空态文案（如"无 TF 卡，备忘录不可用"）；NULL=恢复 cfg 默认 */
void ui_ds_list_set_empty_text(ui_ds_list_t *ls, const char *text);
/** 行高亮（M3.0 增量，设计文档迭代点）：回放/选中等激活态（UI_COL_PRIMARY 底）。
 * it=NULL 清除；set_items 重建后高亮失效，应用按业务键（名字）找回 item 再调 */
void ui_ds_list_set_active(ui_ds_list_t *ls, const ui_ds_list_item_t *it);
/** 删列表：删容器（连带行）并释放列表结构，调用后 ls 不可再用 */
void ui_ds_list_delete(ui_ds_list_t *ls);

/* ---------------- 弹窗 ui_ds_modal（§3.5，确认/prompt 两型） ---------------- */

typedef struct {
    const char *title;             /* 面板首行（TEXT_HI；常量串） */
    const char *msg;               /* 次行（danger=ERR_TEXT，否则 TEXT_MID）；
                                    * 可含 '\n' 分 2 行（每行 ≤17 汉字），组件按行数定高 */
    const char *ok_text;           /* NULL="确定" */
    bool        danger;            /* true：面板描边/确认钮 DANGER 红（删除/放弃/重置） */
    /* 确认钮宽（M3.6 增量，0=默认 UI_MODAL_BTN_W 72）：文案超过 4 个汉字时
     * 用它加宽（如"信任新指纹" 80px），取消钮自动左让 8px，右对齐不变；
     * 不设时按钮几何与旧版逐像素一致 */
    int         ok_w;
    void      (*on_ok)(void *ud);  /* 点确定（回调返回后弹窗自动关闭） */
    /* prompt 型专用（M3.1 增量）：点确定时组件在关弹窗【前】取输入文本传入
     * （换行→空格，同 ui_ds_textfield_text 口径）——on_ok 在关闭后执行，
     * 届时输入框已不可依赖：v0.12.1 起关闭为"100ms 淡出 + 延迟删"，回调
     * 执行时遮罩对象可能仍在淡出窗口内存活，但应用一律按已销毁对待（不得
     * 在回调里再访问弹窗内控件）。两者都给时 on_ok_text 优先 */
    void      (*on_ok_text)(const char *text, void *ud);
    void      (*on_cancel)(void *ud); /* 点取消/点遮罩/返回键（可 NULL=只关闭） */
    void       *ud;
    /* prompt 输入型：非 NULL 时面板改键盘避让布局（挂顶部 y=8，几何写死
     * 键盘顶 236（页内坐标）之下，不依赖键盘 show 时序——§14.4 教训内置） */
    const char *prompt_prefill;    /* 预填（重命名场景），NULL=空 */
    uint32_t    prompt_max;        /* 输入上限字节数 */
    /* prompt 输入掩码（备份口令等敏感输入）：true 时文本框按圆点显示；
     * 取值仍走 on_ok_text（ui_ds_textfield_text 不受掩码影响） */
    bool        prompt_password;
    /* prompt 快捷词行（M3.2 增量，kitchen 命名弹窗迁移）：非 NULL 且 n>0 时
     * 输入框下方画一行快捷词钮（点=整词填入输入框；空串词显示"无"=清空），
     * 面板自动加高到 184（底 192，仍 < 键盘顶 236，避让不破坏）。
     * 词数组与词串须静态存储（组件引用不拷贝） */
    const char *const *prompt_quick;
    int         prompt_quick_n;
    /* 内容用户区型（M3.1 增量，设计文档 §5.1 ui_dl 行"modal 支持 content
     * 用户区"）：content_h>0 时面板改"标题+内容区+底部按钮"三段布局（仍居中
     * y=110，面板高 content_h+92，content_h 上限 210 保证面板底不越页），内容
     * 容器经 ui_ds_modal_content() 取（列表型弹层把 ui_ds_list 挂进去，如
     * 下载历史）。底部按钮：on_ok 非空=确定+关闭，否则仅"关闭"（文本取
     * ok_text，NULL 默认"关闭"）；点遮罩/返回键=关闭（走 on_cancel 通道）。
     * prompt 字段非空时优先按 prompt 型。 */
    int         content_h;
} ui_ds_modal_cfg_t;

typedef struct ui_ds_modal ui_ds_modal_t;

/** 打开弹窗（确认型：300 宽面板居中 y=110 高 150，按钮 72x40；prompt 型：
 * 面板挂顶部键盘避让）。防重入：先关本页旧弹窗。遮罩=本页 320x412 黑 60%，
 * 点遮罩/返回键=取消。on_ok/on_cancel 均"先关弹窗再回调"（settings 先例）。
 * v0.12.1 弹入动效：遮罩 120ms 淡入、面板 150ms 上滑+淡入（纯样式动画）。
 * @note cfg 与其字符串为引用语义（组件拷贝 cfg 结构本身，不拷贝字符串），
 *       栈上 cfg 里的指针必须指向静态存储。 */
ui_ds_modal_t *ui_ds_modal_open(ui_ds_page_t *pg, const ui_ds_modal_cfg_t *cfg);
/** 关闭弹窗：v0.12.1 起 100ms 淡出后延迟删（屏蔽淡出窗口内的重复确认/取消
 * 回调）。幂等（重复关/已随页销毁均安全），调用后不要再用 m。 */
void ui_ds_modal_close(ui_ds_modal_t *m);    /* 幂等（重复关/已随页销毁均安全） */
bool ui_ds_modal_active(ui_ds_page_t *pg);   /* 返回键/业务回调先查它 */
/** prompt 型取输入内容（换行→空格）；非 prompt 弹窗返回 NULL */
char *ui_ds_modal_text(ui_ds_modal_t *m, char *buf, uint32_t cap);
/** content 型弹层取内容用户区容器（应用控件挂这里）；非 content 型返回 NULL */
lv_obj_t *ui_ds_modal_content(ui_ds_modal_t *m);

/* ---------------- 空态 / 加载态（§3.6） ---------------- */

/** 空态：主文案 TEXT_MID 居中（y=容器中-24）。不给图标（省字表核对负担）。
 * 铺满 parent，parent 建议是内容区容器 */
lv_obj_t *ui_ds_empty(lv_obj_t *parent, const char *text);
/** 两行空态：+ 副行 TEXT_LO（如"插入后自动检测，无需重启"） */
lv_obj_t *ui_ds_empty2(lv_obj_t *parent, const char *text, const char *sub);
/** 加载态：同空态 + "…"呼吸（250ms 透明度动画，低功耗） */
lv_obj_t *ui_ds_loading(lv_obj_t *parent, const char *text);

/* ---------------- 提示行（§3.7 + 任务补充） ---------------- */

/** body 内第二行上下文提示（DOT 截断，TEXT_MID；仅坐标不同于 shell 状态行） */
lv_obj_t *ui_ds_hint(lv_obj_t *parent, int x, int y, int w, const char *text);
/** 独立提示行（shell 状态行之外的带语义色行，如列表副头/自绘区提示） */
lv_obj_t *ui_ds_status_line(lv_obj_t *parent, int x, int y, int w, const char *text,
                            ui_ds_st_t st);
void ui_ds_status_line_set(lv_obj_t *line, const char *text, ui_ds_st_t st);

/* ---------------- 启动器格子 ui_ds_cell（§3.8，红点徽标） ---------------- */

/** 100x72 卡片：图标（montserrat_24 FA 区段）+ 16px 中文名 + 可选红点徽标。
 * extra_cb=NULL 时点击默认 ui_app_launch(app_id) */
lv_obj_t *ui_ds_cell(lv_obj_t *parent, const char *icon_sym, const char *name,
                     int app_id, void (*extra_cb)(int app_id));

/** 红点徽标：n>0 右上红点（>9 显"9+"）；n<=0 隐藏 */
void ui_ds_cell_set_badge(lv_obj_t *cell, int n);

/** 红点数据源：启动器注册 provider 表（如 UI_APP_ID_NOTE → 未听留言数）。
 * 数据源由应用提供，ui_notify 不改动（M1 规矩） */
typedef int (*ui_ds_badge_fn)(void);
void ui_ds_badge_register(int app_id, ui_ds_badge_fn fn);
/** 心跳刷新：按注册的 provider 逐格 set_badge（启动器 1s timer 调用） */
void ui_ds_badge_refresh(void);

/* ---------------- 导航行 ui_ds_nav_row（§3.9，中心页"名称……状态 >"） ------- */

#define UI_DS_NAV_H 48 /* 导航行高（组内行距 0；行间 1px 分隔线由组件绘制） */

/** 分组导航行：行高恒 UI_DS_NAV_H、全行可点（≥40 触控）、按下态 PRESSED。
 * 追加式定位：parent 非 flex 时第 N 行 y=N*48（调用方按行数给卡片高
 * n*UI_DS_NAV_H）；parent 为 flex 列时由布局接管位置。非首行自带 1px
 * 顶部分隔线（UI_COL_BORDER）。行内布局：名称 x12（16px，TEXT_HI）；
 * 状态值右对齐（TEXT_MID，宽上限 140，DOT 截断）；行尾 ">"（TEXT_LO）。
 * cb 经 LV_EVENT_CLICKED 触发，实参取 lv_obj_get_user_data(row)（应用
 * 自设，如子页枚举值）；cb=NULL 则组件不接线，应用可自行对该行
 * add_event_cb（沿用旧 lv_event_cb_t 回调，如打开既有覆盖层）。
 * 子件顺序 [分隔线?]名称/值/">"：set_value 按倒数第 2 个子件定位。 */
lv_obj_t *ui_ds_nav_row(lv_obj_t *parent, const char *title, ui_ds_btn_cb_t cb);

/** 更新状态值（NULL=清空；文本没变也直接 set，重绘抑制由调用方缓存） */
void ui_ds_nav_row_set_value(lv_obj_t *row, const char *text);

/* ---------------- 组件库自测壳（§7 附录） ---------------- */

/** 依次铺 shell/list(空态)/btn 五态/modal 两型，串口输出几何断言结果。
 * 仅供自测镜像接线（挂 ui_selftest 调用），交付固件不引用不执行 */
void ui_ds_selftest(lv_obj_t *parent);

#ifdef __cplusplus
}
#endif

#endif /* __UI_DS_H__ */
