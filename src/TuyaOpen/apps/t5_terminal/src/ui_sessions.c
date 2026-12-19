/**
 * @file ui_sessions.c
 * @brief v0.9 S1.1 共用"会话"覆盖层
 *
 * 8 行固定控件（不动态增删对象，避免来回建/删造成堆碎片），
 * 每次显示时按会话表刷新文案：第一行标注"最近"。
 * 点按连接、长按删除、底部存当前配置；连接动作回调给所属页面。
 */

#include "ui_sessions.h"
#include "ui_font.h"
#include "ui_kbd.h"
#include "ui_theme.h" /* 设计令牌（阶段3-B：消除散值） */
#include "ui_ds.h"    /* 阶段3-B：标签/按钮统一走 ui_ds 工厂 */

#include "tal_api.h"

#include <stdio.h>
#include <string.h>

#define OV_W   320
#define OV_H   412
#define ROW_X  8
#define ROW_W  304
#define ROW_H  38
#define ROW_GAP 3 /* r3b2：4→3，行步进 41：第 8 行底沿 359，不压 y=360 的底部按钮 */
#define ROW_Y  34
#define BTN_Y  360 /* r3b2：368→360（覆盖层 pad 8：屏幕 y=436..475，下沿不再出屏） */
#define POOL_N 2

struct UI_SESS_CTX {
    lv_obj_t *ov;
    lv_obj_t *rows[SESSION_MAX];
    lv_obj_t *name[SESSION_MAX];
    lv_obj_t *sub[SESSION_MAX];
    lv_obj_t *recent[SESSION_MAX];
    lv_obj_t *empty;
    lv_obj_t *hint;
    UI_SESS_CB_T cb;
    int suppress; /* 刚删过第 idx 行：吞掉随之而来的 CLICKED，避免误连下一项 */
    bool visible;
};

static UI_SESS_CTX s_pool[POOL_N];
static int s_pool_n = 0;

/* ---------- 小工具 ---------- */

/* 阶段3-B：标签走 ui_ds 组件（cjk_16/字表核对内建，消除 C4 直引字体）；
 * w=0 → 不预设几何，位置/宽度/截断由调用方按原样设置。 */
static lv_obj_t *label_new(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *lbl = ui_ds_status_line(parent, 0, 0, 0, text, UI_DS_ST_INFO);

    if (NULL != lbl) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
    }
    return lbl;
}

/* 阶段3-B：按钮走 ui_ds 工厂（按下态/白字/字表核对内建）。保持原
 * lv_event_cb_t 回调：cb=NULL 建钮后挂原回调；user_data 仍由调用方另行设置。
 * r3b：底部按钮改 ui_ds_btn_at（高度恒 40，触控标准；原 ui_ds_btn_bar_at
 * 30 高低于 40 像素触控标准），h 参数随之删除。 */
static lv_obj_t *btn_new(lv_obj_t *parent, int x, int y, int w, const char *text,
                         ui_ds_btn_style_t style, lv_event_cb_t cb)
{
    lv_obj_t *btn = ui_ds_btn_at(parent, x, y, w, text, style, NULL);

    if (NULL != cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }
    return btn;
}

static void msg_set(UI_SESS_CTX *c, const char *text, uint32_t color)
{
    if (NULL == c->hint) {
        return;
    }
    lv_label_set_text(c->hint, text);
    lv_obj_set_style_text_color(c->hint, lv_color_hex(color), 0);
}

static int row_index(UI_SESS_CTX *c, lv_obj_t *row)
{
    for (int i = 0; i < SESSION_MAX; i++) {
        if (c->rows[i] == row) {
            return i;
        }
    }

    return -1;
}

/* ---------- 刷新 ---------- */

