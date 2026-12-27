/**
 * @file ui_ds.c
 * @brief 设计系统 v2 组件库实现（API 见 ui_ds.h，规范见 docs/design_system_v2.md §3）
 *
 * 实现要点（对齐设计文档）：
 * - 令牌唯一权威：色值/尺寸全部取自 ui_theme.h，本文件不再造第二取值表
 *   （图标字体与 FA 字形属于 LVGL 资产，不在此列）；
 * - 纪律内置：按下态/禁用态/触控 >=40/DOT 截断/弹窗遮罩/键盘避让/字表核对
 *   全部做在组件里，应用侧无法绕开；
 * - 结构体生命周期：pg/list/modal 结构体随各自根对象的 LV_EVENT_DELETE
 *   释放。LVGL 9 删除次序是「先给被删对象自身派发 DELETE，再递归删子」
 *   （lv_obj_tree.c obj_delete_core），即父结构先于子件清理释放——因此
 *   删页前必须先摘掉弹窗的 pg 反向引用（见 ui_ds_page_delete / 
 *   page_detach_modal），否则 scrim 的 DELETE 回调会写已释放的 pg；
 * - 弹窗挂 pg->root（M1"按需页弹层只挂自身 page"组件化）；"挂 screen"特例废除；
 * - prompt 弹窗键盘避让几何写死：软键盘 320x216 贴底（ui_kbd.c KBD_H），
 *   开启中文输入后候选栏再占 32 → 键盘顶 232（480-248），减状态栏 28 =
 *   页内最紧 y 204；prompt 面板挂顶部 y=8 高 170/184（底 178/192 < 204），
 *   不依赖键盘 show 时序（wip_wave3b §14.4 教训升级为所有输入弹窗的默认值）。
 */

#include "ui_ds.h"

#include "ui_app.h"  /* ui_app_launch / UI_APP_ID_LAUNCHER / UI_APP_ID_COUNT */
#include "ui_font.h" /* lv_font_cjk_16 */
#include "ui_kbd.h"  /* 键盘 bind/unbind/active_ta（ui_ds 是消费者） */

#include "tal_api.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ---------------- 字表审计开关 ----------------
 * 自测镜像（T5_BOOT_SELFTEST_ENABLE=1）或显式 -DUI_DS_TEXT_AUDIT=1 时开启；
 * 交付构建（=0）编译为常量 true，零开销。 */
#ifndef UI_DS_TEXT_AUDIT
#define UI_DS_TEXT_AUDIT 0
#endif

#if UI_DS_TEXT_AUDIT || T5_BOOT_SELFTEST_ENABLE
#define UI_DS_TEXT_AUDIT_EN 1
#else
#define UI_DS_TEXT_AUDIT_EN 0
#endif

/* prompt 弹窗键盘避让基准（推导见文件头注释）：软键盘顶的页内 y 坐标。
 * 关中文输入 236（264-28）；开中文输入含 32 候选栏最紧 204（232-28）。
 * 面板底 178/192 仍在其上方，保持安全。 */
#define DS_KBD_TOP_PAGE_Y 204

/* =========================================================
 * 公共小工具（全组件共用）
 * ========================================================= */

/** ui_ds_st_t → ui_theme 色值（唯一映射点，状态行/提示行共用） */
static uint32_t ds_col(ui_ds_st_t st)
{
    switch (st) {
    case UI_DS_ST_ACCENT: return UI_COL_ACCENT;
    case UI_DS_ST_OK:     return UI_COL_OK;
    case UI_DS_ST_WARN:   return UI_COL_WARN;
    case UI_DS_ST_ERR:    return UI_COL_ERR_TEXT;
    case UI_DS_ST_DIM:    return UI_COL_TEXT_LO;
    case UI_DS_ST_INFO:
    default:              return UI_COL_TEXT_MID;
    }
}

static void ds_check_bounds(lv_obj_t *parent, lv_obj_t *obj, int y, int h,
                            const char *name);

/** 无样式容器：remove_style_all + 定寸 + 不可滚（页根/弹窗遮罩/内容盒共用） */
static lv_obj_t *ds_deco(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *obj = lv_obj_create(parent);

    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, (int32_t)x, (int32_t)y);
    lv_obj_set_size(obj, (int32_t)w, (int32_t)h);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    ds_check_bounds(parent, obj, y, h, "ds_deco");
    return obj;
}

/* ---------------- 越界自检（防回潮，审计 10 号 §5.3 建议） ----------------
 * 组件层边界护栏：settings 页 row3 越界被裁、memo 动作行拦腰截断两次事故的
 * 共同缺口是组件不验 y+h 是否越过父内容高。工厂建完控件后调用本函数：越界
 * 只 PR_WARN（组件名/y/parent_h），【不拒绝创建】——正常但紧凑的布局不该被
 * 告警打断；滚动容器（LV_OBJ_FLAG_SCROLLABLE，如 settings 滚动重排 554>412）
 * 内 y 越出视口属正常，跳过检查。lv_obj_get_height 在建完后才返回设定值，
 * 故所有检查必须在对象 set_size 之后调用。 */
static void ds_check_bounds(lv_obj_t *parent, lv_obj_t *obj, int y, int h,
                            const char *name)
{
    int32_t parent_h;

    if (NULL == parent || NULL == obj) {
        return;
    }
    if (lv_obj_has_flag(parent, LV_OBJ_FLAG_SCROLLABLE)) {
        return; /* 滚动容器：y 越出视口正常（settings 滚动重排内容 554>412） */
    }
    parent_h = lv_obj_get_height(parent);
    if (parent_h > 0 && (int32_t)y + (int32_t)h > parent_h) {
        PR_WARN("<ds-overflow> %s y=%d h=%d 越过父高 %d（y+h=%d>parent_h=%d）",
                name, y, (int)h, (int)parent_h, y + (int)h, (int)parent_h);
    }
}

/** 标签：cjk_16 + DOT 截断（w>0 时）+ 不可点 + 字表审计 */
static lv_obj_t *ds_label(lv_obj_t *parent, int x, int y, int w, const char *text,
                          uint32_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);

    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    if (w > 0) {
        lv_obj_set_pos(lbl, (int32_t)x, (int32_t)y);
        lv_obj_set_width(lbl, (int32_t)w);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        /* 行高由字体决定（cjk_16 单行 16）；父高为滚动视口时豁免 */
        {
            int32_t lh = lv_obj_get_height(lbl);

            ds_check_bounds(parent, lbl, y, (lh > 0) ? (int)lh : 16, "ds_label");
        }
    }
    (void)ui_ds_text_ok(text);
    return lbl;
}

/* ---------------- 字表核对（ui_ds_text_ok） ---------------- */

#if UI_DS_TEXT_AUDIT_EN
/** 解一个 UTF-8 首字符，返回字节数（0=串尾），codepoint 带出 */
static int ds_utf8_next(const char *s, uint32_t *cp)
{
    const uint8_t c = (uint8_t)s[0];
    int n = 0;

    if (0 == c) {
        return 0;
    }
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    if ((c & 0xE0) == 0xC0) { n = 2; *cp = c & 0x1Fu; }
    else if ((c & 0xF0) == 0xE0) { n = 3; *cp = c & 0x0Fu; }
    else if ((c & 0xF8) == 0xF0) { n = 4; *cp = c & 0x07u; }
    else { *cp = c; return 1; /* 非法首字节，按原样报 */ }

    for (int i = 1; i < n && s[i]; i++) {
        *cp = (*cp << 6) | ((uint8_t)s[i] & 0x3Fu);
    }
    return n;
}

bool ui_ds_text_ok(const char *utf8)
{
    lv_font_glyph_dsc_t dsc;
    uint32_t cp = 0;
    bool ok = true;
    int step = 0;

    if (NULL == utf8) {
        return true;
    }
    while ((step = ds_utf8_next(utf8, &cp)) > 0) {
        /* 换行/回车/制表是布局控制字符，无字形属正常 */
        if ('\n' == cp || '\r' == cp || '\t' == cp) {
            utf8 += step;
            continue;
        }
        if (!lv_font_get_glyph_dsc(&lv_font_cjk_16, &dsc, cp, 0)) {
            PR_WARN("<glyph-miss> U+%04X", (unsigned)cp);
            ok = false;
        }
        utf8 += step;
    }
    return ok;
}
#else
bool ui_ds_text_ok(const char *utf8)
{
    (void)utf8;
    return true; /* release 构建：常量 true，零开销 */
}
#endif

/* =========================================================
 * 按钮（§3.2）
 * ========================================================= */

/**
 * 按钮 style 的底/字统一映射（唯一取值点，禁用恢复也走这里）。
 * 一屏之内按钮底色只允许以下几种，各表一个含义：
 *   蓝 = 主操作/选中；绿 = 开启/运行中；橙 = 暂停/注意；红 = 录音/删除/危险；
 *   石板灰 = 其余次要操作；深灰 = 停止/不可用。
 * TEAL / PURPLE 是旧样式名，保留只为不动调用点，取值并入石板灰。
 */
