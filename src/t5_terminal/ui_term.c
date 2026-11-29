/**
 * @file ui_term.c
 * @brief P4 TERM 页：SSH 数据喂给 VT 缓冲，脏行渲染进 canvas，底部九个特殊键
 *
 * 线程约定：SSH 收包回调只调 vt_feed()（不碰 LVGL）；
 * 渲染和控件操作只在 LVGL 定时器（100 ms）里做。
 */

#include "ui_term.h"
#include "ui_font.h"
#include "ui_text.h"
#include "ui_settings.h"
#include "ui_kbd.h"
#include "ui_sessions.h"
#include "session_store.h"
#include "ui_theme.h" /* 波 2b：设计令牌（按下态/圆角/信息条 32 高规范） */
#include "vt.h"
#include "ssh_client.h"
#include "tal_api.h"

#include <stdio.h>
#include <string.h>

#define TERM_W        320
#define TERM_H        336 /* 波 2b：352→336（=VT_ROWS 21 x 16），信息条让位 12px */
#define TERM_STRIDE   (TERM_W * 2) /* RGB565 每行字节数 */
#define TERM_INFO_Y   0
#define TERM_INFO_H   32 /* 波 2b：20→32（信息条最小 32 高规范） */
#define TERM_CANVAS_Y 34
#define TERM_KEYS_Y   376
#define TERM_KEYS_H   36
#define TERM_KEY_W    34
#define TERM_KEY_GAP  1

#define TERM_KEY_NUM  9

static lv_obj_t *s_page = NULL;
static lv_obj_t *s_canvas = NULL;
static lv_obj_t *s_info_lbl = NULL;
static uint16_t *s_buf = NULL;
static UI_SESS_CTX *s_sess = NULL;

static bool s_visible = false;
static bool s_shell_resized = false;
static char s_conn_text[80] = "-";

/* 当前活动会话（同一时刻只有一条 SSH 连接，切换即断开旧会话） */
static char s_active_host[64];
static uint16_t s_active_port;
static char s_note[72];
static uint32_t s_note_until;

static uint32_t s_frames = 0;
static uint32_t s_fps = 0;
static uint32_t s_fps_t0 = 0;

/* 断线重连：记住用户发起的连接参数，会话断开后按 3 s 退避自动重连 */
static SSH_CFG_T s_cfg;
static bool s_cfg_ok = false;
static uint32_t s_retry_at = 0;
static int s_retry_cnt = 0;

/* 底部特殊键：^C ^D ESC TAB 方向键 KBD。
 * 波 2b 字表结论：lv_font_cjk_16 的 --symbols 不含 U+2190~2193（←↑↓→），
 * LV_SYMBOL_* 属 FontAwesome 也不在本字表——保留 ASCII 代符 "< ^ v >"。 */
static const char *s_key_labels[TERM_KEY_NUM] = {"^C", "^D", "ESC", "TAB", "<", "^", "v", ">", "KBD"};
static const char *s_key_bytes[TERM_KEY_NUM] = {"\x03", "\x04", "\x1b", "\t",
                                                "\x1b[D", "\x1b[A", "\x1b[B", "\x1b[C", NULL};

/* ---------- 工具 ---------- */

static lv_obj_t *label_new(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);

    lv_label_set_text(lbl, text);
    if (font) {
        lv_obj_set_style_text_font(lbl, font, 0);
    }
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);

    return lbl;
}

static lv_obj_t *btn_new(lv_obj_t *parent, int x, int y, int w, int h, const char *text, uint32_t bg,
                         lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl = NULL;

    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, UI_RADIUS, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);

    lbl = label_new(btn, text, &lv_font_cjk_16, 0xffffff);
    lv_obj_center(lbl);

    if (cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }

    return btn;
}

/* ---------- 状态显示 ---------- */

