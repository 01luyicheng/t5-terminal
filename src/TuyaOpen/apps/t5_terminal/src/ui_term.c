/**
 * @file ui_term.c
 * @brief P4 TERM 页（r3a 页壳化改造）：SSH 数据喂给 VT 缓冲，脏行渲染进 canvas，
 *        双形态（未连接/连接）+ 底部九个特殊键
 *
 * 线程约定：SSH 收包回调只调 vt_feed()（不碰 LVGL）；
 * 渲染和控件操作只在 LVGL 定时器（100 ms）里做。
 *
 * r3a 形态化改造（设计系统 v2 §3.1 页壳 / §会话型 workspace）：
 * - 页壳：ui_ds_page_shell(BACK_LAUNCHER, primary="会话")——标题"SSH 终端"、
 *   返回键（回启动器，连接不断）、页头"会话"打开会话覆盖层（覆盖层改挂页根，
 *   盖住页头）、内容区、底部状态行（页面按状态写：未配置主机/用户名=WARN、
 *   就绪=INFO、已断开=DIM；文案与颜色都没变不重复 set）。
 * - 未连接形态（s_cfg_ok=false）：页壳普通形态，body 里 目标行(12,36,296) 24px
 *   居中"用户名@主机" / 说明行(12,76,296) "端口 <p> · 使用设置页里保存的连接
 *   信息" / "连接"主按钮(12,136) 296x40 / 提示行(12,192,296) 可换行。主机为空
 *   时目标行降级 16px 显示"未配置主机"（cjk_24 动态内容只放数字字母与
 *   @ . : - _，中文字样一律走 16px 常规字体）。
 * - 连接形态（s_cfg_ok=true：发起连接起到点"断开"为止，含连接中/握手/认证/
 *   已连接/出错后自动重连）：ui_ds_page_workspace(true) 沉浸（页头/状态行隐、
 *   body 铺满 412），全部控件收进透明容器 s_conn_box（挂 body (0,0) 320x412、
 *   不可滚不可点）：信息条 (0,0) 320x32 = 状态字 (4,0,184) + "断开"
 *   (228,0,92x32)；canvas (0,34) 320x336；键条 9 键 y=378——容器内几何与
 *   改造前的页布局逐像素一致。未连接形态的四个控件随之隐藏。
 * - 键盘让位（仅连接形态）：软键盘占屏幕 y>=284，页面顶在 y=68 → 键盘顶在
 *   页内 y=216；100 ms 定时器轮询 ui_kbd_is_visible()，弹出时把 s_conn_box
 *   移到 y=216-412=-196（键条贴键盘上沿，canvas 露底部），收起复位。
 *   LVGL9 子件默认裁剪到父件 coords（lv_refr.c refr_obj），负 y 不会画出页外。
 * - "断开"（term_disconnect）：ssh_client_close + s_cfg_ok=false + 清活动目标
 *   + 清终端缓冲清屏重画（照 term_open 切换目标的做法）+ 页壳状态行"已断开"
 *   （DIM，3 s 保持期内不被未连接态常规状态覆盖）；自动重连随 s_cfg_ok=false
 *   自然停止。
 * - conn_cb 补用户名为空拦截：不发起连接、状态行 WARN（同时根治"user 为空时
 *   ssh_client_open 直接失败但 s_cfg_ok 已置真、每 3 s 永久重试"的隐患）。
 * - canvas 40x21 网格渲染（vt.c 链路）、发往远端的键值、软键盘字符回调、
 *   term_open 切换目标逻辑、会话覆盖层行为、断线自动重连条件全部保留。
 */

#include "ui_term.h"
#include "ui_font.h"
#include "ui_text.h"
#include "ui_settings.h"
#include "ui_kbd.h"
#include "ui_sessions.h"
#include "session_store.h"
#include "ui_ds.h" /* M3.3：按钮/状态行组件（含 ui_theme 令牌） */
#include "vt.h"
#include "ssh_client.h"
#include "tal_api.h"

#include <stdio.h>
#include <string.h>