static void ds_btn_apply_style(lv_obj_t *btn, ui_ds_btn_style_t style)
{
    uint32_t bg = UI_COL_BORDER;
    uint32_t fg = UI_COL_BTN_TEXT;
    bool ghost = (UI_DS_BTN_GHOST == style);

    switch (style) {
    case UI_DS_BTN_PRIMARY:   bg = UI_COL_PRIMARY; fg = UI_COL_BTN_TEXT; break;
    case UI_DS_BTN_SECONDARY: bg = UI_COL_BORDER;  fg = UI_COL_BTN_TEXT; break;
    case UI_DS_BTN_GHOST:     bg = UI_COL_CARD;    fg = UI_COL_TEXT_MID; break;
    case UI_DS_BTN_DANGER:    bg = UI_COL_DANGER;  fg = UI_COL_BTN_TEXT; break;
    case UI_DS_BTN_SUCCESS:   bg = UI_COL_OK_DEEP; fg = UI_COL_BTN_TEXT; break;
    case UI_DS_BTN_WARN:      bg = UI_COL_AMBER;   fg = UI_COL_BTN_TEXT; break;
    case UI_DS_BTN_CARD:      bg = UI_COL_CARD;    fg = UI_COL_BTN_TEXT; break;
    case UI_DS_BTN_TEAL:      bg = UI_COL_BORDER;  fg = UI_COL_BTN_TEXT; break;
    case UI_DS_BTN_PURPLE:    bg = UI_COL_BORDER;  fg = UI_COL_BTN_TEXT; break;
    case UI_DS_BTN_MUTED:     bg = UI_COL_DISABLED; fg = UI_COL_BTN_TEXT; break;
    default: break;
    }

    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, ghost ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(btn, lv_color_hex(fg), 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_border_width(btn, ghost ? 1 : 0, 0);
}

static void ds_btn_event_cb(lv_event_t *e)
{
    ui_ds_btn_cb_t cb = (ui_ds_btn_cb_t)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_target(e);

    if (NULL != cb) {
        cb(lv_obj_get_user_data(btn)); /* user_data = 应用数据（签名纪律见头文件） */
    }
}

static lv_obj_t *ds_btn_build(lv_obj_t *parent, int x, int y, int w, const char *text,
                              ui_ds_btn_style_t style, ui_ds_btn_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl = NULL;

    if (w > 0) {
        lv_obj_set_pos(btn, (int32_t)x, (int32_t)y);
        lv_obj_set_size(btn, (int32_t)w, UI_DS_BTN_H); /* 高度恒 40，触控纪律 */
    } else {
        lv_obj_set_size(btn, LV_SIZE_CONTENT, UI_DS_BTN_H); /* 流式：宽随文本 */
        lv_obj_set_style_pad_left(btn, 12, 0);
        lv_obj_set_style_pad_right(btn, 12, 0);
    }
    lv_obj_set_style_radius(btn, UI_RADIUS, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_top(btn, 0, 0);
    lv_obj_set_style_pad_bottom(btn, 0, 0);

    ds_btn_apply_style(btn, style);
    /* 按下态一次写死（wifi/bt 缺按下态的问题在组件层消失）+ 按下位移反馈
     * （惊艳包 B）：translate 是渲染期平移，不触发布局，零成本 */
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_translate_y(btn, 2, LV_STATE_PRESSED);

    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_obj_get_style_text_color(btn, 0), 0);
    /* style 存进 label 的 user_data（label 的该字段应用不使用），禁用态恢复用 */
    lv_obj_set_user_data(lbl, (void *)(intptr_t)style);
    lv_obj_center(lbl);
    (void)ui_ds_text_ok(text);

    if (NULL != cb) {
        lv_obj_add_event_cb(btn, ds_btn_event_cb, LV_EVENT_CLICKED, (void *)cb);
    }
    return btn;
}

lv_obj_t *ui_ds_btn(lv_obj_t *parent, const char *text, ui_ds_btn_style_t style,
                    ui_ds_btn_cb_t cb)
{
    return ds_btn_build(parent, 0, 0, 0, text, style, cb);
}

lv_obj_t *ui_ds_btn_at(lv_obj_t *parent, int x, int y, int w, const char *text,
                       ui_ds_btn_style_t style, ui_ds_btn_cb_t cb)
{
    lv_obj_t *btn = ds_btn_build(parent, x, y, w, text, style, cb);

    if (w > 0) {
        ds_check_bounds(parent, btn, y, UI_DS_BTN_H, "ui_ds_btn_at");
    }
    return btn;
}

lv_obj_t *ui_ds_btn_bar_at(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                           ui_ds_btn_style_t style, ui_ds_btn_cb_t cb)
{
    lv_obj_t *btn = ds_btn_build(parent, x, y, w, text, style, cb);

    /* 豁免带 clamp：24 以下仍抬 24（再小按不中），40 及以上归位标准高。
     * 场景豁免口径见 ui_ds.h 本函数注释（信息条 32 高规范 / 键条键帽） */
    if (h < 24) {
        h = 24;
    } else if (h > UI_DS_BTN_H) {
        h = UI_DS_BTN_H;
    }
    lv_obj_set_size(btn, (int32_t)w, (int32_t)h);
    ds_check_bounds(parent, btn, y, h, "ui_ds_btn_bar_at");
    return btn;
}

/** 禁用态：DISABLED 底 + TEXT_LO 字 + 清 CLICKABLE（点了没反应→不可点感）；
 * 启用恢复按 label user_data 里寄存的 style 重取底/字色 */
static void ds_btn_set_disabled(lv_obj_t *btn, bool off)
{
    lv_obj_t *lbl = (lv_obj_get_child_cnt(btn) > 0) ? lv_obj_get_child(btn, 0) : NULL;
    ui_ds_btn_style_t style = UI_DS_BTN_SECONDARY;

    if (NULL != lbl) {
        style = (ui_ds_btn_style_t)(intptr_t)lv_obj_get_user_data(lbl);
    }

    if (off) {
        lv_obj_remove_flag(btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_DISABLED), 0);
        if (NULL != lbl) {
            lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_LO), 0);
        }
    } else {
        ds_btn_apply_style(btn, style);
        if (NULL != lbl) {
            lv_obj_set_style_text_color(lbl, lv_obj_get_style_text_color(btn, 0), 0);
        }
        lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    }
}

void ui_ds_btn_set_enabled(lv_obj_t *btn, bool en)
{
    if (NULL == btn) {
        return;
    }
    ds_btn_set_disabled(btn, !en);
}

void ui_ds_btn_set_text(lv_obj_t *btn, const char *text)
{
    lv_obj_t *lbl = NULL;

    if (NULL == btn) {
        return;
    }
    lbl = (lv_obj_get_child_cnt(btn) > 0) ? lv_obj_get_child(btn, 0) : NULL;
    if (NULL != lbl) {
        lv_label_set_text(lbl, text);
        lv_obj_center(lbl); /* 文本宽度变化后保持居中（仪表型三态钮 2~3 字切换） */
        (void)ui_ds_text_ok(text);
    }
}

void ui_ds_btn_set_style(lv_obj_t *btn, ui_ds_btn_style_t style)
{
    lv_obj_t *lbl = NULL;

    if (NULL == btn) {
        return;
    }
    ds_btn_apply_style(btn, style);
    lbl = (lv_obj_get_child_cnt(btn) > 0) ? lv_obj_get_child(btn, 0) : NULL;
    if (NULL != lbl) {
        /* style 寄存进 label user_data（禁用恢复按新 style 取值）+ 文字色同步 */
        lv_obj_set_user_data(lbl, (void *)(intptr_t)style);
        lv_obj_set_style_text_color(lbl, lv_obj_get_style_text_color(btn, 0), 0);
    }
}

/* =========================================================
 * 页骨架（§3.1）
 * ========================================================= */

struct ui_ds_modal;

struct ui_ds_page {
    lv_obj_t *root;        /* 挂 parent 的无样式容器，全部子件（含弹窗）挂它 */
    lv_obj_t *header;
    lv_obj_t *body;
    lv_obj_t *status_lbl;
    lv_obj_t *primary_btn;
    ui_ds_page_cfg_t cfg;  /* 引用语义：字符串须静态存储 */
    struct ui_ds_modal *modal; /* 本页当前弹窗（0/1 个，防重入） */
    bool kbd_bound;        /* 本页建过输入框（可能 bind 过键盘，on_hide 统一收） */
    bool immersive;        /* workspace 全屏接管态 */
    char status_buf[96];   /* status_fmt 的格式化缓冲 */
};

static void shell_back_cb(void *user_data);
static void modal_cancel_exec(ui_ds_modal_t *m);
static void page_detach_modal(ui_ds_page_t *pg);

/** pg 结构随 root 的 DELETE 释放（LVGL 9 先给 root 自身派发 DELETE 再递归
 * 删子件；删页前 page_detach_modal 已摘掉弹窗对 pg 的反向引用） */
static void shell_root_delete_cb(lv_event_t *e)
{
    ui_ds_page_t *pg = (ui_ds_page_t *)lv_event_get_user_data(e);

    lv_free(pg);
}

/** 主操作槽转发：只执行 cfg.primary_cb（与返回键分流，避免误导航） */
static void shell_primary_fwd_cb(void *user_data)
{
    ui_ds_page_t *pg = (ui_ds_page_t *)user_data;

    if (NULL != pg && NULL != pg->cfg.primary_cb) {
        pg->cfg.primary_cb();
    }
}

ui_ds_page_t *ui_ds_page_shell(lv_obj_t *parent, const ui_ds_page_cfg_t *cfg)
{
    ui_ds_page_t *pg = (ui_ds_page_t *)lv_malloc_zeroed(sizeof(ui_ds_page_t));

    pg->cfg = *cfg;
    pg->root = ds_deco(parent, 0, 0, 320, 412);
    lv_obj_add_event_cb(pg->root, shell_root_delete_cb, LV_EVENT_DELETE, pg);

    pg->header = ds_deco(pg->root, 0, 0, 320, 40);
    if (NULL != cfg->title) {
        /* 标题用 24px 标题字体；宽度给到右侧按钮之前（无主操作槽时到返回键之前），
         * DOT 截断 */
        int tw = (NULL != cfg->primary_text) ? 158 : 232;
        lv_obj_t *title = ds_label(pg->header, 0, 0, 0, cfg->title, UI_COL_ACCENT);

        lv_obj_set_style_text_font(title, UI_FONT_TITLE, 0);
        lv_obj_set_pos(title, UI_PAD_PAGE, 5);
        lv_obj_set_width(title, tw);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    }
    if (NULL != cfg->primary_text) {
        pg->primary_btn = ui_ds_btn_at(pg->header, 178, 0, 64, cfg->primary_text,
                                       UI_DS_BTN_SECONDARY, shell_primary_fwd_cb);
        lv_obj_set_user_data(pg->primary_btn, pg);
    }
    switch (cfg->back) {
    case UI_DS_BACK_LAUNCHER:
    case UI_DS_BACK_CLOSE:
    case UI_DS_BACK_CB: {
        lv_obj_t *back = ui_ds_btn_at(pg->header, 252, 0, UI_DS_BACK_W,
                                      (UI_DS_BACK_CLOSE == cfg->back) ? "关闭" : "返回",
                                      UI_DS_BTN_GHOST, shell_back_cb);
        lv_obj_set_user_data(back, pg);
        break;
    }
    default: /* UI_DS_BACK_NONE：tab 页无返回键 */
        break;
    }

    pg->body = ds_deco(pg->root, 0, 44, 320, 332);
    pg->status_lbl = ds_label(pg->root, 8, 380, 304,
                              (NULL != cfg->status0) ? cfg->status0 : "", UI_COL_TEXT_LO);
    /* 高度固定 20（单行）：ds_label 只定宽、高度随内容走，长文案会自动换行
     * 成两行、第二行掉出屏幕底（页高 412，y380+40 越界，r5b 实测 [8,448
     * 311,487]）；固定高度后 DOT 截断按宽生效，超长文案一律单行 */
    lv_obj_set_height(pg->status_lbl, 20);
    return pg;
}