static uint32_t state_color(SSH_CLIENT_STATE_E st)
{
    switch (st) {
    case SSH_ST_SHELL:
        return UI_COL_OK; /* 绿：已进 shell */
    case SSH_ST_CONNECTING:
    case SSH_ST_HANDSHAKE:
    case SSH_ST_AUTH:
        return UI_COL_WARN; /* 黄：握手中 */
    case SSH_ST_ERROR:
        return UI_COL_ERR_TEXT; /* 红：出错 */
    default:
        return UI_COL_TEXT_MID; /* 灰：空闲 */
    }
}

static void info_refresh(void)
{
    const char *st_text = ssh_client_state_text();
    char buf[128];
    uint32_t now = (uint32_t)tal_system_get_millisecond();

    if (NULL == s_info_lbl) {
        return;
    }
    /* 会话切换提示优先显示 3 s，让用户明确旧会话已断开 */
    if ('\0' != s_note[0] && (int32_t)(s_note_until - now) > 0) {
        lv_label_set_text(s_info_lbl, s_note);
        lv_obj_set_style_text_color(s_info_lbl, lv_color_hex(UI_COL_WARN), 0);
        return;
    }
    s_note[0] = '\0';
    if (NULL == st_text) {
        st_text = "?";
    }
    if (SSH_ST_ERROR == ssh_client_state()) {
        /* 出错时把底层原因翻成人话（超时/认证失败/主机密钥不符…） */
        snprintf(buf, sizeof(buf), "SSH: 出错  %s", ui_text_err(ssh_client_last_error()));
    } else {
        snprintf(buf, sizeof(buf), "SSH: %s %s", ui_text_ssh_state(st_text), s_conn_text);
    }
    lv_label_set_text(s_info_lbl, buf);
    lv_obj_set_style_text_color(s_info_lbl, lv_color_hex(state_color(ssh_client_state())), 0);
}

/* ---------- 数据 / 按键 ---------- */

/* SSH 收包线程：只喂 VT 缓冲，绝不碰 LVGL */
static void __on_ssh_data(const uint8_t *data, uint32_t len)
{
    vt_feed(data, len);
}

/* 软键盘原始回调：直接发单字节 */
static void __on_kbd_raw(uint8_t ch)
{
    if (SSH_ST_SHELL != ssh_client_state()) {
        return;
    }
    ssh_client_send(&ch, 1);
}

static void send_bytes(const char *bytes, uint32_t len)
{
    if (bytes == NULL || len == 0) {
        return;
    }
    if (SSH_ST_SHELL != ssh_client_state()) {
        return;
    }
    ssh_client_send((const uint8_t *)bytes, len);
}

static void key_bar_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    if (idx < 0 || idx >= TERM_KEY_NUM) {
        return;
    }

    /* 最后一个键是软键盘开关 */
    if (TERM_KEY_NUM - 1 == idx) {
        if (ui_kbd_is_visible()) {
            ui_kbd_hide();
        } else {
            ui_kbd_show();
        }
        return;
    }

    send_bytes(s_key_bytes[idx], (uint32_t)strlen(s_key_bytes[idx]));
}

/* 真正发起连接：记住参数，供断线重试使用
 * 同一时刻只允许一条 SSH 连接：目标不同就先断开旧会话并清屏，界面明确提示"已断开"。 */