static void refresh(UI_SESS_CTX *c)
{
    int n = session_store_count();

    for (int i = 0; i < SESSION_MAX; i++) {
        SESSION_T s;
        char sub[96];
        uint16_t port = 0;

        if (i >= n || 0 != session_store_get(i, &s)) {
            lv_obj_add_flag(c->rows[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }

        port = (0 != s.port) ? s.port
                             : ((SESSION_PROTO_SSH == s.proto) ? 22 : 5900);
        if ('\0' != s.user[0]) {
            snprintf(sub, sizeof(sub), "%s %s@%s:%u", session_store_proto_text(s.proto), s.user,
                     s.host, (unsigned)port);
        } else {
            snprintf(sub, sizeof(sub), "%s %s:%u", session_store_proto_text(s.proto), s.host,
                     (unsigned)port);
        }

        lv_label_set_text(c->name[i], s.name);
        lv_label_set_text(c->sub[i], sub);
        {
            bool act = (NULL != c->cb.is_active) && c->cb.is_active(&s);

            lv_label_set_text(c->recent[i], act ? "当前" : "最近");
            lv_obj_set_style_text_color(c->recent[i], lv_color_hex(act ? UI_COL_OK : UI_COL_ACCENT), 0);
            if (act || (0 == i && n > 1)) {
                lv_obj_remove_flag(c->recent[i], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(c->recent[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
        lv_obj_remove_flag(c->rows[i], LV_OBJ_FLAG_HIDDEN);
    }

    if (0 == n) {
        lv_obj_remove_flag(c->empty, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(c->empty, LV_OBJ_FLAG_HIDDEN);
    }

    msg_set(c, "长按会话行可删除", UI_COL_TEXT_LO);
}

/* ---------- 事件 ---------- */

static void row_pressed_cb(lv_event_t *e)
{
    UI_SESS_CTX *c = (UI_SESS_CTX *)lv_obj_get_user_data(lv_event_get_target(e));

    if (NULL != c) {
        c->suppress = -1;
    }
}

static void row_click_cb(lv_event_t *e)
{
    UI_SESS_CTX *c = (UI_SESS_CTX *)lv_obj_get_user_data(lv_event_get_target(e));
    lv_obj_t *row = lv_event_get_target(e);
    SESSION_T s;
    int i = -1;

    if (NULL == c) {
        return;
    }
    if (c->suppress >= 0) {
        c->suppress = -1;
        return;
    }
    i = row_index(c, row);
    if (i < 0 || i >= session_store_count() || 0 != session_store_get(i, &s)) {
        return;
    }

    PR_NOTICE("SESS: connect #%d %s %s:%u", i, session_store_proto_text(s.proto), s.host,
              (unsigned)s.port);
    (void)session_store_touch(i);
    ui_sessions_hide(c);
    if (NULL != c->cb.on_connect) {
        c->cb.on_connect(&s);
    }
}

static void row_long_cb(lv_event_t *e)
{
    UI_SESS_CTX *c = (UI_SESS_CTX *)lv_obj_get_user_data(lv_event_get_target(e));
    lv_obj_t *row = lv_event_get_target(e);
    SESSION_T s;
    int i = -1;

    if (NULL == c) {
        return;
    }
    i = row_index(c, row);
    if (i < 0 || i >= session_store_count() || 0 != session_store_get(i, &s)) {
        return;
    }
    if (0 != session_store_remove(i)) {
        return;
    }

    c->suppress = i;
    PR_NOTICE("SESS: removed #%d %s", i, s.name);
    refresh(c);
    {
        char buf[64];

        snprintf(buf, sizeof(buf), "已删除 %s", s.name);
        msg_set(c, buf, UI_COL_WARN);
    }
}

static void save_cb(lv_event_t *e)
{
    UI_SESS_CTX *c = (UI_SESS_CTX *)lv_obj_get_user_data(lv_event_get_target(e));
    SESSION_T s;

    if (NULL == c) {
        return;
    }
    memset(&s, 0, sizeof(s));
    if (NULL == c->cb.on_current || 0 != c->cb.on_current(&s)) {
        msg_set(c, "本页还没有主机，先填好后重试", UI_COL_WARN);
        return;
    }
    if (0 != session_store_add(&s)) {
        msg_set(c, "保存失败：条目已满或主机为空", UI_COL_ERR_TEXT);
        return;
    }

    refresh(c);
    PR_NOTICE("SESS: saved %s %s:%u", session_store_proto_text(s.proto), s.host,
              (unsigned)s.port);
    {
        char buf[64];

        snprintf(buf, sizeof(buf), "已保存 %s", s.name);
        msg_set(c, buf, UI_COL_OK);
    }
}

static void cfg_cb(lv_event_t *e)
{
    UI_SESS_CTX *c = (UI_SESS_CTX *)lv_obj_get_user_data(lv_event_get_target(e));

    if (NULL == c) {
        return;
    }
    ui_sessions_hide(c);
    if (NULL != c->cb.on_open_cfg) {
        c->cb.on_open_cfg();
    }
}

static void close_cb(lv_event_t *e)
{
    UI_SESS_CTX *c = (UI_SESS_CTX *)lv_obj_get_user_data(lv_event_get_target(e));

    if (NULL != c) {
        ui_sessions_hide(c);
    }
}

/* ---------- 构建 ---------- */

static void build_row(UI_SESS_CTX *c, int i)
{
    int y = ROW_Y + i * (ROW_H + ROW_GAP);
    /* 阶段3-B：行走 ui_ds 按钮工厂（CARD 底/UI_COL_PRESSED 按下态/白字/字表
     * 核对组件内建，消除散值与按下态色字面量）。行高 38 保留（位置不变）。 */
    lv_obj_t *row = ui_ds_btn_bar_at(c->ov, ROW_X, y, ROW_W, ROW_H, "", UI_DS_BTN_CARD, NULL);

    lv_obj_set_user_data(row, c);
    lv_obj_add_event_cb(row, row_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(row, row_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(row, row_long_cb, LV_EVENT_LONG_PRESSED, NULL);

    c->name[i] = label_new(row, "-", UI_COL_TEXT_HI);
    lv_obj_set_pos(c->name[i], 10, 2);
    lv_obj_set_width(c->name[i], 226);
    lv_label_set_long_mode(c->name[i], LV_LABEL_LONG_DOT);

    c->sub[i] = label_new(row, "", UI_COL_TEXT_MID);
    lv_obj_set_pos(c->sub[i], 10, 19);
    lv_obj_set_width(c->sub[i], 250);
    lv_label_set_long_mode(c->sub[i], LV_LABEL_LONG_DOT);

    c->recent[i] = label_new(row, "最近", UI_COL_ACCENT);
    lv_obj_align(c->recent[i], LV_ALIGN_TOP_RIGHT, -8, 4);
    lv_obj_add_flag(c->recent[i], LV_OBJ_FLAG_HIDDEN);

    lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    c->rows[i] = row;
}

UI_SESS_CTX *ui_sessions_attach(lv_obj_t *page, const UI_SESS_CB_T *cb)
{
    UI_SESS_CTX *c = NULL;
    lv_obj_t *title = NULL;

    if (NULL == page || NULL == cb || s_pool_n >= POOL_N) {
        PR_ERR("SESS: attach failed (page=%p cb=%p n=%d)", (void *)page, (void *)cb, s_pool_n);
        return NULL;
    }

    c = &s_pool[s_pool_n++];
    memset(c, 0, sizeof(*c));
    c->cb = *cb;
    c->suppress = -1;

    c->ov = lv_obj_create(page);
    lv_obj_remove_style_all(c->ov);
    lv_obj_set_size(c->ov, OV_W, OV_H);
    lv_obj_set_pos(c->ov, 0, 0);
    lv_obj_set_style_bg_color(c->ov, lv_color_hex(UI_COL_BG), 0);
    lv_obj_set_style_bg_opa(c->ov, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(c->ov, lv_color_hex(UI_COL_PRIMARY), 0);
    lv_obj_set_style_border_width(c->ov, 1, 0);
    lv_obj_set_style_pad_all(c->ov, 8, 0);
    lv_obj_remove_flag(c->ov, LV_OBJ_FLAG_SCROLLABLE);

    title = label_new(c->ov, "会话（按最近使用排序）", UI_COL_ACCENT);
    lv_obj_set_pos(title, 0, 2);
    lv_obj_set_width(title, 220);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);

    c->hint = label_new(c->ov, "长按会话行可删除", UI_COL_TEXT_LO);
    lv_obj_align(c->hint, LV_ALIGN_TOP_RIGHT, -2, 6);

    /* r3b2：空态副行按页面区分——有"配置"钮的（VNC）主机在本页配置面板填；
     * 终端那一份保持"设置页"口径不变。r3b3：VNC 副行压到一行放得下（原 16 字
     * 折行后第三行只剩一个"」"） */
    c->empty = label_new(c->ov,
                         (NULL != cb->on_open_cfg) ? "暂无会话\n先点「配置」填好主机，再「存当前」"
                                                   : "暂无会话\n先在设置页填好主机，再点「存当前」",
                         UI_COL_TEXT_MID);
    lv_obj_set_pos(c->empty, 12, 150);
    lv_obj_set_width(c->empty, 280);
    lv_obj_set_style_text_align(c->empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(c->empty, LV_LABEL_LONG_WRAP);
    lv_obj_add_flag(c->empty, LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < SESSION_MAX; i++) {
        build_row(c, i);
    }

    if (NULL != cb->on_open_cfg) {
        lv_obj_t *b1 = btn_new(c->ov, 0, BTN_Y, 96, "存当前", UI_DS_BTN_PRIMARY, save_cb);
        lv_obj_t *b2 = btn_new(c->ov, 104, BTN_Y, 92, "配置", UI_DS_BTN_SECONDARY, cfg_cb);
        lv_obj_t *b3 = btn_new(c->ov, 204, BTN_Y, 100, "关闭", UI_DS_BTN_SECONDARY, close_cb);

        lv_obj_set_user_data(b1, c);
        lv_obj_set_user_data(b2, c);
        lv_obj_set_user_data(b3, c);
    } else {
        lv_obj_t *b1 = btn_new(c->ov, 0, BTN_Y, 148, "存当前", UI_DS_BTN_PRIMARY, save_cb);
        lv_obj_t *b2 = btn_new(c->ov, 156, BTN_Y, 148, "关闭", UI_DS_BTN_SECONDARY, close_cb);

        lv_obj_set_user_data(b1, c);
        lv_obj_set_user_data(b2, c);
    }

    lv_obj_add_flag(c->ov, LV_OBJ_FLAG_HIDDEN);

    PR_NOTICE("SESS: overlay ready");

    return c;
}

void ui_sessions_show(UI_SESS_CTX *c)
{
    if (NULL == c) {
        return;
    }
    refresh(c);
    lv_obj_remove_flag(c->ov, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(c->ov);
    c->visible = true;
    ui_kbd_hide();
}

void ui_sessions_hide(UI_SESS_CTX *c)
{
    if (NULL == c) {
        return;
    }
    lv_obj_add_flag(c->ov, LV_OBJ_FLAG_HIDDEN);
    c->visible = false;
}

bool ui_sessions_is_visible(const UI_SESS_CTX *c)
{
    return (NULL != c) && c->visible;
}