lv_obj_t *ui_ds_page_body(ui_ds_page_t *pg)
{
    return (NULL != pg) ? pg->body : NULL;
}

lv_obj_t *ui_ds_page_root(ui_ds_page_t *pg)
{
    return (NULL != pg) ? pg->root : NULL;
}

void ui_ds_page_set_title(ui_ds_page_t *pg, const char *title)
{
    if (NULL == pg || NULL == pg->header || 0 == lv_obj_get_child_cnt(pg->header)) {
        return;
    }
    /* 子 0 = 标题标签（建页时最先创建，与有无主操作槽/返回键无关） */
    lv_obj_t *lbl = lv_obj_get_child(pg->header, 0);

    if (NULL != lbl && lv_obj_check_type(lbl, &lv_label_class)) {
        lv_label_set_text(lbl, title);
        (void)ui_ds_text_ok(title);
    }
}

void ui_ds_page_status(ui_ds_page_t *pg, const char *text, ui_ds_st_t st)
{
    if (NULL == pg || NULL == pg->status_lbl) {
        return;
    }
    lv_label_set_text(pg->status_lbl, (NULL != text) ? text : "");
    lv_obj_set_style_text_color(pg->status_lbl, lv_color_hex(ds_col(st)), 0);
    (void)ui_ds_text_ok(text);
}

void ui_ds_page_status_fmt(ui_ds_page_t *pg, ui_ds_st_t st, const char *fmt, ...)
{
    va_list ap;

    if (NULL == pg) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(pg->status_buf, sizeof(pg->status_buf), fmt, ap);
    va_end(ap);
    ui_ds_page_status(pg, pg->status_buf, st);
}

void ui_ds_page_on_show(ui_ds_page_t *pg)
{
    if (NULL == pg) {
        return;
    }
    /* 状态行复位为初始文案（cfg->status0，NULL=空） */
    ui_ds_page_status(pg, pg->cfg.status0, UI_DS_ST_DIM);
}

void ui_ds_page_on_hide(ui_ds_page_t *pg)
{
    if (NULL == pg) {
        return;
    }
    /* 键盘收起不再依赖每页自觉：本页建过输入框（可能 bind 过）就统一 unbind */
    if (pg->kbd_bound) {
        ui_kbd_unbind();
    }
    if (NULL != pg->modal) {
        /* P2-5（复查 36）：离开页 = 取消弹窗，与返回键路径（下方
         * "点返回=取消弹窗"）语义一致。原用 ui_ds_modal_close 只关弹窗、
         * 不跑应用 on_cancel，ui_dl 等依赖 on_cancel 清 s_hist_modal/
         * s_hist_list 的应用会留下悬垂静态指针（当前靠 destroy 兜底，
         * 一旦某页改为 on_hide 不销毁即触发）。modal_cancel_exec 幂等：
         * 淡出中（closing）空操作，on_cancel 为 NULL 时只关。 */
        modal_cancel_exec(pg->modal);
    }
    ui_ds_page_status(pg, "", UI_DS_ST_DIM); /* 清状态行 */
}

