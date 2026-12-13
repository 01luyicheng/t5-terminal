/**
 * @file ui_chat.c
 * @brief 大模型对话覆盖层：流式显示、上下文延续、key/服务/模型配置
 */

#include "ui_chat.h"
#include "ui_font.h"
#include "ui_kbd.h"
#include "ui_theme.h" /* 波 2c：设计令牌（按钮语义色收编） */
#include "ui_ds.h"    /* 阶段3-B：标签/文本框/按钮统一走 ui_ds 工厂 */
#include "llm_client.h"
#include "tal_api.h"

#include <stdio.h>
#include <string.h>

#define CHAT_W          320
#define CHAT_H          480 /* 覆盖层从屏幕顶端铺起，必须盖满整屏（原 412 是内容区高度，
                             * 底部 68px 会漏出下一层页面） */
#define CHAT_LOG_MAX    10
#define CHAT_STATUS_MAX 72

static lv_obj_t *s_ov = NULL;
static lv_obj_t *s_log = NULL;
static lv_obj_t *s_stream_lbl = NULL;
static lv_obj_t *s_status_lbl = NULL;
static lv_obj_t *s_input_ta = NULL;
static lv_timer_t *s_timer = NULL;

static lv_obj_t *s_log_items[CHAT_LOG_MAX];
static int s_log_n = 0;
static bool s_streaming_shown = false;

static lv_obj_t *s_cfg_ov = NULL;

/* ---------- 工具 ---------- */

/* 阶段3-B：标签统一走 ui_ds 组件（cjk_16/字表核对组件内建，消除 C4 直引
 * 字体）；颜色令牌覆盖保持既有色阶。w=0 → 不预设几何，由调用方布局。 */
static lv_obj_t *mk_label(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *lbl = ui_ds_status_line(parent, 0, 0, 0, text, UI_DS_ST_INFO);

    if (NULL != lbl) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
    }
    return lbl;
}

/* 阶段3-B：按钮走 ui_ds 工厂（按下态/白字/字表核对组件内建）。保持原
 * lv_event_cb_t 回调：cb=NULL 建钮后再挂原回调与 user_data，行为不变。 */
static lv_obj_t *mk_btn(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                        ui_ds_btn_style_t style, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *btn = ui_ds_btn_bar_at(parent, x, y, w, h, text, style, NULL);

    if (NULL != cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, ud);
    }
    return btn;
}

static void status_set(const char *text, uint32_t color)
{
    if (NULL == s_status_lbl) {
        return;
    }
    lv_label_set_text(s_status_lbl, text);
    lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(color), 0);
}