static void term_open(const SSH_CFG_T *cfg, const char *name)
{
    SSH_CLIENT_STATE_E st = ssh_client_state();
    uint16_t port = (0 != cfg->port) ? cfg->port : 22;

    if ('\0' != s_active_host[0] && SSH_ST_IDLE != st &&
        (0 != strcmp(s_active_host, cfg->host) || port != s_active_port)) {
        snprintf(s_note, sizeof(s_note), "已断开 %.22s，切换中…", name);
        s_note_until = (uint32_t)tal_system_get_millisecond() + 3000;
        PR_NOTICE("TERM SWITCH: close %s:%u -> %s:%u", s_active_host, (unsigned)s_active_port,
                  cfg->host, (unsigned)port);
        ssh_client_close();
        vt_reset();
        if (NULL != s_buf) {
            vt_render(s_buf, TERM_STRIDE);
            vt_take_update();
            lv_obj_invalidate(s_canvas);
        }
    }

    snprintf(s_active_host, sizeof(s_active_host), "%s", cfg->host);
    s_active_port = port;
    ui_term_set_conn_text(cfg->host);
    s_cfg = *cfg;
    s_cfg_ok = true;
    s_retry_at = 0;
    s_retry_cnt = 0;
    if (0 != ssh_client_open(cfg)) {
        PR_ERR("TERM CONN: ssh_client_open(%s) failed", cfg->host);
    } else {
        PR_NOTICE("TERM CONN: opening %s:%u", cfg->host, (unsigned)cfg->port);
    }
}

static void conn_cb(lv_event_t *e)
{
    SSH_CFG_T cfg;

    (void)e;

    if (0 != ui_settings_apply_cfg(&cfg) || cfg.host[0] == '\0') {
        ui_term_set_conn_text("未配置");
        PR_ERR("TERM CONN: no ssh config in SET page");
        return;
    }
    term_open(&cfg, cfg.host);
}

/* ---------- 会话列表 ---------- */

/* 把 SET 页当前的 SSH 配置转成一条会话 */
static int term_current_session(SESSION_T *out)
{
    SSH_CFG_T cfg;

    if (NULL == out || 0 != ui_settings_apply_cfg(&cfg) || '\0' == cfg.host[0]) {
        return -1;
    }

    memset(out, 0, sizeof(*out));
    out->proto = SESSION_PROTO_SSH;
    snprintf(out->host, sizeof(out->host), "%s", cfg.host);
    out->port = cfg.port;
    snprintf(out->user, sizeof(out->user), "%s", cfg.user);
    /* 当前配置页里的口令一并存入该会话（v2 起每会话独立） */
    snprintf(out->pass, sizeof(out->pass), "%s", cfg.password);
    if ('\0' != cfg.user[0]) {
        snprintf(out->name, sizeof(out->name), "%s@%s", cfg.user, cfg.host);
    } else {
        snprintf(out->name, sizeof(out->name), "%s", cfg.host);
    }

    return 0;
}

/* 会话行点按：口令优先用该会话自己的，没存过才回落到全局 ssh_cfg */
static void term_connect_session(const SESSION_T *s)
{
    SSH_CFG_T cfg;
    char pass[80] = "";
    bool use_key = false;

    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.host, sizeof(cfg.host), "%s", s->host);
    cfg.port = (s->port > 0) ? s->port : 22;
    snprintf(cfg.user, sizeof(cfg.user), "%s", s->user);
    if (0 == session_store_cred_for(s, pass, sizeof(pass), &use_key)) {
        snprintf(cfg.password, sizeof(cfg.password), "%s", pass);
        cfg.use_key = use_key;
    }

    /* 同步回 SET 页输入框，之后点「连接」也是这台的参数 */
    ui_settings_set_target(&cfg);
    term_open(&cfg, (s->name[0] != '\0') ? s->name : s->host);
}

/* 会话行标"当前"：同一时刻只有一条 SSH 连接，按 主机+端口 匹配 */
static bool term_session_active(const SESSION_T *s)
{
    SSH_CLIENT_STATE_E st = ssh_client_state();
    uint16_t port = 0;

    if (NULL == s || SESSION_PROTO_SSH != s->proto || '\0' == s_active_host[0]) {
        return false;
    }
    if (SSH_ST_CONNECTING != st && SSH_ST_HANDSHAKE != st && SSH_ST_AUTH != st &&
        SSH_ST_SHELL != st) {
        return false;
    }
    port = (0 != s->port) ? s->port : 22;

    return (0 == strcmp(s->host, s_active_host)) && (port == s_active_port);
}