void ui_ds_page_workspace(ui_ds_page_t *pg, bool immersive)
{
    if (NULL == pg || pg->immersive == immersive) {
        return;
    }
    pg->immersive = immersive;
    if (immersive) {
        lv_obj_add_flag(pg->header, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(pg->status_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(pg->body, 0, 0);
        lv_obj_set_size(pg->body, 320, 412);
    } else {
        lv_obj_remove_flag(pg->header, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(pg->status_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(pg->body, 0, 44);
        lv_obj_set_size(pg->body, 320, 332);
    }
}

void ui_ds_page_delete(ui_ds_page_t *pg)
{
    if (NULL == pg) {
        return;
    }
    /* P0 前置（19 号复核 §2.2）：LVGL 9 删除次序是「先给 root 自身派发
     * DELETE（shell_root_delete_cb 里 lv_free(pg)），再递归删子件」。页上
     * 挂着弹窗时，scrim 的 DELETE 回调（modal_scrim_delete_cb）会读
     * m->pg->modal——此时 pg 已释放 → 悬垂写。删页前先摘掉弹窗的反向
     * 引用（m 结构本身随 scrim 在 root 递归删除中一并释放），删页路径才
     * 能安全接通（ON_DEMAND 退出即销毁，弹窗开着按返回是常见路径）。 */
    page_detach_modal(pg);
    lv_obj_delete(pg->root); /* DELETE 回调里 lv_free(pg)，调用后 pg 不可再用 */
}

/** 返回键统一语义：先关弹窗（弹窗打开时按返回=关弹窗）→ 再过 back_gate
 * （false=已拦截，如录音挽留）→ 最后执行 back 导航 */
static void shell_back_cb(void *user_data)
{
    ui_ds_page_t *pg = (ui_ds_page_t *)user_data;

    if (NULL == pg) {
        return;
    }
    if (NULL != pg->modal) {
        modal_cancel_exec(pg->modal); /* 点返回=取消弹窗（on_cancel 可 NULL=只关） */
        return;
    }
    if (NULL != pg->cfg.back_gate && !pg->cfg.back_gate()) {
        return; /* 拦截器已处理（如录音挽留弹窗） */
    }
    switch (pg->cfg.back) {
    case UI_DS_BACK_LAUNCHER:
        /* 按需页返回 = 真正退出（P1 生命周期修复）：先请求关闭当前前台应用
         * （BACK_LAUNCHER 只被 7 个 ON_DEMAND 页使用），再回启动器。拆页由
         * ui_app_launch → __app_switch_to 统一执行（离开即销毁），业务状态
         * 归属业务模块（28 号报告枚举表）；RESIDENT 误用时 close 为 no-op，
         * 行为退回原"只切页"，安全。 */
        (void)ui_app_close(ui_app_current_app());
        ui_app_launch(UI_APP_ID_LAUNCHER);
        break;
    case UI_DS_BACK_CLOSE:
        /* 常驻页（media/files）"关闭"：对象不销毁，只切回启动器 */
        ui_app_launch(UI_APP_ID_LAUNCHER);
        break;
    case UI_DS_BACK_CB:
        if (NULL != pg->cfg.on_back) {
            pg->cfg.on_back();
        }
        break;
    default:
        break;
    }
}

/* =========================================================
 * 弹窗（§3.5）
 * ========================================================= */

struct ui_ds_modal {
    ui_ds_page_t *pg;
    ui_ds_modal_cfg_t cfg; /* 引用语义：字符串须静态存储 */
    lv_obj_t *scrim;
    lv_obj_t *ta;          /* prompt 型输入框，确认/content 型 NULL */
    lv_obj_t *content;     /* content 型内容用户区，其余 NULL */
    bool closing;          /* 淡出删除中（惊艳包 B）：close 幂等 + 回调不重入 */
};

/** 删页前置：摘掉本页弹窗对 pg 的反向引用（ui_ds_page_delete 调用）。
 * 置空后 modal_scrim_delete_cb 只走「判 NULL → lv_free(m)」分支，
 * 不再触碰已释放的 pg。m 本身随 scrim 挂在页根下，root 删除时连带回收。 */
static void page_detach_modal(ui_ds_page_t *pg)
{
    if (NULL == pg || NULL == pg->modal) {
        return;
    }
    pg->modal->pg = NULL;
    pg->modal = NULL;
}

/* ---------- 弹窗动效（惊艳包 B，全部 modal 动画 exec 集中此处） ---------- */

static void modal_panel_y_anim_cb(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, v);
}

static void modal_panel_opa_anim_cb(void *var, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

/* 弹窗延迟删除动画（惊艳包 B）：exec 空转只做 100ms 载体，ready_cb 删 scrim
 * （DELETE 回调清 pg->modal + free m）。var 即 scrim，ready_cb 取回 */
static void modal_del_anim_exec_cb(void *var, int32_t v)
{
    (void)var;
    (void)v;
}

static void modal_del_anim_ready_cb(lv_anim_t *a)
{
    /* lv_anim_t 结构体公开（v9.1 无 getter），var 即 scrim */
    lv_obj_delete((lv_obj_t *)a->var);
}

/** modal 结构随 scrim 的 DELETE 释放；先摘 pg->modal（此时 pg 必存活）。
 * pg->modal==m 才摘：防重入 open 已把 pg->modal 换成新弹窗时，旧弹窗的
 * 延迟删除不得清掉新注册 */
static void modal_scrim_delete_cb(lv_event_t *e)
{
    ui_ds_modal_t *m = (ui_ds_modal_t *)lv_event_get_user_data(e);

    if (NULL != m && NULL != m->pg && m->pg->modal == m) {
        m->pg->modal = NULL;
    }
    lv_free(m);
}

/** prompt 输入框聚焦 → 唤键盘（键盘义务登记到页，on_hide 统一收） */
static void modal_ta_focus_cb(lv_event_t *e)
{
    lv_obj_t *ta = lv_event_get_target(e);
    ui_ds_modal_t *m = (ui_ds_modal_t *)lv_event_get_user_data(e);

    if (NULL != m && NULL != m->pg) {
        m->pg->kbd_bound = true;
    }
    ui_kbd_bind(ta);
}

/** 输入框建置（prompt 型）：波 2a 规范——PANEL 底/常态 BORDER 描边/聚焦 PRIMARY */
static lv_obj_t *modal_ta_build(ui_ds_modal_t *m, lv_obj_t *parent, int x, int y,
                                int w, int h, const char *placeholder, uint32_t max_len)
{
    lv_obj_t *ta = lv_textarea_create(parent);

    lv_obj_set_pos(ta, (int32_t)x, (int32_t)y);
    lv_obj_set_size(ta, (int32_t)w, (int32_t)h);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_max_length(ta, max_len);
    if (NULL != placeholder) {
        lv_textarea_set_placeholder_text(ta, placeholder);
        (void)ui_ds_text_ok(placeholder);
    }
    lv_obj_set_style_bg_color(ta, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(UI_COL_PRIMARY), LV_STATE_FOCUSED);
    lv_obj_set_style_radius(ta, UI_RADIUS, 0);
    lv_obj_set_style_text_font(ta, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(ta, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_add_event_cb(ta, modal_ta_focus_cb, LV_EVENT_FOCUSED, m);
    return ta;
}

static void modal_ok_btn_cb(void *user_data)
{
    ui_ds_modal_t *m = (ui_ds_modal_t *)user_data;
    void (*on_ok)(void *ud) = NULL;
    void (*on_ok_text)(const char *text, void *ud) = NULL;
    void *ud = NULL;
    char textbuf[96];

    if (NULL == m || m->closing) {
        return; /* 淡出中：按钮仍在屏上 100ms，连点不重入（惊艳包 B） */
    }
    /* prompt 型带 on_ok_text：先取走输入文本（close 后输入框已随遮罩销毁），
     * 再走"先关弹窗再执行业务"的统一顺序 */
    if (NULL != m->ta && NULL != m->cfg.on_ok_text) {
        ui_ds_textfield_text(m->ta, textbuf, sizeof(textbuf));
        on_ok_text = m->cfg.on_ok_text;
        ud = m->cfg.ud;
        ui_ds_modal_close(m); /* settings 先例：先关弹窗再执行业务 */
        if (NULL != on_ok_text) {
            on_ok_text(textbuf, ud);
        }
        return;
    }
    on_ok = m->cfg.on_ok; /* 先取走回调（close 后 m 已释放） */
    ud = m->cfg.ud;
    ui_ds_modal_close(m); /* settings 先例：先关弹窗再执行业务 */
    if (NULL != on_ok) {
        on_ok(ud);
    }
}

static void modal_cancel_exec(ui_ds_modal_t *m)
{
    void (*on_cancel)(void *ud) = NULL;
    void *ud = NULL;

    if (NULL == m || m->closing) {
        return; /* 淡出中：遮罩/取消/返回键连点不重入 */
    }
    on_cancel = m->cfg.on_cancel; /* 先取走回调（close 后 m 已释放） */
    ud = m->cfg.ud;
    ui_ds_modal_close(m); /* 先关再回调 */
    if (NULL != on_cancel) {
        on_cancel(ud);
    }
}

static void modal_cancel_btn_cb(void *user_data)
{
    modal_cancel_exec((ui_ds_modal_t *)user_data);
}

/** 遮罩点击=取消（遮罩 CLICKABLE 吃掉下层点击） */
static void modal_scrim_cb(lv_event_t *e)
{
    modal_cancel_exec((ui_ds_modal_t *)lv_event_get_user_data(e));
}

/* prompt 快捷词钮（M3.2，kitchen 命名弹窗迁移）：点=整词填入输入框（空串词
 * =清空）。走 LV_EVENT 通道（user_data=m），词指针经 btn user_data 传递——
 * ui_ds_btn 的 cb 机制占用 btn user_data 且 label user_data 已被 style 寄存，
 * 故建钮时 cb 传 NULL 不占用，词由这里取 */
static void modal_quick_event_cb(lv_event_t *e)
{
    ui_ds_modal_t *m = (ui_ds_modal_t *)lv_event_get_user_data(e);
    const char *word = (const char *)lv_obj_get_user_data(lv_event_get_target(e));

    if (NULL != m && NULL != m->ta && NULL != word) {
        lv_textarea_set_text(m->ta, word);
    }
}

ui_ds_modal_t *ui_ds_modal_open(ui_ds_page_t *pg, const ui_ds_modal_cfg_t *cfg)
{
    ui_ds_modal_t *m = NULL;
    lv_obj_t *panel = NULL;
    bool prompt = (NULL != cfg->prompt_prefill || 0 != cfg->prompt_max || cfg->prompt_password);
    bool quick_row = (prompt && NULL != cfg->prompt_quick && cfg->prompt_quick_n > 0);
    bool content_mode = (!prompt && cfg->content_h > 0);
    int panel_y = prompt ? 8 : 110;
    /* prompt 键盘避让基准：面板底 170/184 < 键盘顶 204（DS_KBD_TOP_PAGE_Y，IME，
     * 快捷词行占 46 加高（输入框 y34 h44 底 78，词行 y86 h40 底 126，按钮
     * y136..176），避让余量不破坏 */
    int panel_h = prompt ? (quick_row ? 184 : 170)
                         : (content_mode ? (cfg->content_h + 92) : 150);
    lv_obj_t *ok = NULL;
    lv_obj_t *cancel = NULL;
    lv_obj_t *clbl = NULL;

    if (NULL == pg || NULL == cfg) {
        return NULL;
    }
    if (NULL != pg->modal) {
        ui_ds_modal_close(pg->modal); /* 防重入：先关旧弹窗 */
    }

    m = (ui_ds_modal_t *)lv_malloc_zeroed(sizeof(ui_ds_modal_t));
    m->pg = pg;
    m->cfg = *cfg;
    pg->modal = m;

    /* 遮罩 = 本页 320x412 满幅黑 60%，CLICKABLE 吃掉下层点击（挂 pg->root，
     * M1"按需页弹层只挂自身 page"组件化；挂 screen 特例废除） */
    m->scrim = ds_deco(pg->root, 0, 0, 320, 412);
    lv_obj_set_style_bg_color(m->scrim, lv_color_black(), 0); /* 黑 60%（UI_MODAL_SCRIM_OPA） */
    lv_obj_set_style_bg_opa(m->scrim, UI_MODAL_SCRIM_OPA, 0);
    lv_obj_add_flag(m->scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(m->scrim, modal_scrim_cb, LV_EVENT_CLICKED, m);
    lv_obj_add_event_cb(m->scrim, modal_scrim_delete_cb, LV_EVENT_DELETE, m);

    panel = ds_deco(m->scrim, 10, panel_y, UI_MODAL_PANEL_W, panel_h);
    lv_obj_set_style_bg_color(panel, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    /* 危险弹窗红描边，普通确认主色描边（memo 现状口径收编） */
    lv_obj_set_style_border_color(panel,
                                  lv_color_hex(cfg->danger ? UI_COL_DANGER : UI_COL_PRIMARY), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_radius(panel, UI_RADIUS_MODAL, 0);

    if (NULL != cfg->title) {
        ds_label(panel, 10, 8, 280, cfg->title, UI_COL_TEXT_HI);
    }

    if (prompt) {
        /* 键盘避让几何写死（DS_KBD_TOP_PAGE_Y=204，IME 候选栏激活最紧）：面板 y8 h170/184（底
         * 178/192），输入框/按钮全在键盘之上，不依赖键盘 show 时序 */
        m->ta = modal_ta_build(m, panel, 10, 34, 280, 44, cfg->prompt_prefill,
                               (0 != cfg->prompt_max) ? cfg->prompt_max : 64);
        if (cfg->prompt_password) {
            /* 备份口令等敏感输入：只改显示，on_ok_text 仍拿到明文 */
            lv_textarea_set_password_mode(m->ta, true);
        }
        if (NULL != cfg->prompt_prefill) {
            lv_textarea_set_text(m->ta, cfg->prompt_prefill);
        }
        if (quick_row) {
            int qn = (cfg->prompt_quick_n > 6) ? 6 : cfg->prompt_quick_n;

            for (int k = 0; k < qn; k++) {
                const char *word = cfg->prompt_quick[k];
                lv_obj_t *b = ui_ds_btn_at(panel, 8 + k * 46, 86, 42,
                                           (NULL != word && '\0' != word[0]) ? word : "无",
                                           UI_DS_BTN_GHOST, NULL);

                lv_obj_set_user_data(b, (void *)word); /* modal_quick_event_cb 取词 */
                lv_obj_add_event_cb(b, modal_quick_event_cb, LV_EVENT_CLICKED, m);
            }
        }
    } else if (content_mode) {
        /* 内容用户区型（M3.1）：标题下留整块内容区（列表弹层挂 ui_ds_list） */
        m->content = ds_deco(panel, 10, 30, UI_MODAL_PANEL_W - 20, cfg->content_h);
    } else if (NULL != cfg->msg) {
        lv_obj_t *ml = ds_label(panel, 10, 46, 280, cfg->msg,
                                cfg->danger ? UI_COL_ERR_TEXT : UI_COL_TEXT_MID);

        /* 显式 '\n' 分行的正文：DOT 单行会把第 2 行之后全点掉，改按行宽换行
         * 并按行数定高。面板高 150，正文区 y46..102 = 56px，只放得下 2 行
         * （2*20=40，底 86 < 按钮 y102）；调用方须保证每行 ≤17 汉字（280px）。 */
        if (NULL != ml && NULL != strchr(cfg->msg, '\n')) {
            int lines = 1;
            int lh = (int)lv_font_get_line_height(&lv_font_cjk_16);
            const char *p = NULL;

            for (p = cfg->msg; '\0' != *p; p++) {
                if ('\n' == *p && lines < 2) {
                    lines++;
                }
            }
            lv_label_set_long_mode(ml, LV_LABEL_LONG_WRAP);
            lv_obj_set_height(ml, (int32_t)(lines * lh));
            ds_check_bounds(panel, ml, 46, lines * lh, "modal msg");
        }
    }

    {
        /* 确认钮宽可调（cfg->ok_w>0）：文案 >4 个汉字时加宽，取消钮左让 8px，
         * 右对齐不变；ok_w=0 时几何与旧版逐像素一致 */
        int ok_w = (cfg->ok_w > 0) ? cfg->ok_w : UI_MODAL_BTN_W;
        int ok_x = (cfg->ok_w > 0) ? (UI_MODAL_PANEL_W - 10 - ok_w) : 130;
        int cancel_x = (cfg->ok_w > 0 && (!content_mode || NULL != cfg->on_ok))
                           ? (ok_x - 8 - UI_MODAL_BTN_W)
                           : 210;

        if (!content_mode || NULL != cfg->on_ok) {
            ok = ui_ds_btn_at(panel, ok_x, panel_h - 48, ok_w,
                              (NULL != cfg->ok_text) ? cfg->ok_text : "确定",
                              cfg->danger ? UI_DS_BTN_DANGER : UI_DS_BTN_PRIMARY,
                              modal_ok_btn_cb);
            lv_obj_set_user_data(ok, m);
        }
        cancel = ui_ds_btn_at(panel, cancel_x, panel_h - 48, UI_MODAL_BTN_W,
                              (content_mode && NULL == cfg->on_ok)
                                  ? ((NULL != cfg->ok_text) ? cfg->ok_text : "关闭") : "取消",
                              UI_DS_BTN_SECONDARY, modal_cancel_btn_cb);
        lv_obj_set_user_data(cancel, m);
    }
    /* 取消钮不走 style 表的白字：规范=禁用灰底（UI_COL_MODAL_CANCEL）+ 白字 */
    lv_obj_set_style_bg_color(cancel, lv_color_hex(UI_COL_MODAL_CANCEL), 0);
    clbl = (lv_obj_get_child_cnt(cancel) > 0) ? lv_obj_get_child(cancel, 0) : NULL;
    if (NULL != clbl) {
        lv_obj_set_style_text_color(clbl, lv_color_hex(UI_COL_BTN_TEXT), 0);
    }

    /* 弹入动效（惊艳包 B）：遮罩 120ms 淡入；面板 150ms 从上 6px + 全透明
     * 滑到位（ease_out）。lv_anim 纯样式写入，30fps 下无渲染压力 */
    lv_obj_fade_in(m->scrim, 120, 0);
    {
        lv_anim_t a;

        lv_anim_init(&a);
        lv_anim_set_var(&a, panel);
        lv_anim_set_exec_cb(&a, modal_panel_y_anim_cb);
        lv_anim_set_values(&a, panel_y - 6, panel_y);
        lv_anim_set_time(&a, 150);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_start(&a);

        lv_anim_init(&a);
        lv_anim_set_var(&a, panel);
        lv_anim_set_exec_cb(&a, modal_panel_opa_anim_cb);
        lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
        lv_anim_set_time(&a, 150);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_start(&a);
    }
    return m;
}

/* 弹窗延迟删除动画（惊艳包 B）：exec 空转只做 100ms 载体，ready_cb 删 scrim
 * （DELETE 回调清 pg->modal + free m）。var 即 scrim，ready_cb 取回 */
void ui_ds_modal_close(ui_ds_modal_t *m)
{
    lv_anim_t a;

    if (NULL == m || NULL == m->scrim) {
        return;
    }
    if (m->closing) {
        return; /* 淡出中：幂等（连点取消/确认/返回键不重入、不再重启动画） */
    }
    m->closing = true;
    /* prompt 输入框绑着键盘：只在本框是当前绑定者时解（防误伤页面上其他
     * 输入框的绑定） */
    if (NULL != m->ta && ui_kbd_active_ta() == m->ta) {
        ui_kbd_unbind();
    }
    /* 淡出 100ms + 延迟删（惊艳包 B）："先关弹窗再回调"的统一时序不变——
     * close 同步返回后业务回调照常执行；m 结构在淡出结束（DELETE）才释放，
     * closing 标志保证 on_ok/on_cancel 在这 100ms 内只走一次。遮罩 CLICKABLE
     * 保留：淡出窗口内点击仍被遮罩吃掉（不穿透下层），回调被 closing 挡住 */
    lv_obj_fade_out(m->scrim, 100, 0);
    lv_anim_init(&a);
    lv_anim_set_var(&a, m->scrim);
    lv_anim_set_exec_cb(&a, modal_del_anim_exec_cb);
    lv_anim_set_values(&a, 0, 0);
    lv_anim_set_time(&a, 100);
    lv_anim_set_ready_cb(&a, modal_del_anim_ready_cb);
    lv_anim_start(&a);
}

bool ui_ds_modal_active(ui_ds_page_t *pg)
{
    return (NULL != pg) ? (NULL != pg->modal) : false;
}

char *ui_ds_modal_text(ui_ds_modal_t *m, char *buf, uint32_t cap)
{
    if (NULL == m || NULL == m->ta) {
        return NULL;
    }
    return ui_ds_textfield_text(m->ta, buf, cap);
}

lv_obj_t *ui_ds_modal_content(ui_ds_modal_t *m)
{
    return (NULL != m) ? m->content : NULL;
}

/* =========================================================
 * 文本框（§3.3）
 * ========================================================= */

static void textfield_focus_cb(lv_event_t *e)
{
    lv_obj_t *ta = lv_event_get_target(e);
    ui_ds_page_t *pg = (ui_ds_page_t *)lv_event_get_user_data(e);

    if (NULL != pg) {
        pg->kbd_bound = true; /* shell on_hide 统一 unbind（键盘义务组件化） */
    }
    ui_kbd_bind(ta);
}

lv_obj_t *ui_ds_textfield(ui_ds_page_t *pg, lv_obj_t *parent, int x, int y, int w, int h,
                          const char *placeholder, uint32_t max_len, bool password)
{
    lv_obj_t *ta = lv_textarea_create(parent);

    lv_obj_set_pos(ta, (int32_t)x, (int32_t)y);
    lv_obj_set_size(ta, (int32_t)w, (int32_t)h);
    ds_check_bounds(parent, ta, y, h, "ui_ds_textfield");
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_max_length(ta, max_len);
    lv_textarea_set_password_mode(ta, password);
    if (NULL != placeholder) {
        lv_textarea_set_placeholder_text(ta, placeholder);
        (void)ui_ds_text_ok(placeholder);
    }
    lv_obj_set_style_bg_color(ta, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(UI_COL_PRIMARY), LV_STATE_FOCUSED);
    lv_obj_set_style_radius(ta, UI_RADIUS, 0);
    lv_obj_set_style_text_font(ta, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(ta, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_add_event_cb(ta, textfield_focus_cb, LV_EVENT_FOCUSED, pg);
    return ta;
}

char *ui_ds_textfield_text(lv_obj_t *ta, char *buf, uint32_t cap)
{
    const char *src = (NULL != ta) ? lv_textarea_get_text(ta) : NULL;

    if (NULL == buf || 0 == cap) {
        return buf;
    }
    buf[0] = '\0';
    if (NULL == src) {
        return buf;
    }
    /* KV 纪律：换行一律折成空格 */
    {
        uint32_t o = 0;

        for (uint32_t i = 0; src[i] && o < cap - 1; i++) {
            buf[o++] = (('\n' == src[i] || '\r' == src[i]) ? ' ' : src[i]);
        }
        buf[o] = '\0';
    }
    return buf;
}

/* =========================================================
 * 列表（§3.4）
 * ========================================================= */

/** 行槽 = 列表指针 + 条目拷贝：回调从槽取 ls（组件内）与 item 指针（给应用）。
 * 应用回调收到的是 item 本体指针（禁传 index，G2 教训组件化）；应用侧打开
 * 确认弹窗前仍应按名快照关键字段——set_items 重建后槽指针失效 */
typedef struct {
    struct ui_ds_list *ls;
    ui_ds_list_item_t it;
} ds_list_slot_t;

struct ui_ds_list {
    lv_obj_t *box;      /* 外层容器（副头行 + 滚动区），挂 parent */
    lv_obj_t *head_lbl; /* 副头行，NULL=无 */
    lv_obj_t *scroll;   /* flex 列滚动区（行挂这里） */
    lv_obj_t *empty_lbl;/* 空态标签（box 居中，n>0 隐藏） */
    ui_ds_list_cfg_t cfg;
    ds_list_slot_t *slots;
    int n;
    int cap;
    int active;         /* 激活行索引（回放高亮），-1 无 */
};

static void list_box_delete_cb(lv_event_t *e);
static lv_obj_t *list_row_build(struct ui_ds_list *ls, int i);
static void list_empty_refresh(struct ui_ds_list *ls);

static void list_box_delete_cb(lv_event_t *e)
{
    struct ui_ds_list *ls = (struct ui_ds_list *)lv_event_get_user_data(e);

    if (NULL != ls) {
        lv_free(ls->slots);
        lv_free(ls);
    }
}

static const char *ds_list_empty_text(const struct ui_ds_list *ls)
{
    if (NULL != ls->cfg.empty_text) {
        return ls->cfg.empty_text;
    }
    return "暂无内容";
}

static void list_empty_refresh(struct ui_ds_list *ls)
{
    if (NULL == ls->empty_lbl) {
        return;
    }
    if (ls->n > 0) {
        lv_obj_add_flag(ls->empty_lbl, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_label_set_text(ls->empty_lbl, ds_list_empty_text(ls));
        lv_obj_remove_flag(ls->empty_lbl, LV_OBJ_FLAG_HIDDEN);
    }
}

static void list_row_event_cb(lv_event_t *e)
{
    ds_list_slot_t *slot = (ds_list_slot_t *)lv_event_get_user_data(e);

    if (NULL != slot && NULL != slot->ls && NULL != slot->ls->cfg.on_click) {
        slot->ls->cfg.on_click(&slot->it); /* 传 item 指针本体（禁传 index） */
    }
}

static void list_del_event_cb(lv_event_t *e)
{
    ds_list_slot_t *slot = (ds_list_slot_t *)lv_event_get_user_data(e);

    if (NULL != slot && NULL != slot->ls && NULL != slot->ls->cfg.on_del) {
        slot->ls->cfg.on_del(&slot->it);
    }
}

/* 行内"编辑"钮（r11）：回调通道与"删"一致（item 指针本体，禁 index） */
static void list_edit_event_cb(lv_event_t *e)
{
    ds_list_slot_t *slot = (ds_list_slot_t *)lv_event_get_user_data(e);

    if (NULL != slot && NULL != slot->ls && NULL != slot->ls->cfg.on_edit) {
        slot->ls->cfg.on_edit(&slot->it);
    }
}

/** 行构建：CARD 底 + 按下态 PRESSED + flex 行（主文本 DOT | 右副文本 | 删钮） */
static lv_obj_t *list_row_build(struct ui_ds_list *ls, int i)
{
    const ui_ds_list_item_t *it = &ls->slots[i].it;
    lv_obj_t *row = lv_button_create(ls->scroll);
    lv_obj_t *lbl = NULL;

    lv_obj_set_size(row, lv_pct(100), UI_DS_ROW_H); /* 行高恒 34（触控豁免口径） */
    lv_obj_set_style_bg_color(row, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_radius(row, UI_RADIUS, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 4, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(row, 6, 0);

    /* 事件 user_data = 行槽地址（含 ls 反链 + item 本体）；槽指针在下次
     * set_items 前恒有效，同步回调无竞态（G2 教训：跨弹窗的持久引用由
     * 应用按名快照，见头文件注） */
    lv_obj_add_event_cb(row, list_row_event_cb, LV_EVENT_CLICKED, &ls->slots[i]);

    lbl = lv_label_create(row);
    lv_label_set_text(lbl, (NULL != it->text) ? it->text : "");
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_set_flex_grow(lbl, 1);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    (void)ui_ds_text_ok(it->text);

    if (NULL != it->right) {
        lv_obj_t *rl = lv_label_create(row);

        lv_label_set_text(rl, it->right);
        lv_obj_set_style_text_font(rl, &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(rl, lv_color_hex(UI_COL_TEXT_MID), 0);
        lv_obj_remove_flag(rl, LV_OBJ_FLAG_CLICKABLE);
        (void)ui_ds_text_ok(it->right);
    }

    if (NULL != ls->cfg.on_edit) {
        /* 40x26 视觉（与行内"删"同尺寸，既有批准口径），热区上下各扩 7px；
         * 描边灰（GHOST 语义：透明底 BORDER 描边 MID 字），排在"删"左边。
         * 子对象命中天然隔离：点编辑钮不会同时触发行 CLICKED */
        lv_obj_t *edit = lv_button_create(row);

        lv_obj_set_size(edit, 40, 26);
        lv_obj_set_ext_click_area(edit, 7);
        lv_obj_set_style_bg_opa(edit, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_opa(edit, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(edit, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
        lv_obj_set_style_radius(edit, UI_RADIUS, 0);
        lv_obj_set_style_border_color(edit, lv_color_hex(UI_COL_BORDER), 0);
        lv_obj_set_style_border_width(edit, 1, 0);
        lv_obj_set_style_shadow_width(edit, 0, 0);
        lv_obj_set_style_pad_all(edit, 0, 0);
        {
            lv_obj_t *el = lv_label_create(edit);

            lv_label_set_text(el, "编辑");
            lv_obj_set_style_text_font(el, &lv_font_cjk_16, 0);
            lv_obj_set_style_text_color(el, lv_color_hex(UI_COL_TEXT_MID), 0);
            lv_obj_center(el);
        }
        lv_obj_add_event_cb(edit, list_edit_event_cb, LV_EVENT_CLICKED, &ls->slots[i]);
    }

    if (it->danger_del) {
        /* 40x26 视觉（既有批准口径），热区上下各扩 7px 满行高；
         * 子对象命中天然隔离：点删钮不会同时触发行 CLICKED */
        lv_obj_t *del = lv_button_create(row);

        lv_obj_set_size(del, 40, 26);
        lv_obj_set_ext_click_area(del, 7);
        lv_obj_set_style_bg_color(del, lv_color_hex(UI_COL_DANGER), 0);
        lv_obj_set_style_bg_color(del, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
        lv_obj_set_style_radius(del, UI_RADIUS, 0);
        lv_obj_set_style_border_width(del, 0, 0);
        lv_obj_set_style_shadow_width(del, 0, 0);
        lv_obj_set_style_pad_all(del, 0, 0);
        {
            lv_obj_t *dl = lv_label_create(del);

            lv_label_set_text(dl, "删");
            lv_obj_set_style_text_font(dl, &lv_font_cjk_16, 0);
            lv_obj_set_style_text_color(dl, lv_color_hex(UI_COL_BTN_TEXT), 0);
            lv_obj_center(dl);
        }
        lv_obj_add_event_cb(del, list_del_event_cb, LV_EVENT_CLICKED, &ls->slots[i]);
    }

    if (i == ls->active) {
        lv_obj_set_style_bg_color(row, lv_color_hex(UI_COL_PRIMARY), 0);
    }
    return row;
}

ui_ds_list_t *ui_ds_list(ui_ds_page_t *pg, lv_obj_t *parent, int x, int y, int w, int h,
                         const ui_ds_list_cfg_t *cfg)
{
    struct ui_ds_list *ls = (struct ui_ds_list *)lv_malloc_zeroed(sizeof(struct ui_ds_list));
    int head_h = 0;

    (void)pg; /* pg 预留：列表级键盘/弹窗联动（当前无义务） */
    ls->cfg = *cfg;
    ls->active = -1;

    ls->box = ds_deco(parent, x, y, w, h);
    lv_obj_add_event_cb(ls->box, list_box_delete_cb, LV_EVENT_DELETE, ls);

    if (NULL != cfg->head_text) {
        head_h = 22;
        ls->head_lbl = ds_label(ls->box, 2, 3, w - 4, cfg->head_text, UI_COL_TEXT_MID);
    }

    ls->scroll = lv_obj_create(ls->box);
    lv_obj_set_pos(ls->scroll, 0, head_h);
    lv_obj_set_size(ls->scroll, w, h - head_h);
    lv_obj_set_style_bg_color(ls->scroll, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(ls->scroll, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(ls->scroll, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_border_width(ls->scroll, 1, 0);
    lv_obj_set_style_radius(ls->scroll, UI_RADIUS, 0);
    lv_obj_set_style_pad_all(ls->scroll, 4, 0);
    lv_obj_set_style_pad_row(ls->scroll, 3, 0);
    lv_obj_set_flex_flow(ls->scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(ls->scroll, LV_SCROLLBAR_MODE_AUTO);

    /* 空态标签：box 居中（在滚动区上方独立一层，不参与 flex） */
    ls->empty_lbl = lv_label_create(ls->box);
    lv_label_set_text(ls->empty_lbl, ds_list_empty_text(ls));
    lv_obj_set_style_text_font(ls->empty_lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(ls->empty_lbl, lv_color_hex(UI_COL_TEXT_MID), 0);
    lv_obj_set_width(ls->empty_lbl, w - 16);
    lv_label_set_long_mode(ls->empty_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(ls->empty_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(ls->empty_lbl);
    lv_obj_add_flag(ls->empty_lbl, LV_OBJ_FLAG_HIDDEN);
    (void)ui_ds_text_ok(ds_list_empty_text(ls));

    return ls;
}

void ui_ds_list_set_items(ui_ds_list_t *ls, const ui_ds_list_item_t *items, int n)
{
    if (NULL == ls || NULL == ls->scroll) {
        return;
    }
    if (n < 0 || (n > 0 && NULL == items)) {
        return;
    }

    ls->active = -1; /* 重建后高亮失效：应用按业务键找回后再 set_active */
    lv_obj_clean(ls->scroll);
    ls->n = 0;

    if (n > 0) {
        /* 拷贝进 ls 自有槽缓冲（item 指针生命周期不受调用方数组影响） */
        if (n > ls->cap) {
            int ncap = (ls->cap > 0) ? ls->cap : 16;

            while (ncap < n) {
                ncap *= 2;
            }
            ls->slots = (ds_list_slot_t *)lv_realloc(ls->slots,
                                                     (size_t)ncap * sizeof(ds_list_slot_t));
            ls->cap = ncap;
        }
        if (NULL == ls->slots) {
            list_empty_refresh(ls);
            return; /* 分配失败：空态兜底 */
        }
        for (int i = 0; i < n; i++) {
            ls->slots[i].ls = ls;
            ls->slots[i].it = items[i];
        }
        ls->n = n;
        for (int i = 0; i < n; i++) {
            list_row_build(ls, i);
        }
    }
    list_empty_refresh(ls);
}

void ui_ds_list_clear(ui_ds_list_t *ls)
{
    ui_ds_list_set_items(ls, NULL, 0);
}

const ui_ds_list_item_t *ui_ds_list_item(ui_ds_list_t *ls, int idx)
{
    if (NULL == ls || idx < 0 || idx >= ls->n) {
        return NULL;
    }
    return &ls->slots[idx].it;
}

void ui_ds_list_head_set(ui_ds_list_t *ls, const char *text)
{
    if (NULL == ls || NULL == ls->box) {
        return;
    }
    if (NULL == ls->head_lbl) { /* 首次调用自动建副头行并压缩滚动区 */
        int w = (int)lv_obj_get_width(ls->box);
        int h = (int)lv_obj_get_height(ls->box);

        ls->head_lbl = ds_label(ls->box, 2, 3, w - 4, (NULL != text) ? text : "",
                                UI_COL_TEXT_MID);
        lv_obj_set_pos(ls->scroll, 0, 22);
        lv_obj_set_height(ls->scroll, h - 22);
    }
    lv_label_set_text(ls->head_lbl, (NULL != text) ? text : "");
    (void)ui_ds_text_ok(text);
}

void ui_ds_list_set_empty_text(ui_ds_list_t *ls, const char *text)
{
    if (NULL == ls) {
        return;
    }
    ls->cfg.empty_text = text; /* NULL=恢复默认（ds_list_empty_text 兜底） */
    list_empty_refresh(ls);
}

void ui_ds_list_set_active(ui_ds_list_t *ls, const ui_ds_list_item_t *it)
{
    int old = 0;

    if (NULL == ls) {
        return;
    }
    old = ls->active;
    ls->active = -1;
    if (NULL != it) {
        for (int i = 0; i < ls->n; i++) {
            if (&ls->slots[i].it == it) {
                ls->active = i;
                break;
            }
        }
    }
    if (old == ls->active) {
        return;
    }
    /* 重刷受影响行底色（scroll 子 0..n-1 即行；空态标签在 box 层不受影响） */
    for (int i = 0; i < ls->n; i++) {
        if (i == old || i == ls->active) {
            lv_obj_t *row = lv_obj_get_child(ls->scroll, i);

            if (NULL != row) {
                lv_obj_set_style_bg_color(row,
                                          lv_color_hex(i == ls->active ? UI_COL_PRIMARY
                                                                       : UI_COL_CARD), 0);
            }
        }
    }
}

void ui_ds_list_delete(ui_ds_list_t *ls)
{
    if (NULL == ls) {
        return;
    }
    lv_obj_delete(ls->box); /* DELETE 回调释放槽缓冲与 ls 本体 */
}

/* =========================================================
 * 空态 / 加载态 / 提示行（§3.6/§3.7）
 * ========================================================= */

static lv_obj_t *ds_empty_build(lv_obj_t *parent, const char *text, const char *sub)
{
    lv_obj_t *box = ds_deco(parent, 0, 0, lv_obj_get_width(parent), lv_obj_get_height(parent));
    lv_obj_t *main_lbl = lv_label_create(box);

    lv_label_set_text(main_lbl, (NULL != text) ? text : "");
    lv_obj_set_style_text_font(main_lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(main_lbl, lv_color_hex(UI_COL_TEXT_MID), 0);
    lv_obj_set_style_text_align(main_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(main_lbl, LV_ALIGN_CENTER, 0, -24);
    lv_obj_remove_flag(main_lbl, LV_OBJ_FLAG_CLICKABLE);
    (void)ui_ds_text_ok(text);

    if (NULL != sub) {
        lv_obj_t *sub_lbl = lv_label_create(box);

        lv_label_set_text(sub_lbl, sub);
        lv_obj_set_style_text_font(sub_lbl, &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(sub_lbl, lv_color_hex(UI_COL_TEXT_LO), 0);
        lv_obj_set_style_text_align(sub_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(sub_lbl, LV_ALIGN_CENTER, 0, 4);
        lv_obj_remove_flag(sub_lbl, LV_OBJ_FLAG_CLICKABLE);
        (void)ui_ds_text_ok(sub);
    }
    return box;
}

lv_obj_t *ui_ds_empty(lv_obj_t *parent, const char *text)
{
    return ds_empty_build(parent, text, NULL);
}

lv_obj_t *ui_ds_empty2(lv_obj_t *parent, const char *text, const char *sub)
{
    return ds_empty_build(parent, text, sub);
}

/** "…"呼吸：250ms 透明度往复（playback + infinite），低功耗（纯透明度动画） */
static void loading_anim_opa_cb(void *var, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

lv_obj_t *ui_ds_loading(lv_obj_t *parent, const char *text)
{
    char buf[64];
    lv_obj_t *box = NULL;

    snprintf(buf, sizeof(buf), "%s…", (NULL != text) ? text : "加载中");
    (void)ui_ds_text_ok(buf);
    box = ds_empty_build(parent, buf, NULL);
    {
        lv_obj_t *lbl = lv_obj_get_child(box, 0);
        lv_anim_t a;

        lv_anim_init(&a);
        lv_anim_set_var(&a, lbl);
        lv_anim_set_exec_cb(&a, loading_anim_opa_cb);
        lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
        lv_anim_set_time(&a, 250);
        lv_anim_set_playback_time(&a, 250);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&a);
    }
    return box;
}

lv_obj_t *ui_ds_hint(lv_obj_t *parent, int x, int y, int w, const char *text)
{
    return ds_label(parent, x, y, w, (NULL != text) ? text : "", UI_COL_TEXT_MID);
}

lv_obj_t *ui_ds_status_line(lv_obj_t *parent, int x, int y, int w, const char *text,
                            ui_ds_st_t st)
{
    return ds_label(parent, x, y, w, (NULL != text) ? text : "", ds_col(st));
}

void ui_ds_status_line_set(lv_obj_t *line, const char *text, ui_ds_st_t st)
{
    if (NULL == line) {
        return;
    }
    lv_label_set_text(line, (NULL != text) ? text : "");
    lv_obj_set_style_text_color(line, lv_color_hex(ds_col(st)), 0);
    (void)ui_ds_text_ok(text);
}

/* =========================================================
 * 启动器格子 + 红点徽标（§3.8）
 * ========================================================= */

static ui_ds_badge_fn s_badge_fn[UI_APP_ID_COUNT]; /* provider 表（app_id 索引） */
static lv_obj_t *s_badge_cell[UI_APP_ID_COUNT];    /* 各 app 当前格子（徽标落点） */

/** 图标字体：montserrat_24 FA 区段（同 ui_launcher 口径），裁掉则退 14 */
#if defined(LV_FONT_MONTSERRAT_24) && LV_FONT_MONTSERRAT_24
#define DS_FONT_ICON (&lv_font_montserrat_24)
#elif defined(LV_FONT_MONTSERRAT_14) && LV_FONT_MONTSERRAT_14
#define DS_FONT_ICON (&lv_font_montserrat_14)
#else
#define DS_FONT_ICON (&lv_font_cjk_16) /* 无图标字形，格子只有文字 */
#endif

static void cell_event_cb(lv_event_t *e)
{
    lv_obj_t *cell = lv_event_get_target(e);
    int app_id = (int)(intptr_t)lv_obj_get_user_data(cell);
    /* extra_cb 寄存在图标 label 的 user_data（cell 的 user_data 被 app_id 占用） */
    void (*extra_cb)(int app_id) = NULL;
    lv_obj_t *icon = (lv_obj_get_child_cnt(cell) > 0) ? lv_obj_get_child(cell, 0) : NULL;

    if (NULL != icon) {
        extra_cb = (void (*)(int))lv_obj_get_user_data(icon);
    }
    if (NULL != extra_cb) {
        extra_cb(app_id);
    } else {
        ui_app_launch(app_id); /* 默认导航：RESIDENT 切显隐 / ON_DEMAND 建后进入 */
    }
}

lv_obj_t *ui_ds_cell(lv_obj_t *parent, const char *icon_sym, const char *name,
                     int app_id, void (*extra_cb)(int app_id))
{
    lv_obj_t *cell = lv_obj_create(parent);
    lv_obj_t *icon = NULL;
    lv_obj_t *lbl = NULL;

    /* 尺寸取全局令牌：启动器一行正好放 3 格（宽 = (320 - 2*12 - 2*10) / 3） */
    lv_obj_set_size(cell, UI_CELL_W, UI_CELL_H);
    lv_obj_set_style_bg_color(cell, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(cell, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_translate_y(cell, 2, LV_STATE_PRESSED); /* 按下位移（惊艳包 B） */
    lv_obj_set_style_border_color(cell, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_border_width(cell, 1, 0);
    lv_obj_set_style_radius(cell, UI_RADIUS, 0);
    lv_obj_set_style_pad_all(cell, 0, 0);
    lv_obj_set_style_shadow_width(cell, 0, 0);
    lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(cell, cell_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_user_data(cell, (void *)(intptr_t)app_id);

    icon = lv_label_create(cell);
    lv_label_set_text(icon, (NULL != icon_sym) ? icon_sym : "");
    lv_obj_set_style_text_font(icon, DS_FONT_ICON, 0);
    lv_obj_set_style_text_color(icon, lv_color_hex(UI_COL_ACCENT), 0);
    lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 14);
    lv_obj_remove_flag(icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(icon, (void *)extra_cb); /* extra_cb 寄存（见 cell_event_cb） */

    lbl = lv_label_create(cell);
    lv_label_set_text(lbl, (NULL != name) ? name : "");
    lv_obj_set_style_text_font(lbl, UI_FONT_BODY, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_align(lbl, LV_ALIGN_BOTTOM_MID, 0, -12);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    (void)ui_ds_text_ok(name);

    if (app_id >= 0 && app_id < UI_APP_ID_COUNT) {
        s_badge_cell[app_id] = cell;
    }
    return cell;
}

/* 红点出现沿微动效（惊艳包 B）：50%→100% overshoot 200ms。transform scale
 * 是渲染期缩放（12x12 小区域），零重排零布局成本；LV_SCALE_NONE=256 基准 */
static void badge_scale_anim_cb(void *var, int32_t v)
{
    lv_obj_t *badge = (lv_obj_t *)var;

    lv_obj_set_style_transform_scale_x(badge, v, 0);
    lv_obj_set_style_transform_scale_y(badge, v, 0);
}

void ui_ds_cell_set_badge(lv_obj_t *cell, int n)
{
    lv_obj_t *badge = NULL;
    lv_obj_t *bl = NULL;
    char txt[8];
    int cnt = 0;

    if (NULL == cell) {
        return;
    }
    /* 徽标 = cell 最后一个非 label 子件（icon/name 是 label；无则创建并隐藏） */
    cnt = lv_obj_get_child_cnt(cell);
    if (cnt > 2) {
        badge = lv_obj_get_child(cell, cnt - 1);
        if (lv_obj_check_type(badge, &lv_label_class)) {
            badge = NULL; /* 尾件是文本（不应发生）：防误伤重建 */
        }
    }
    if (NULL == badge) {
        badge = ds_deco(cell, 0, 0, 12, 12);
        lv_obj_remove_flag(badge, LV_OBJ_FLAG_CLICKABLE); /* 不挡格子点击 */
        lv_obj_set_style_bg_color(badge, lv_color_hex(UI_COL_DANGER), 0);
        lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(badge, 6, 0);
        lv_obj_set_style_border_width(badge, 0, 0);
        lv_obj_align(badge, LV_ALIGN_TOP_RIGHT, -8, 6);
        lv_obj_add_flag(badge, LV_OBJ_FLAG_HIDDEN);
        bl = lv_label_create(badge); /* "9+" 用（n<=9 时置空串） */
        lv_obj_set_style_text_font(bl, &lv_font_cjk_16, 0);
        lv_obj_set_style_text_color(bl, lv_color_hex(UI_COL_BTN_TEXT), 0);
    } else {
        bl = (lv_obj_get_child_cnt(badge) > 0) ? lv_obj_get_child(badge, 0) : NULL;
    }

    if (n <= 0) {
        lv_obj_add_flag(badge, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    {
        /* 出现沿（隐藏→显示）播 overshoot 弹入；持续刷新（同 n 重复 set）不重播 */
        bool was_hidden = lv_obj_has_flag(badge, LV_OBJ_FLAG_HIDDEN);

        lv_obj_remove_flag(badge, LV_OBJ_FLAG_HIDDEN);
        if (was_hidden) {
            lv_anim_t a;

            lv_anim_del(badge, badge_scale_anim_cb);
            lv_anim_init(&a);
            lv_anim_set_var(&a, badge);
            lv_anim_set_exec_cb(&a, badge_scale_anim_cb);
            lv_anim_set_values(&a, LV_SCALE_NONE / 2, LV_SCALE_NONE);
            lv_anim_set_time(&a, 200);
            lv_anim_set_path_cb(&a, lv_anim_path_overshoot);
            lv_anim_start(&a);
        }
    }
    if (n > 9) {
        snprintf(txt, sizeof(txt), "9+");
        lv_obj_set_size(badge, 22, 12);
    } else {
        txt[0] = '\0';
        lv_obj_set_size(badge, 12, 12);
    }
    lv_obj_set_style_radius(badge, 6, 0);
    if (NULL != bl) {
        lv_label_set_text(bl, txt);
        lv_obj_center(bl);
    }
}

void ui_ds_badge_register(int app_id, ui_ds_badge_fn fn)
{
    if (app_id < 0 || app_id >= UI_APP_ID_COUNT) {
        return;
    }
    s_badge_fn[app_id] = fn;
}

void ui_ds_badge_refresh(void)
{
    for (int id = 0; id < UI_APP_ID_COUNT; id++) {
        if (NULL != s_badge_fn[id] && NULL != s_badge_cell[id]) {
            ui_ds_cell_set_badge(s_badge_cell[id], s_badge_fn[id]());
        }
    }
}

/* ---------------- 导航行 ui_ds_nav_row（设置中心页等"名称……状态 >"行） ------- */

static void nav_row_click_cb(lv_event_t *e)
{
    ui_ds_btn_cb_t cb = (ui_ds_btn_cb_t)lv_event_get_user_data(e);
    lv_obj_t *row = (lv_obj_t *)lv_event_get_target(e);

    if (NULL != cb) {
        cb(lv_obj_get_user_data(row));
    }
}

lv_obj_t *ui_ds_nav_row(lv_obj_t *parent, const char *title, ui_ds_btn_cb_t cb)
{
    /* 追加式定位：parent 非 flex 时第 idx 行放 y=idx*48（行高 48、无行距）；
     * parent 是 flex 列时 y 设置被布局覆盖，同样成立。宽度用 lv_pct(100)：
     * 创建时父容器 coords 可能尚未刷新（lv_obj_get_content_width 会读到 0，
     * v0.13.0-r3 真机教训），百分比宽由布局阶段解析，跟随卡片宽度 */
    int idx = (int)lv_obj_get_child_count(parent);
    lv_obj_t *row = ds_deco(parent, 0, idx * UI_DS_NAV_H, 320, UI_DS_NAV_H);
    lv_obj_t *val = NULL;
    lv_obj_t *chv = NULL;
    lv_obj_t *ttl = NULL;

    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(row, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);

    if (idx > 0) { /* 组内分隔线：非首行画 1px 顶线（首行贴卡片圆角无线） */
        lv_obj_t *sep = ds_deco(row, 0, 0, 320, 1);

        lv_obj_set_width(sep, LV_PCT(100));
        lv_obj_set_style_bg_color(sep, lv_color_hex(UI_COL_BORDER), 0);
        lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, 0);
    }

    /* 名称：距左 12（自动宽；约定 title 为短词，避免压到右侧状态值区） */
    ttl = ds_label(row, 0, 0, 0, title, UI_COL_TEXT_HI);
    lv_obj_set_pos(ttl, UI_PAD_PAGE, 16);

    /* 状态值：右对齐（右缘距行右 20）、宽上限 140、DOT；右对齐跟随行宽 */
    val = ds_label(row, 0, 0, 140, "", UI_COL_TEXT_MID);
    lv_obj_align(val, LV_ALIGN_TOP_RIGHT, -20, 16);
    lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_RIGHT, 0);

    /* 行尾 ">"：TEXT_LO，右缘距行右 8 */
    chv = ds_label(row, 0, 0, 12, ">", UI_COL_TEXT_LO);
    lv_obj_align(chv, LV_ALIGN_TOP_RIGHT, -8, 16);

    if (NULL != cb) {
        lv_obj_add_event_cb(row, nav_row_click_cb, LV_EVENT_CLICKED, (void *)cb);
    }
    return row;
}

void ui_ds_nav_row_set_value(lv_obj_t *row, const char *text)
{
    int n = 0;
    lv_obj_t *val = NULL;

    if (NULL == row) {
        return;
    }
    n = (int)lv_obj_get_child_count(row);
    if (n < 2) {
        return;
    }
    /* 子件顺序 [分隔线?]名称/值/">"：值 = 倒数第 2 个（见 ui_ds_nav_row） */
    val = lv_obj_get_child(row, n - 2);
    if (NULL != val) {
        lv_label_set_text(val, (NULL != text) ? text : "");
    }
}

/* =========================================================
 * 组件库自测壳（§7 附录）：仅自测镜像接线（挂 ui_selftest 调用），
 * 交付固件不引用不执行
 * ========================================================= */

void ui_ds_selftest(lv_obj_t *parent)
{
    ui_ds_page_cfg_t cfg = {0};
    ui_ds_page_t *pg = NULL;
    lv_obj_t *body = NULL;
    ui_ds_list_cfg_t lcfg = {0};
    ui_ds_list_item_t its[3] = {0};
    ui_ds_list_t *ls = NULL;
    ui_ds_modal_cfg_t mcfg = {0};
    int x = 8;
    int y = 0;

    cfg.title = "组件自测";
    cfg.back = UI_DS_BACK_CB; /* 自测页不导航：BACK_CB + on_back=NULL */
    cfg.status0 = "自测";
    pg = ui_ds_page_shell(parent, &cfg);
    body = ui_ds_page_body(pg);

    /* btn 九态（M3.3 增量 CARD/TEAL/PURPLE 后共 9）：高度断言恒 40 */
    for (int s = 0; s < 9; s++) {
        lv_obj_t *b = ui_ds_btn_at(body, x, y, 88, "按钮", (ui_ds_btn_style_t)s, NULL);
        int32_t h = lv_obj_get_height(b);

        PR_NOTICE("[ds-selftest] btn style=%d h=%d %s", s, (int)h,
                  (UI_DS_BTN_H == h) ? "OK" : "FAIL");
        x += 96;
        if (x > 216) {
            x = 8;
            y += 48;
        }
    }
    ui_ds_btn_set_enabled(ui_ds_btn_at(body, 216, y, 96, "禁用", UI_DS_BTN_SECONDARY, NULL),
                          false);

    /* list：行数/空态切换/激活高亮断言 */
    lcfg.empty_text = "自测空态";
    lcfg.head_text = "共 3 条";
    ls = ui_ds_list(pg, body, 8, y + 48, 304, 120, &lcfg);
    its[0].text = "条目甲";
    its[1].text = "条目乙";
    its[1].danger_del = true;
    its[2].text = "一条很长很长的条目文本用来验证 DOT 截断是否生效";
    ui_ds_list_set_items(ls, its, 3);
    PR_NOTICE("[ds-selftest] list rows=%d %s", 3,
              (3 == lv_obj_get_child_cnt(ls->scroll)) ? "OK" : "FAIL");
    ui_ds_list_set_items(ls, NULL, 0); /* 空态 */
    ui_ds_list_set_items(ls, its, 3);  /* 重建 */
    ui_ds_list_set_active(ls, ui_ds_list_item(ls, 1));

    /* modal 确认型：遮罩/面板几何断言（遮罩 320 全幅，面板 300 宽） */
    mcfg.title = "自测确认";
    mcfg.msg = "面板应为 300 宽";
    mcfg.danger = true;
    mcfg.ok_text = "好";
    ui_ds_modal_open(pg, &mcfg);
    {
        lv_obj_t *scrim = lv_obj_get_child(pg->root, lv_obj_get_child_cnt(pg->root) - 1);
        lv_obj_t *panel = lv_obj_get_child(scrim, 1);

        PR_NOTICE("[ds-selftest] modal active=%d scrim_w=%d panel_w=%d",
                  (int)ui_ds_modal_active(pg), (int)lv_obj_get_width(scrim),
                  (int)lv_obj_get_width(panel));
    }
    /* modal content 型（M3.1）：内容用户区几何断言（列表弹层用，dl 历史） */
    {
        ui_ds_modal_cfg_t ccfg = {0};
        ui_ds_modal_t *cm = NULL;
        lv_obj_t *ct = NULL;

        ccfg.title = "自测内容弹层";
        ccfg.content_h = 100;
        cm = ui_ds_modal_open(pg, &ccfg);
        ct = ui_ds_modal_content(cm);

        PR_NOTICE("[ds-selftest] modal content w=%d h=%d %s",
                  (NULL != ct) ? (int)lv_obj_get_width(ct) : -1,
                  (NULL != ct) ? (int)lv_obj_get_height(ct) : -1,
                  (NULL != ct && 280 == (int)lv_obj_get_width(ct) &&
                   100 == (int)lv_obj_get_height(ct))
                      ? "OK" : "FAIL");
    }
    PR_NOTICE("[ds-selftest] done");
}