static void log_scroll_bottom(void)
{
    if (NULL != s_log) {
        lv_obj_scroll_to_y(s_log, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

/* 往日志里追加一条，超过上限删最旧，避免控件无限增长 */
static void log_add(const char *who, const char *text, uint32_t color)
{
    char buf[LLM_REPLY_MAX + 32];
    lv_obj_t *lbl = NULL;

    if (NULL == s_log) {
        return;
    }

    if (s_log_n >= CHAT_LOG_MAX && NULL != s_log_items[0]) {
        lv_obj_delete(s_log_items[0]);
        memmove(&s_log_items[0], &s_log_items[1], sizeof(s_log_items[0]) * (CHAT_LOG_MAX - 1));
        s_log_n = CHAT_LOG_MAX - 1;
    }

    snprintf(buf, sizeof(buf), "%s%s", who, text);
    lbl = mk_label(s_log, buf, color);
    lv_obj_set_width(lbl, 292);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);

    s_log_items[s_log_n++] = lbl;
    log_scroll_bottom();
}

/* ---------- 配置覆盖层 ---------- */

static lv_obj_t *cfg_ta(lv_obj_t *parent, int y, const char *placeholder, bool mask)
{
    /* 阶段3-B：ui_ds_textfield（PANEL 底/BORDER 描边/聚焦 PRIMARY/字体与
     * 字表核对内建）。pg=NULL：chat 覆盖层关闭即整层删除，收键盘由
     * cfg_close/chat_close 显式处理，无需 shell 生命周期。 */
    lv_obj_t *ta = ui_ds_textfield(NULL, parent, 10, y, 280, 34, placeholder, 0, mask);

    lv_obj_set_style_pad_all(ta, 4, 0); /* 保持迁移前文本内边距 */
    if (mask) {
        lv_textarea_set_password_bullet(ta, "*"); /* 保持迁移前掩码字形 */
    }
    return ta;
}

static void cfg_close(void)
{
    if (NULL != s_cfg_ov) {
        lv_obj_delete(s_cfg_ov);
        s_cfg_ov = NULL;
    }
    ui_kbd_hide();
}

static void cfg_close_cb(lv_event_t *e)
{
    (void)e;
    cfg_close();
}

static void cfg_reset_pin_cb(lv_event_t *e)
{
    (void)e;
    llm_forget_pin();
    status_set("证书指纹已清除，下次连接重新信任", UI_COL_WARN);
}

static void cfg_save_cb(lv_event_t *e)
{
    lv_obj_t *panel = (lv_obj_t *)lv_event_get_user_data(e);
    const char *key = NULL;
    const char *host = NULL;
    const char *model = NULL;
    int rt = 0;

    if (NULL == panel) {
        return;
    }
    /* 子控件顺序：0 标题、1 key、2 服务、3 模型 */
    key = lv_textarea_get_text(lv_obj_get_child(panel, 1));
    host = lv_textarea_get_text(lv_obj_get_child(panel, 2));
    model = lv_textarea_get_text(lv_obj_get_child(panel, 3));

    rt = llm_save_cfg(key, host, model);

    if (0 != rt) {
        status_set("保存失败：存储写入出错", UI_COL_ERR_TEXT);
    } else {
        status_set("已保存（key 留空则保持原值）", UI_COL_OK);
    }
    cfg_close();
}

static void cfg_open_cb(lv_event_t *e)
{
    lv_obj_t *panel = NULL;
    lv_obj_t *lbl = NULL;
    char host[LLM_HOST_MAX + 1] = {0};
    char key[LLM_KEY_MAX + 1] = {0};
    char model[LLM_MODEL_MAX + 1] = {0};

    (void)e;

    if (NULL != s_cfg_ov) {
        return;
    }

    (void)llm_load_cfg(key, sizeof(key), host, sizeof(host), model, sizeof(model));

    s_cfg_ov = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_cfg_ov);
    lv_obj_set_size(s_cfg_ov, CHAT_W, CHAT_H);
    lv_obj_set_pos(s_cfg_ov, 0, 0);
    lv_obj_set_style_bg_color(s_cfg_ov, lv_color_hex(UI_COL_MODAL_SCRIM), 0);
    lv_obj_set_style_bg_opa(s_cfg_ov, LV_OPA_70, 0);
    lv_obj_add_flag(s_cfg_ov, LV_OBJ_FLAG_CLICKABLE);

    panel = lv_obj_create(s_cfg_ov);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, 300, 340);
    lv_obj_set_pos(panel, 10, 36);
    lv_obj_set_style_bg_color(panel, lv_color_hex(UI_COL_BG), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, UI_RADIUS_MODAL, 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(UI_COL_PRIMARY), 0);
    lv_obj_set_style_pad_all(panel, 0, 0);

    lbl = mk_label(panel, "AI 配置（key 只写加密 KV，不明文显示）", UI_COL_ACCENT);
    lv_obj_set_pos(lbl, 10, 8);

    /* 子控件顺序：0 标题、1 key、2 服务、3 模型。回填必须与创建顺序严格对齐：
     * 历史 bug（审计 06/09 号 P1）把 host 填进 key 框、model 填进服务框，一保存
     * 就把 KV 里的 key/host 互相覆盖。key 属凭据，按掩码铁律一律不回填（留空=
     * 保持原值），host/model 是普通配置，回填真值。 */
    cfg_ta(panel, 40, "API Key（留空=不修改）", true);
    cfg_ta(panel, 84, "服务地址 https://api.example.com", false);
    cfg_ta(panel, 128, "模型名 gpt-4o-mini", false);
    lv_textarea_set_text(lv_obj_get_child(panel, 2), host);
    lv_textarea_set_text(lv_obj_get_child(panel, 3), model);

    snprintf(host, sizeof(host), "%s", llm_pin_text());
    lbl = mk_label(panel, (host[0] != '\0') ? host : "指纹未设置", UI_COL_TEXT_MID);
    lv_obj_set_pos(lbl, 10, 172);

    (void)mk_btn(panel, 10, 200, 130, 34, "重置证书指纹", UI_DS_BTN_WARN, cfg_reset_pin_cb, NULL);
    (void)mk_btn(panel, 10, 244, 130, 36, "保存", UI_DS_BTN_PRIMARY, cfg_save_cb, panel);
    (void)mk_btn(panel, 160, 244, 130, 36, "关闭", UI_DS_BTN_SECONDARY, cfg_close_cb, NULL);
}