#define TERM_W        320
#define TERM_H        336 /* 波 2b：352→336（=VT_ROWS 21 x 16），信息条让位 12px */
#define TERM_STRIDE   (TERM_W * 2) /* RGB565 每行字节数 */
#define TERM_PAGE_H   412 /* 页容器高：屏幕 [0,68 319,479] */
#define TERM_INFO_Y   0
#define TERM_INFO_H   32 /* 波 2b：20→32（信息条最小 32 高规范） */
#define TERM_CANVAS_Y 34
#define TERM_KEYS_Y   376
#define TERM_KEYS_H   36
#define TERM_KEY_W    34
#define TERM_KEY_GAP  1
/* 键盘让位：软键盘占屏幕 y>=284，页面容器顶在 y=68 → 键盘顶在页内 y=216 */
#define TERM_KBD_TOP     216
#define TERM_KBD_SHIFT_Y (TERM_KBD_TOP - TERM_PAGE_H) /* 键盘弹出时 s_conn_box 让位 y=-196 */

#define TERM_KEY_NUM  9

static lv_obj_t *s_page = NULL;
static ui_ds_page_t *s_pg = NULL;   /* 页壳（r3a） */
static lv_obj_t *s_conn_box = NULL; /* 连接形态容器（r3a，挂 body (0,0) 320x412） */
static lv_obj_t *s_canvas = NULL;
static lv_obj_t *s_info_lbl = NULL;
static lv_obj_t *s_lbl_target = NULL; /* 未连接：目标行 */
static lv_obj_t *s_lbl_desc = NULL;   /* 未连接：说明行 */
static lv_obj_t *s_btn_conn = NULL;   /* 未连接："连接"主按钮 */
static lv_obj_t *s_lbl_hint = NULL;   /* 未连接：提示行 */
static uint16_t *s_buf = NULL;
static UI_SESS_CTX *s_sess = NULL;

static bool s_visible = false;
static bool s_shell_resized = false;
static char s_conn_text[80] = "-";
static bool s_conn_form = false;  /* 当前形态：false=未连接 true=连接（沉浸） */
static bool s_kbd_shift = false;  /* 键盘弹出、s_conn_box 已让位 */

/* 页壳状态行缓存：文案+语义色都没变就不重复 set */
static char s_pstat[96];
static ui_ds_st_t s_pstat_st = UI_DS_ST_INFO;
static bool s_pstat_valid = false;

/* 未连接态文案缓存：目标行/说明行变更才 set（避免 100 ms 轮询无效重绘） */
static char s_tgt_last[128];
static bool s_tgt_valid = false;
static bool s_tgt_big = false; /* 目标行当前是否 24px 标题字体 */
static char s_desc_last[96];
static bool s_desc_valid = false;

/* "已断开"提示保持期：期间未连接态的常规状态行不覆盖它 */
static uint32_t s_status_hold_until = 0;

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

/* ---------- 页壳状态行 ---------- */

static void page_status_set(const char *text, ui_ds_st_t st)
{
    if (NULL == s_pg) {
        return;
    }
    if (s_pstat_valid && s_pstat_st == st && 0 == strcmp(s_pstat, (NULL != text) ? text : "")) {
        return;
    }
    snprintf(s_pstat, sizeof(s_pstat), "%s", (NULL != text) ? text : "");
    s_pstat_st = st;
    s_pstat_valid = true;
    ui_ds_page_status(s_pg, s_pstat, st);
}

/* on_show 复位：状态行已被页壳清空，强制下次重写 */
static void page_status_reset(void)
{
    s_pstat_valid = false;
}

/* ---------- 状态显示 ---------- */