static void sessions_cb(lv_event_t *e)
{
    (void)e;

    ui_sessions_show(s_sess);
}

/* ---------- 定时器 ---------- */

static void term_timer_cb(lv_timer_t *t)
{
    uint32_t now = (uint32_t)tal_system_get_millisecond();
    SSH_CLIENT_STATE_E st = SSH_ST_IDLE;

    (void)t;

    if (!s_visible) {
        return;
    }

    /* 脏行渲染：只有 vt 有新内容时才重画，避免每 100 ms 全屏铺点 */
    if (s_buf != NULL && vt_take_update()) {
        vt_render(s_buf, TERM_STRIDE);
        lv_obj_invalidate(s_canvas);
        s_frames++;
    }

    st = ssh_client_state();
    if (SSH_ST_SHELL == st) {
        s_retry_at = 0;
        s_retry_cnt = 0;
        if (!s_shell_resized) {
            s_shell_resized = true;
            if (0 != ssh_client_resize(VT_COLS, VT_ROWS)) {
                PR_ERR("TERM resize %dx%d failed", VT_COLS, VT_ROWS);
            } else {
                PR_NOTICE("TERM shell ready, size %dx%d", VT_COLS, VT_ROWS);
            }
        }
    } else {
        s_shell_resized = false;
        /* 断线自动重连：仅在 TERM 页可见且本次会话由用户发起时生效，3 s 退避 */
        if (s_cfg_ok && (SSH_ST_ERROR == st || SSH_ST_IDLE == st) && 0 == s_retry_at) {
            s_retry_at = now + 3000;
        }
        if (s_cfg_ok && 0 != s_retry_at && now >= s_retry_at) {
            s_retry_at = now + 3000;
            s_retry_cnt++;
            PR_NOTICE("TERM RECONNECT #%d -> %s:%u (%s)", s_retry_cnt, s_cfg.host,
                      (unsigned)s_cfg.port, ssh_client_last_error());
            (void)ssh_client_open(&s_cfg);
        }
    }

    /* 每秒统计一次有效渲染帧数 */
    if (now - s_fps_t0 >= 1000) {
        uint32_t dt = now - s_fps_t0;

        s_fps = (dt == 0) ? 0 : (s_frames * 1000u / dt);
        s_frames = 0;
        s_fps_t0 = now;
    }

    info_refresh();
}

/* ---------- 对外接口 ---------- */

