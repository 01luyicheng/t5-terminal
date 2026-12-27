/**
 * @file ui_chat.c
 * @brief AI 对话子页（r4a2，原全屏覆盖层改造）：流式显示、上下文延续。
 *
 * r4a2 变更：由全屏覆盖层改为设置页子页（ui_ds_page_shell 页壳，形态同
 * ui_wifi 接入）。键盘让位（本批核心）：聚焦输入框时把 body 的 pad_bottom
 * 加大到键盘顶之上（弹性列自动把输入行顶到键盘上方 8px、消息区相应缩短），
 * 100ms 定时器检测键盘收起后恢复 8。配置（key/服务/模型/指纹）整块移出，
 * 由设置页"AI 配置"子页实现；"清空"同步移出（ui_chat_clear 供其调用）。
 * 发送/接收/流式/取消的业务逻辑与原 send_cb/stop_cb/clear_cb/tick_cb 一致。
 */

#include "ui_chat.h"
#include "ui_font.h"
#include "ui_kbd.h"
#include "ui_theme.h" /* 波 2c：设计令牌 */
#include "ui_ds.h"    /* 阶段3-B：标签/文本框/按钮/页壳统一走 ui_ds 工厂 */
#include "llm_client.h"
#include "tal_api.h"

#include <stdio.h>
#include <string.h>

#define CHAT_LOG_MAX    10
#define CHAT_KBD_TOP    232 /* 开启中文输入时键盘顶（480 - 248，含 32 候选栏）；关时动态取 264 */
#define CHAT_BODY_PAD_B 8   /* body 常态底部内边距（弹性列铺满用） */

static ui_ds_page_t *s_pg = NULL;       /* 页壳（根容器常驻，显隐由设置页管） */
static lv_obj_t *s_log = NULL;          /* 消息区（body 内 flex_grow=1，竖向滚动） */
static lv_obj_t *s_stream_lbl = NULL;
static lv_obj_t *s_input_ta = NULL;
static lv_obj_t *s_send_btn = NULL;     /* 唯一按钮：空闲"发送"/生成中"停止" */
static bool s_btn_busy = false;         /* 按钮当前态（没变不重绘） */
static lv_timer_t *s_timer = NULL;      /* 100ms 流式/状态轮询（on_show 起） */
static lv_timer_t *s_kbd_timer = NULL;  /* 100ms 键盘收起检测（on_show 起） */
static bool s_kbd_vis_last = false;     /* 上次键盘可见态（true→false 时回弹） */
static int s_kbd_top_last = 0;          /* 上次键盘顶（IME 候选栏显隐会变 232/264） */
static bool s_entered = false;          /* 首次进入提示只放一次 */

static lv_obj_t *s_log_items[CHAT_LOG_MAX];
static int s_log_n = 0;
static bool s_streaming_shown = false;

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

/* 页壳状态行承担原 s_status_lbl：颜色走语义档（对齐原 UI_COL_* 三级灰/绿/
 * 黄/红用意） */
static void status_set(const char *text, ui_ds_st_t st)
{
    if (NULL != s_pg) {
        ui_ds_page_status(s_pg, text, st);
    }
}

/* 静态状态（就绪/未配置）：notify_cfg 与 on_show 共用 */
static void status_refresh(void)
{
    status_set(llm_has_key() ? "就绪" : "请先配置 API 密钥",
               llm_has_key() ? UI_DS_ST_OK : UI_DS_ST_WARN);
}

/* 唯一按钮按生成态同步：文本没变不重复 set（tick_cb/on_show 调） */
static void btn_sync(void)
{
    bool busy = (LLM_BUSY == llm_state());

    if (NULL == s_send_btn || busy == s_btn_busy) {
        return;
    }
    s_btn_busy = busy;
    ui_ds_btn_set_text(s_send_btn, busy ? "停止" : "发送");
    ui_ds_btn_set_style(s_send_btn, busy ? UI_DS_BTN_DANGER : UI_DS_BTN_PRIMARY);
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
    lv_obj_set_width(lbl, LV_PCT(100)); /* 消息区 296 宽（body 320 - 左右 12），自动换行 */
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);

    s_log_items[s_log_n++] = lbl;
    log_scroll_bottom();
}

/* ---------- 键盘让位（r4a2 核心） ---------- */

/* 键盘弹出：body 的 pad_bottom 抬到键盘顶上方 8px（body 屏幕底边 443 →
 * 443-(264-8)=187），弹性列自动把输入行顶到键盘正上方、消息区相应缩短；
 * 收起：恢复常态 8。body 不可滚动、无锚点滚动，纯 flex 收缩，与设置页
 * C1-C4 锚点机制互不干扰（kbd_pad_apply 对本子页短路，见 ui_settings.c） */