/* ---------- 对话 ---------- */

static void send_cb(lv_event_t *e)
{
    const char *text = (NULL != s_input_ta) ? lv_textarea_get_text(s_input_ta) : "";
    int rt = 0;

    (void)e;

    if (NULL == text || '\0' == text[0]) {
        return;
    }
    if (strlen(text) > LLM_TEXT_MAX) {
        status_set("内容太长（上限 220 字）", UI_COL_ERR_TEXT);
        return;
    }
    if (LLM_BUSY == llm_state()) {
        status_set("上一条还在回复，点「停止」可取消", UI_COL_WARN);
        return;
    }
    if (!llm_has_key()) {
        status_set("请先点「配置」填写 API Key", UI_COL_WARN);
        return;
    }

    log_add("我：", text, UI_COL_ACCENT);
    lv_textarea_set_text(s_input_ta, "");

    rt = llm_send(text);
    if (0 != rt) {
        status_set("发送失败（检查配置或内存）", UI_COL_ERR_TEXT);
        return;
    }

    s_streaming_shown = false;
    status_set("回复中…", UI_COL_WARN);
}

static void stop_cb(lv_event_t *e)
{
    (void)e;
    llm_cancel();
    status_set("正在取消…", UI_COL_WARN);
}

static void clear_cb(lv_event_t *e)
{
    int i = 0;

    (void)e;

    if (LLM_BUSY == llm_state()) {
        status_set("回复中不能清空", UI_COL_WARN);
        return;
    }
    for (i = 0; i < s_log_n; i++) {
        if (NULL != s_log_items[i]) {
            lv_obj_delete(s_log_items[i]);
        }
    }
    s_log_n = 0;
    s_streaming_shown = false;
    llm_clear_context();
    status_set("已清空（上下文已重置）", UI_COL_OK);
}

/* 流式刷新：100 ms 拉一次快照，状态变了才动控件 */
static void tick_cb(lv_timer_t *t)
{
    LLM_STATE_E st = llm_state();

    (void)t;

    if (LLM_BUSY == st) {
        const char *r = llm_reply();

        if (NULL != r && '\0' != r[0]) {
            if (!s_streaming_shown) {
                s_stream_lbl = mk_label(s_log, "", UI_COL_TEXT_HI);
                lv_obj_set_width(s_stream_lbl, 292);
                lv_label_set_long_mode(s_stream_lbl, LV_LABEL_LONG_WRAP);
                s_streaming_shown = true;
            }
            lv_label_set_text(s_stream_lbl, r);
            log_scroll_bottom();
            status_set("回复中…", UI_COL_WARN);
        }
        return;
    }

    if (LLM_DONE == st) {
        const char *r = llm_reply();

        if (s_streaming_shown && NULL != s_stream_lbl) {
            /* 流式标签转为正式日志条目，避免重复显示 */
            if (s_log_n < CHAT_LOG_MAX) {
                s_log_items[s_log_n++] = s_stream_lbl;
            } else {
                lv_obj_delete(s_stream_lbl);
            }
            s_stream_lbl = NULL;
        } else if (NULL != r && '\0' != r[0]) {
            log_add("AI：", r, UI_COL_TEXT_HI);
        }
        s_streaming_shown = false;
        llm_ack();
        status_set("完成，可继续追问", UI_COL_OK);
        log_scroll_bottom();
        return;
    }

    if (LLM_ERROR == st) {
        const char *err = llm_error();

        if (s_streaming_shown && NULL != s_stream_lbl) {
            lv_obj_delete(s_stream_lbl);
            s_stream_lbl = NULL;
        }
        s_streaming_shown = false;
        status_set((NULL != err && '\0' != err[0]) ? err : "请求失败", UI_COL_ERR_TEXT);
        llm_ack();
    }
}