lv_obj_t *ui_term_create(lv_obj_t *page)
{
    s_page = page;
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);

    /* 顶部信息条：ssh 状态 + 连接目标 + CONN 按钮 */
    lv_obj_t *bar = lv_obj_create(s_page);

    lv_obj_remove_style_all(bar);
    lv_obj_set_pos(bar, 0, TERM_INFO_Y);
    lv_obj_set_size(bar, TERM_W, TERM_INFO_H);
    lv_obj_set_style_bg_color(bar, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    s_info_lbl = label_new(bar, "SSH: 空闲 -", &lv_font_cjk_16, UI_COL_TEXT_MID);
    lv_obj_set_pos(s_info_lbl, 4, 0);
    lv_obj_set_width(s_info_lbl, 150);
    /* DOT：目标主机/错误原因超长时按字素截断，不切半个汉字 */
    lv_label_set_long_mode(s_info_lbl, LV_LABEL_LONG_DOT);

    /* 信息条内嵌按钮：高 = TERM_INFO_H 32（信息条 32 高规范内），触控高度
     * 豁免（波 2c 审查口径：信息条 32 高内的按钮不强制 40） */
    btn_new(bar, 158, 0, 72, TERM_INFO_H, "会话", UI_COL_BORDER, sessions_cb);
    btn_new(bar, 236, 0, 80, TERM_INFO_H, "连接", UI_COL_PRIMARY, conn_cb);

    /* canvas：缓冲只分配一次，VT 渲染直接写 uint16 像素 */
    if (NULL == s_buf) {
        s_buf = (uint16_t *)tal_psram_malloc((size_t)TERM_W * TERM_H * 2);
    }
    if (NULL != s_buf) {
        s_canvas = lv_canvas_create(s_page);
        /* LVGL 9 只有 lv_canvas_set_buffer（旧的 set_data 已并入），RGB565 */
        lv_canvas_set_buffer(s_canvas, s_buf, TERM_W, TERM_H, LV_COLOR_FORMAT_RGB565);
        lv_obj_set_pos(s_canvas, 0, TERM_CANVAS_Y);
        lv_obj_set_style_border_width(s_canvas, 0, 0);
        lv_obj_set_style_radius(s_canvas, 0, 0);
        lv_obj_set_style_pad_all(s_canvas, 0, 0);

        vt_init();
        vt_render(s_buf, TERM_STRIDE); /* 先把整屏铺成默认底色，避免花屏 */
        vt_take_update();              /* 初始整屏已画完，清掉“有更新”标志 */
    } else {
        PR_ERR("TERM canvas buffer malloc failed");
    }

    /* 底部特殊键条：9 个 34 px 按钮，间距 1 px，整体居中 */
    int bar_w = TERM_KEY_NUM * TERM_KEY_W + (TERM_KEY_NUM - 1) * TERM_KEY_GAP;
    int start_x = (TERM_W - bar_w) / 2;

    for (int i = 0; i < TERM_KEY_NUM; i++) {
        int x = start_x + i * (TERM_KEY_W + TERM_KEY_GAP);
        lv_obj_t *btn = btn_new(s_page, x, TERM_KEYS_Y + 2, TERM_KEY_W, TERM_KEYS_H - 4,
                                s_key_labels[i],
                                (TERM_KEY_NUM - 1 == i) ? UI_COL_TEAL : UI_COL_CARD,
                                key_bar_cb);

        if (btn != NULL) {
            lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        }
    }

    info_refresh();
    lv_timer_create(term_timer_cb, 100, NULL);

    /* 会话列表覆盖层：复用本页，不新增页签、不改主页布局 */
    {
        static const UI_SESS_CB_T sess_cb = {term_connect_session, term_current_session, NULL,
                                             term_session_active};

        s_sess = ui_sessions_attach(s_page, &sess_cb);
    }

    PR_NOTICE("TERM page: canvas %dx%d, %dx%d cells", TERM_W, TERM_H, VT_COLS, VT_ROWS);

    return s_page;
}

void ui_term_on_show(void)
{
    SSH_CFG_T cfg;

    s_visible = true;
    s_frames = 0;
    s_fps_t0 = (uint32_t)tal_system_get_millisecond();

    /* 信息条直接显示 SET 页里的目标主机，不用等用户点 CONN */
    if (0 == ui_settings_apply_cfg(&cfg)) {
        ui_term_set_conn_text(cfg.host);
    }

    ssh_client_set_data_cb(__on_ssh_data);
    ui_kbd_set_raw_cb(__on_kbd_raw);

    info_refresh();
}

void ui_term_on_hide(void)
{
    s_visible = false;

    ui_sessions_hide(s_sess);
    ssh_client_set_data_cb(NULL);
    ui_kbd_set_raw_cb(NULL);
    ui_kbd_hide();
}

bool ui_term_shell_ready(void)
{
    return (SSH_ST_SHELL == ssh_client_state());
}

uint32_t ui_term_rx_bytes(void)
{
    return ssh_client_rx_bytes();
}

uint32_t ui_term_fps(void)
{
    return s_fps;
}

void ui_term_set_conn_text(const char *text)
{
    if (NULL == text) {
        return;
    }
    snprintf(s_conn_text, sizeof(s_conn_text), "%s", text);
    info_refresh();
}