/* M3.3：五态着色收敛为语义枚举（组件内映射令牌，应用不再持色值） */
static ui_ds_st_t state_st(SSH_CLIENT_STATE_E st)
{
    switch (st) {
    case SSH_ST_SHELL:
        return UI_DS_ST_OK; /* 绿：已进 shell */
    case SSH_ST_CONNECTING:
    case SSH_ST_HANDSHAKE:
    case SSH_ST_AUTH:
        return UI_DS_ST_WARN; /* 黄：握手中 */
    case SSH_ST_ERROR:
        return UI_DS_ST_ERR; /* 红：出错 */
    default:
        return UI_DS_ST_INFO; /* 灰：空闲 */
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
        ui_ds_status_line_set(s_info_lbl, s_note, UI_DS_ST_WARN);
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
    ui_ds_status_line_set(s_info_lbl, buf, state_st(ssh_client_state()));
}

/* ---------- 未连接形态刷新 ---------- */

static void idle_refresh(void)
{
    SSH_CFG_T cfg;
    char tgt[128];
    char desc[96];
    uint32_t now = (uint32_t)tal_system_get_millisecond();
    bool have;
    bool no_host;
    bool want_big;
    uint16_t port;

    if (NULL == s_lbl_target || NULL == s_lbl_desc) {
        return;
    }

    have = (0 == ui_settings_apply_cfg(&cfg));
    no_host = (!have || '\0' == cfg.host[0]);
    port = (have && 0 != cfg.port) ? cfg.port : 22;

    /* 目标行：主机非空=24px 居中"用户名@主机"（动态内容只含 ASCII 安全字符）；
     * 主机为空=16px 常规字体"未配置主机"（cjk_24 不放中文字样，字表原因） */
    if (no_host) {
        snprintf(tgt, sizeof(tgt), "未配置主机");
    } else if ('\0' != cfg.user[0]) {
        snprintf(tgt, sizeof(tgt), "%s@%s", cfg.user, cfg.host);
    } else {
        snprintf(tgt, sizeof(tgt), "%s", cfg.host);
    }
    want_big = !no_host;
    if (!s_tgt_valid || s_tgt_big != want_big || 0 != strcmp(s_tgt_last, tgt)) {
        snprintf(s_tgt_last, sizeof(s_tgt_last), "%s", tgt);
        s_tgt_big = want_big;
        s_tgt_valid = true;
        lv_obj_set_style_text_font(s_lbl_target, s_tgt_big ? UI_FONT_TITLE : UI_FONT_BODY, 0);
        lv_label_set_text(s_lbl_target, s_tgt_last);
    }

    /* 说明行：端口与连接信息来源 */
    if (no_host) {
        snprintf(desc, sizeof(desc), "请到设置页填写主机、端口和用户名");
    } else {
        snprintf(desc, sizeof(desc), "端口 %u · 使用设置页里保存的连接信息", (unsigned)port);
    }
    if (!s_desc_valid || 0 != strcmp(s_desc_last, desc)) {
        snprintf(s_desc_last, sizeof(s_desc_last), "%s", desc);
        s_desc_valid = true;
        lv_label_set_text(s_lbl_desc, s_desc_last);
    }

    /* 页壳状态行：断开提示保持期内不覆盖 */
    if ((int32_t)(s_status_hold_until - now) > 0) {
        return;
    }
    if (no_host) {
        page_status_set("未配置主机：请到设置页填写", UI_DS_ST_WARN);
    } else if ('\0' == cfg.user[0]) {
        page_status_set("未配置用户名：请到设置页填写", UI_DS_ST_WARN);
    } else {
        page_status_set("就绪", UI_DS_ST_INFO);
    }
}

/* ---------- 形态切换 ---------- */

/* s_cfg_ok 翻转时调用（100 ms 定时器/on_show）：未连接=页壳普通形态+body 四
 * 控件；连接=页壳沉浸（header/status 隐、body 铺满 412）+s_conn_box 上屏 */
static void form_apply(void)
{
    bool conn = s_cfg_ok;

    if (conn == s_conn_form || NULL == s_conn_box || NULL == s_pg) {
        return;
    }
    s_conn_form = conn;
    if (conn) {
        /* 未连接控件先隐，页壳进沉浸，连接容器上屏（键盘已弹则带着让位） */
        lv_obj_add_flag(s_lbl_target, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lbl_desc, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_conn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lbl_hint, LV_OBJ_FLAG_HIDDEN);
        ui_ds_page_workspace(s_pg, true);
        s_kbd_shift = ui_kbd_is_visible();
        lv_obj_set_pos(s_conn_box, 0, s_kbd_shift ? TERM_KBD_SHIFT_Y : 0);
        lv_obj_remove_flag(s_conn_box, LV_OBJ_FLAG_HIDDEN);
        PR_NOTICE("TERM form -> connect");
    } else {
        /* 连接容器下屏，页壳回普通形态，未连接控件上屏；键盘一并收起 */
        lv_obj_add_flag(s_conn_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_conn_box, 0, 0);
        s_kbd_shift = false;
        if (ui_kbd_is_visible()) {
            ui_kbd_hide();
        }
        ui_ds_page_workspace(s_pg, false);
        lv_obj_remove_flag(s_lbl_target, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_lbl_desc, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_conn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_lbl_hint, LV_OBJ_FLAG_HIDDEN);
        PR_NOTICE("TERM form -> idle");
    }
}

/* 键盘让位轮询（仅连接形态调用）：键盘顶在页内 y=216，弹出时容器上移到
 * y=-196（键条贴键盘上沿，canvas 露底部），收起复位 */
static void kbd_shift_sync(void)
{
    bool kbd = ui_kbd_is_visible();

    if (kbd == s_kbd_shift || NULL == s_conn_box) {
        return;
    }
    s_kbd_shift = kbd;
    lv_obj_set_pos(s_conn_box, 0, kbd ? TERM_KBD_SHIFT_Y : 0);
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

static void key_bar_cb(void *ud)
{
    int idx = (int)(intptr_t)ud;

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

static void conn_cb(void *ud)
{
    SSH_CFG_T cfg;

    (void)ud;

    if (0 != ui_settings_apply_cfg(&cfg) || cfg.host[0] == '\0') {
        ui_term_set_conn_text("未配置");
        s_status_hold_until = 0;
        page_status_set("未配置主机：请到设置页填写", UI_DS_ST_WARN);
        PR_ERR("TERM CONN: no ssh host in SET page");
        return;
    }
    /* r3a：用户名为空也不发起连接（否则 ssh_client_open 报错但 s_cfg_ok 已真，
     * 触发每 3 s 永久重试失败的隐患） */
    if (cfg.user[0] == '\0') {
        s_status_hold_until = 0;
        page_status_set("未配置用户名：请到设置页填写", UI_DS_ST_WARN);
        PR_ERR("TERM CONN: no ssh user in SET page");
        return;
    }
    s_status_hold_until = 0;
    term_open(&cfg, cfg.host);
}

/* 用户主动断开（连接形态信息条"断开"）：断链并退回未连接形态（形态切换由
 * 100 ms 定时器按 s_cfg_ok 翻转执行）；清掉活动目标后自动重连自然停止 */
static void term_disconnect(void)
{
    SSH_CLIENT_STATE_E st = ssh_client_state();

    if (SSH_ST_IDLE != st && '\0' != s_active_host[0]) {
        PR_NOTICE("TERM DISC: user close %s:%u (state %d)", s_active_host, (unsigned)s_active_port,
                  (int)st);
    }
    ssh_client_close();
    s_cfg_ok = false;
    s_retry_at = 0;
    s_retry_cnt = 0;
    s_active_host[0] = '\0';
    s_active_port = 0;
    ui_term_set_conn_text("-");

    /* 清终端缓冲并清屏重画（照 term_open 切换目标时的做法） */
    vt_reset();
    if (NULL != s_buf) {
        vt_render(s_buf, TERM_STRIDE);
        vt_take_update();
        lv_obj_invalidate(s_canvas);
    }

    /* 页壳状态行"已断开"：3 s 保持期内不被未连接态常规状态覆盖 */
    s_status_hold_until = (uint32_t)tal_system_get_millisecond() + 3000;
    page_status_set("已断开", UI_DS_ST_DIM);
}

static void disconnect_cb(void *ud)
{
    (void)ud;
    term_disconnect();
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

/* 页头主操作"会话"：打开会话覆盖层（原信息条"会话"钮迁此，逻辑不变） */
static void sessions_open(void)
{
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

    /* 形态切换：s_cfg_ok 与上次比较，翻转即切（含 on_show 错过的变化） */
    if (s_cfg_ok != s_conn_form) {
        form_apply();
    }

    /* 键盘让位轮询：只在连接形态生效 */
    if (s_conn_form) {
        kbd_shift_sync();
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

    /* 未连接形态：目标/说明行与页壳状态行按设置页当前值刷新 */
    if (!s_conn_form) {
        idle_refresh();
    }
}

/* ---------- 对外接口 ---------- */

lv_obj_t *ui_term_create(lv_obj_t *page)
{
    ui_ds_page_cfg_t page_cfg = {0};
    lv_obj_t *body = NULL;
    lv_obj_t *bar = NULL;

    if (NULL != s_pg) {
        return s_page; /* 已建（常驻页只建一次） */
    }

    s_page = page;
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);

    /* 页壳：标题"SSH 终端"/返回键（BACK_LAUNCHER，常驻页回启动器、连接不断）/
     * 页头主操作"会话"/内容区/底部状态行全部组件拥有；status0 留空，状态行
     * 由页面按形态与连接信息状态写 */
    page_cfg.title = "SSH 终端";
    page_cfg.back = UI_DS_BACK_LAUNCHER;
    page_cfg.primary_text = "会话";
    page_cfg.primary_cb = sessions_open;
    page_cfg.status0 = "";
    s_pg = ui_ds_page_shell(page, &page_cfg);
    body = ui_ds_page_body(s_pg);

    /* 连接形态容器：先临时进沉浸形态（body 铺满 412）再建，避免组件越界自检
     * 把 412 高容器当越界误报；建完退回普通形态并整体隐藏，进入连接形态
     * （form_apply）时再上屏。容器内几何与改造前的页布局逐像素一致 */
    ui_ds_page_workspace(s_pg, true);

    s_conn_box = lv_obj_create(body);
    lv_obj_remove_style_all(s_conn_box);
    lv_obj_set_pos(s_conn_box, 0, 0);
    lv_obj_set_size(s_conn_box, TERM_W, TERM_PAGE_H);
    lv_obj_remove_flag(s_conn_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_conn_box, LV_OBJ_FLAG_CLICKABLE); /* 透明容器自身不可点 */

    /* 顶部信息条：ssh 状态 + "断开"（原"会话/连接"上移页头/未连接 body，撤除） */
    bar = lv_obj_create(s_conn_box);
    lv_obj_remove_style_all(bar);
    lv_obj_set_pos(bar, 0, TERM_INFO_Y);
    lv_obj_set_size(bar, TERM_W, TERM_INFO_H);
    lv_obj_set_style_bg_color(bar, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    /* 状态行：语义色五态 + DOT 截断（组件内建）；状态字加宽 150→184（右让"断开"） */
    s_info_lbl = ui_ds_status_line(bar, 4, 0, 184, "SSH: 空闲 -", UI_DS_ST_INFO);

    /* 信息条内嵌按钮：高 = TERM_INFO_H 32（32 高信息条内按钮豁免口径，
     * 见 ui_ds.h ui_ds_btn_bar_at 注释） */
    ui_ds_btn_bar_at(bar, 228, 0, 92, TERM_INFO_H, "断开", UI_DS_BTN_SECONDARY, disconnect_cb);

    /* canvas：缓冲只分配一次，VT 渲染直接写 uint16 像素 */
    if (NULL == s_buf) {
        s_buf = (uint16_t *)tal_psram_malloc((size_t)TERM_W * TERM_H * 2);
    }
    if (NULL != s_buf) {
        s_canvas = lv_canvas_create(s_conn_box);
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

    /* 底部特殊键条：9 个 34 px 键帽（32 高键条豁免口径，见 ui_ds.h），间距
     * 1 px，整体居中；键帽=CARD、KBD 开关=TEAL（原字面量同值收编） */
    int bar_w = TERM_KEY_NUM * TERM_KEY_W + (TERM_KEY_NUM - 1) * TERM_KEY_GAP;
    int start_x = (TERM_W - bar_w) / 2;

    for (int i = 0; i < TERM_KEY_NUM; i++) {
        int x = start_x + i * (TERM_KEY_W + TERM_KEY_GAP);
        lv_obj_t *btn = ui_ds_btn_bar_at(s_conn_box, x, TERM_KEYS_Y + 2, TERM_KEY_W,
                                         TERM_KEYS_H - 4, s_key_labels[i],
                                         (TERM_KEY_NUM - 1 == i) ? UI_DS_BTN_TEAL : UI_DS_BTN_CARD,
                                         key_bar_cb);

        if (btn != NULL) {
            lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        }
    }

    /* 建完退回普通形态，连接容器整体隐藏待命 */
    ui_ds_page_workspace(s_pg, false);
    lv_obj_add_flag(s_conn_box, LV_OBJ_FLAG_HIDDEN);

    /* ---- 未连接形态（body 普通形态 320x332，屏幕 y=112 起，坐标相对 body）---- */

    /* 目标行 (12,36,296)：24px 标题字体水平居中"用户名@主机"（动态内容只含
     * 数字字母与 @ . : - _）；主机为空降级 16px"未配置主机"（见 idle_refresh） */
    s_lbl_target = lv_label_create(body);
    lv_label_set_text(s_lbl_target, "");
    lv_obj_set_pos(s_lbl_target, 12, 36);
    lv_obj_set_width(s_lbl_target, 296);
    lv_label_set_long_mode(s_lbl_target, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_lbl_target, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_lbl_target, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_set_style_text_font(s_lbl_target, UI_FONT_TITLE, 0);
    lv_obj_remove_flag(s_lbl_target, LV_OBJ_FLAG_CLICKABLE);

    /* 说明行 (12,76,296)：居中二级字色（UI_DS_ST_INFO=TEXT_MID） */
    s_lbl_desc = ui_ds_status_line(body, 12, 76, 296, "", UI_DS_ST_INFO);
    lv_obj_set_style_text_align(s_lbl_desc, LV_TEXT_ALIGN_CENTER, 0);

    /* "连接"主按钮 (12,136) 296x40：执行 conn_cb（原信息条"连接"迁此） */
    s_btn_conn = ui_ds_btn_at(body, 12, 136, 296, "连接", UI_DS_BTN_PRIMARY, conn_cb);

    /* 提示 (12,192,296)：三级字色，允许自动换行 */
    s_lbl_hint = ui_ds_status_line(body, 12, 192, 296,
                                   "连上后进入全屏终端，按键发往远端；要换主机先断开",
                                   UI_DS_ST_DIM);
    lv_label_set_long_mode(s_lbl_hint, LV_LABEL_LONG_WRAP);

    info_refresh();
    lv_timer_create(term_timer_cb, 100, NULL);

    /* 会话列表覆盖层：改挂页壳页根（320x412，盖住页头/状态行/body），行为不变 */
    {
        static const UI_SESS_CB_T sess_cb = {term_connect_session, term_current_session, NULL,
                                             term_session_active};

        s_sess = ui_sessions_attach(ui_ds_page_root(s_pg), &sess_cb);
    }

    PR_NOTICE("TERM page: shell+forms ready, canvas %dx%d, %dx%d cells", TERM_W, TERM_H, VT_COLS,
              VT_ROWS);

    return s_page;
}

void ui_term_on_show(void)
{
    SSH_CFG_T cfg;

    s_visible = true;
    s_frames = 0;
    s_fps_t0 = (uint32_t)tal_system_get_millisecond();

    /* 信息条直接显示 SET 页里的目标主机，不用等用户点连接 */
    if (0 == ui_settings_apply_cfg(&cfg)) {
        ui_term_set_conn_text(cfg.host);
    }

    ssh_client_set_data_cb(__on_ssh_data);
    ui_kbd_set_raw_cb(__on_kbd_raw);

    /* 页壳生命周期：状态行复位后按当前形态立即同步一次（离开页面连接不断，
     * 回来还是连接形态）；键盘让位与未连接文案一并刷 */
    ui_ds_page_on_show(s_pg);
    s_status_hold_until = 0;
    page_status_reset();
    form_apply();
    kbd_shift_sync();
    idle_refresh();
    info_refresh();
}

void ui_term_on_hide(void)
{
    s_visible = false;

    ui_sessions_hide(s_sess);
    ssh_client_set_data_cb(NULL);
    ui_kbd_set_raw_cb(NULL);
    ui_kbd_hide();
    ui_ds_page_on_hide(s_pg); /* 页壳统一收尾：清状态行/关弹窗/解绑键盘 */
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