static void chat_close_cb(lv_event_t *e)
{
    (void)e;

    if (LLM_BUSY == llm_state()) {
        llm_cancel();
    }
    if (NULL != s_timer) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    ui_kbd_hide();
    if (NULL != s_ov) {
        lv_obj_delete(s_ov);
        s_ov = NULL;
    }
    s_log = NULL;
    s_stream_lbl = NULL;
    s_log_n = 0;
    s_streaming_shown = false;
}

void ui_chat_open_cfg(void)
{
    ui_chat_open();
    cfg_open_cb(NULL);
}

void ui_chat_open(void)
{
    lv_obj_t *lbl = NULL;

    if (NULL != s_ov) {
        return;
    }

    s_ov = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_ov);
    lv_obj_set_size(s_ov, CHAT_W, CHAT_H);
    lv_obj_set_pos(s_ov, 0, 0);
    lv_obj_set_style_bg_color(s_ov, lv_color_hex(UI_COL_BG), 0);
    lv_obj_set_style_bg_opa(s_ov, LV_OPA_COVER, 0);

    lbl = mk_label(s_ov, "AI 对话", UI_COL_ACCENT);
    lv_obj_set_pos(lbl, 8, 6);

    (void)mk_btn(s_ov, 250, 2, 64, 28, "关闭", UI_DS_BTN_SECONDARY, chat_close_cb, NULL);

    s_log = lv_obj_create(s_ov);
    lv_obj_remove_style_all(s_log);
    lv_obj_set_pos(s_log, 8, 34);
    lv_obj_set_size(s_log, 304, 226);
    lv_obj_set_flex_flow(s_log, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_log, 6, 0);
    lv_obj_set_scroll_dir(s_log, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_log, LV_SCROLLBAR_MODE_AUTO);

    log_add("", "输入问题后点「发送」。首次使用先点「配置」填 key 与服务地址。", UI_COL_TEXT_MID);

    /* 阶段3-B：输入框走 ui_ds_textfield（聚焦自动 bind 键盘/描边/字体内建） */
    s_input_ta = ui_ds_textfield(NULL, s_ov, 8, 266, 216, 36, "问点什么…", 0, false);
    lv_obj_set_style_pad_all(s_input_ta, 4, 0);

    (void)mk_btn(s_ov, 232, 266, 80, 36, "发送", UI_DS_BTN_PRIMARY, send_cb, NULL);
    (void)mk_btn(s_ov, 8, 306, 70, 30, "配置", UI_DS_BTN_PURPLE, cfg_open_cb, NULL);
    (void)mk_btn(s_ov, 86, 306, 70, 30, "清空", UI_DS_BTN_MUTED, clear_cb, NULL);
    (void)mk_btn(s_ov, 164, 306, 70, 30, "停止", UI_DS_BTN_WARN, stop_cb, NULL);

    s_status_lbl = mk_label(s_ov, llm_has_key() ? "就绪" : "请先点「配置」填写 API Key",
                           UI_COL_TEXT_MID);
    lv_obj_set_pos(s_status_lbl, 8, 344);
    lv_obj_set_width(s_status_lbl, 304);
    lv_label_set_long_mode(s_status_lbl, LV_LABEL_LONG_WRAP);

    s_timer = lv_timer_create(tick_cb, 100, NULL);
}