static void chat_kbd_pad(bool on)
{
    if (NULL == s_pg) {
        return;
    }
    if (on) {
        lv_area_t a;
        int top = ui_kbd_top_y(); /* 264（无候选栏）/232（中文输入激活），关时不变 */

        lv_obj_get_coords(ui_ds_page_body(s_pg), &a);
        lv_obj_set_style_pad_bottom(ui_ds_page_body(s_pg), (int)a.y2 - (top - 8), 0);
    } else {
        lv_obj_set_style_pad_bottom(ui_ds_page_body(s_pg), CHAT_BODY_PAD_B, 0);
    }
}

/* 输入框聚焦：ui_ds_textfield 自带 ui_kbd_bind（保留），这里额外加让位 */
static void ta_focus_pad_cb(lv_event_t *e)
{
    (void)e;
    chat_kbd_pad(true);
}

/* 100ms 键盘收起检测：true→false 时把 pad_bottom 恢复 8（只在 on_show 后
 * 运行，on_hide 停表）。同款写法见 ui_settings.c kbd_hide_timer_cb */
static void kbd_timer_cb(lv_timer_t *t)
{
    bool vis = ui_kbd_is_visible();
    int top = vis ? ui_kbd_top_y() : 0;

    (void)t;
    if (s_kbd_vis_last && !vis) {
        chat_kbd_pad(false);
    } else if (vis && top != s_kbd_top_last) {
        /* 键盘在屏期间几何变化（中文输入开关/网关可用态）→ 重新让位 */
        chat_kbd_pad(true);
    }
    s_kbd_vis_last = vis;
    s_kbd_top_last = top;
}

/* ---------- 对话（发送/停止/清空/流式逻辑与原实现逐字一致，仅状态行换壳） ---------- */

static void send_action(void)
{
    const char *text = (NULL != s_input_ta) ? lv_textarea_get_text(s_input_ta) : "";
    int rt = 0;

    if (NULL == text || '\0' == text[0]) {
        return;
    }
    if (strlen(text) > LLM_TEXT_MAX) {
        status_set("内容太长（上限 220 字）", UI_DS_ST_ERR);
        return;
    }
    if (LLM_BUSY == llm_state()) {
        status_set("上一条还在回复，点「停止」可取消", UI_DS_ST_WARN);
        return;
    }
    if (!llm_has_key()) {
        status_set("请先点「配置」填写 API Key", UI_DS_ST_WARN);
        return;
    }

    log_add("我：", text, UI_COL_TEXT_HI); /* r4a2：用户发言=一级文字 */
    lv_textarea_set_text(s_input_ta, "");

    rt = llm_send(text);
    if (0 != rt) {
        status_set("发送失败（检查配置或内存）", UI_DS_ST_ERR);
        return;
    }

    /* r4a3：发送成功收起软键盘（键盘弹出时消息区仅约 108px 高，看不到完整
     * 回复；收起后本页 100ms 定时器自动复原 body 底部内边距）。失败不收 */
    ui_kbd_hide();

    s_streaming_shown = false;
    status_set("回复中…", UI_DS_ST_WARN);
}

static void stop_action(void)
{
    llm_cancel();
    status_set("正在取消…", UI_DS_ST_WARN);
}

/* 唯一按钮：空闲=发送（send_cb 原逻辑）、生成中=停止（stop_cb 原逻辑） */
static void send_btn_cb(lv_event_t *e)
{
    (void)e;
    if (LLM_BUSY == llm_state()) {
        stop_action();
    } else {
        send_action();
    }
}

/* 流式刷新：100 ms 拉一次快照，状态变了才动控件 */
static void tick_cb(lv_timer_t *t)
{
    LLM_STATE_E st = llm_state();

    (void)t;
    btn_sync();

    if (LLM_BUSY == st) {
        const char *r = llm_reply();

        if (NULL != r && '\0' != r[0]) {
            if (!s_streaming_shown) {
                s_stream_lbl = mk_label(s_log, "", UI_COL_TEXT_MID); /* AI 回复=二级文字 */
                lv_obj_set_width(s_stream_lbl, LV_PCT(100));
                lv_label_set_long_mode(s_stream_lbl, LV_LABEL_LONG_WRAP);
                s_streaming_shown = true;
            }
            lv_label_set_text(s_stream_lbl, r);
            log_scroll_bottom();
            status_set("回复中…", UI_DS_ST_WARN);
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
            log_add("AI：", r, UI_COL_TEXT_MID);
        }
        s_streaming_shown = false;
        llm_ack();
        status_set("完成，可继续追问", UI_DS_ST_OK);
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
        status_set((NULL != err && '\0' != err[0]) ? err : "请求失败", UI_DS_ST_ERR);
        llm_ack();
    }
}

/* ---------- 生命周期与对外接口 ---------- */

ui_ds_page_t *ui_chat_create(lv_obj_t *parent, ui_chat_cb_t on_back, ui_chat_cb_t on_cfg)
{
    ui_ds_page_cfg_t cfg = {0};
    lv_obj_t *body = NULL;
    lv_obj_t *row = NULL;

    if (NULL != s_pg) {
        return s_pg; /* 只建一次 */
    }
    cfg.title = "AI 助手";
    cfg.back = UI_DS_BACK_CB;
    cfg.on_back = on_back;
    cfg.primary_text = "配置";
    cfg.primary_cb = on_cfg;
    cfg.status0 = NULL; /* 状态行由 on_show 按 llm_has_key() 刷 */
    s_pg = ui_ds_page_shell(parent, &cfg);
    lv_obj_add_flag(ui_ds_page_root(s_pg), LV_OBJ_FLAG_HIDDEN);

    body = ui_ds_page_body(s_pg);
    /* 竖向弹性列：消息区 flex_grow=1 + 输入行 40 高正好填满 332 高 body，
     * body 本身不可滚动（键盘让位靠 flex 收缩，不走滚动） */
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(body, 12, 0);
    lv_obj_set_style_pad_right(body, 12, 0);
    lv_obj_set_style_pad_top(body, 8, 0);
    lv_obj_set_style_pad_bottom(body, CHAT_BODY_PAD_B, 0);
    lv_obj_set_style_pad_row(body, 8, 0);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);

    /* 消息区：竖向滚动 + pad_row 6（沿用原 log 区做法） */
    s_log = lv_obj_create(body);
    lv_obj_remove_style_all(s_log);
    lv_obj_set_width(s_log, LV_PCT(100));
    lv_obj_set_flex_grow(s_log, 1);
    lv_obj_set_flex_flow(s_log, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_log, 6, 0);
    lv_obj_set_scroll_dir(s_log, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_log, LV_SCROLLBAR_MODE_AUTO);

    /* 输入行：透明容器，输入框 216 + 8 间隙 + 按钮 72 = 296（行宽） */
    row = lv_obj_create(body);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 40);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    /* pg 传本页页壳：切页时键盘由 shell/ui_settings 的 unbind 路径统一收起。
     * one_line 模式会把高度改成内容高：重设回 40（同 ui_settings ta_new） */
    s_input_ta = ui_ds_textfield(s_pg, row, 0, 0, 216, 40, "问点什么…", 0, false);
    lv_obj_set_height(s_input_ta, 40);
    lv_obj_set_style_pad_top(s_input_ta, 9, 0);
    lv_obj_set_style_pad_bottom(s_input_ta, 9, 0);
    lv_obj_set_style_pad_left(s_input_ta, 4, 0);
    lv_obj_set_style_pad_right(s_input_ta, 4, 0);
    lv_obj_add_event_cb(s_input_ta, ta_focus_pad_cb, LV_EVENT_FOCUSED, NULL);

    s_send_btn = ui_ds_btn_at(row, 224, 0, 72, "发送", UI_DS_BTN_PRIMARY, NULL);
    lv_obj_add_event_cb(s_send_btn, send_btn_cb, LV_EVENT_CLICKED, NULL);
    s_btn_busy = false;

    return s_pg;
}

void ui_chat_on_show(void)
{
    if (NULL == s_pg) {
        return;
    }
    /* 首次进入放一条系统提示（r12：已配置不再引导去"配置"；未配置时引导） */
    if (!s_entered) {
        s_entered = true;
        if (llm_has_key()) {
            log_add("", "输入问题后点「发送」。", UI_COL_TEXT_LO);
        } else {
            log_add("", "还没有配置 API 密钥，点右上角「配置」填写", UI_COL_TEXT_LO);
        }
    }
    chat_kbd_pad(false); /* 上次键盘态残留的让位 pad 复原（收键盘由设置页统一做） */
    status_refresh();
    btn_sync();
    if (NULL == s_timer) {
        s_timer = lv_timer_create(tick_cb, 100, NULL);
    }
    if (NULL == s_kbd_timer) {
        s_kbd_timer = lv_timer_create(kbd_timer_cb, 100, NULL);
    }
}

void ui_chat_on_hide(void)
{
    /* 生成中离开页面：沿用原 chat_close_cb 的处理（取消生成），定时器停掉 */
    if (LLM_BUSY == llm_state()) {
        llm_cancel();
    }
    if (NULL != s_timer) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (NULL != s_kbd_timer) {
        lv_timer_delete(s_kbd_timer);
        s_kbd_timer = NULL;
    }
    s_kbd_vis_last = false;
}

void ui_chat_notify_cfg(void)
{
    status_refresh(); /* 页壳状态行常驻，页面隐藏时刷新同样生效 */
}

/* 原 clear_cb 的清空逻辑（配置页"清空对话"确认后调用），业务不变 */
void ui_chat_clear(void)
{
    int i = 0;

    if (LLM_BUSY == llm_state()) {
        status_set("回复中不能清空", UI_DS_ST_WARN);
        return;
    }
    for (i = 0; i < s_log_n; i++) {
        if (NULL != s_log_items[i]) {
            lv_obj_delete(s_log_items[i]);
        }
    }
    s_log_n = 0;
    s_streaming_shown = false;
    s_stream_lbl = NULL;
    /* 只清会话历史（多轮上下文），配置/指纹不动 */
    llm_clear_history();
    status_set("已清空（上下文已重置）", UI_DS_ST_OK);
}
