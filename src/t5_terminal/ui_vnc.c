/**
 * @file ui_vnc.c
 * @brief P5 VNC 页：远端画面 + 触屏指针 + 软键盘转发 + 配置覆盖层
 *
 * 线程约定：网络线程只写 PSRAM 帧缓冲；LVGL 定时器里 take_frame 拷进 canvas。
 */

#include "ui_vnc.h"
#include "ui_font.h"
#include "ui_text.h"
#include "ui_kbd.h"
#include "ui_sessions.h"
#include "session_store.h"
#include "ui_theme.h" /* 波 2b：设计令牌（按下态/圆角/信息条 32 高规范） */
#include "vnc_client.h"

#include "tal_api.h"
#include "tal_kv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VNC_W        320
#define VNC_H        334 /* 波 2b：352→334，信息条让位 12px（34+334=368，键条 376） */
#define INFO_H       32  /* 波 2b：20→32（信息条最小 32 高规范） */
#define CANVAS_Y     34
#define KEYS_Y       376
#define KEYS_H       36
#define KEY_W        34
#define KEY_GAP      1
#define KEY_NUM      9
#define PANEL_H      412

#define KV_HOST      "vnc_host"
#define KV_PASS      "vnc_pass"
#define KV_PROTO     "vnc_proto"

/* X11 keysym */
#define KS_TAB       0xff09
#define KS_ESC       0xff1b
#define KS_BACKSPACE 0xff08
#define KS_ENTER     0xff0d
#define KS_LEFT      0xff51
#define KS_UP        0xff52
#define KS_DOWN      0xff53
#define KS_RIGHT     0xff54
#define KS_CTRL_L    0xffe3

/* 触摸手势：长按 ≥600 ms 发右键；移动超过 8 px 视为拖动，不再触发右键 */
#define VNC_LONG_PRESS_MS 600
#define VNC_DRAG_SLOP_PX  8
#define RFB_BTN_LEFT      1
#define RFB_BTN_RIGHT     4

static lv_obj_t *s_page = NULL;
static lv_obj_t *s_canvas = NULL;
static lv_obj_t *s_info = NULL;
static lv_obj_t *s_hint = NULL;
static lv_obj_t *s_overlay = NULL;
static lv_obj_t *s_ta_host = NULL;
static lv_obj_t *s_ta_pass = NULL;
static lv_obj_t *s_lbl_pass = NULL;
static uint16_t *s_buf = NULL;
static UI_SESS_CTX *s_sess = NULL;

static bool s_visible = false;
static char s_host[64] = "";
static char s_pass[32] = "";
/* 页面目标协议：VNC 或 RDP（RDP 经 xrdp 的 VNC 后端接入，客户端仍是 RFB） */
static uint8_t s_proto = SESSION_PROTO_VNC;
static lv_obj_t *s_proto_btn = NULL;

static uint32_t s_fps = 0;
static uint32_t s_fps_cnt = 0;
static uint32_t s_kbs = 0;
static uint32_t s_rx_last = 0;
static uint32_t s_rx_logged = 0;

/* 触摸状态机（画布只有一个手指，单组全局状态足够） */
static bool s_touch_down = false;
static bool s_long_fired = false;
static bool s_dragging = false;
static uint32_t s_touch_t0 = 0;
static lv_point_t s_touch_p0;

/* 波 2b 字表结论：lv_font_cjk_16 的 --symbols 不含 U+2190~2193（←↑↓→），
 * 保留 ASCII 代符 "< ^ v >"（与 ui_term.c 同口径）。 */
static const char *s_key_labels[KEY_NUM] = {"^C", "^D", "ESC", "TAB", "<", "^", "v", ">", "KBD"};

static void info_refresh(void);
static void __on_kbd_raw(uint8_t ch);

/* ---------- 小工具 ---------- */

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

    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, UI_RADIUS, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);

    lv_obj_t *lbl = label_new(btn, text, &lv_font_cjk_16, 0xffffff);

    lv_obj_center(lbl);
    if (cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }

    return btn;
}

static lv_obj_t *textarea_new(lv_obj_t *parent, int x, int y, int w, int h, const char *text)
{
    lv_obj_t *ta = lv_textarea_create(parent);

    lv_obj_set_pos(ta, x, y);
    lv_obj_set_size(ta, w, h);
    lv_obj_set_style_bg_color(ta, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(ta, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(UI_COL_PRIMARY), 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_radius(ta, 6, 0);
    lv_obj_set_style_pad_all(ta, 6, 0);
    lv_obj_set_style_text_font(ta, &lv_font_cjk_16, 0);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_text(ta, text ? text : "");

    return ta;
}

/* 密码状态行：只显示是否已设置，绝不回显口令本身 */
static void __refresh_pass_label(void)
{
    if (NULL == s_lbl_pass) {
        return;
    }
    lv_label_set_text(s_lbl_pass,
                      ('\0' != s_pass[0]) ? "VNC 密码：已设置（点按重设）" : "VNC 密码：未设置");
}

/* ---------- KV 配置 ---------- */

static int __kv_read(const char *key, char *out, uint32_t len)
{
    uint8_t *val = NULL;
    size_t n = 0;
    int rt;

    if (NULL == out || len < 2) {
        return -1;
    }
    rt = tal_kv_get(key, &val, &n);
    if (0 != rt || NULL == val) {
        out[0] = '\0';
        return -1;
    }

    snprintf(out, len, "%s", (const char *)val);
    tal_kv_free(val);

    return 0;
}

static void __kv_write(const char *key, const char *val)
{
    (void)tal_kv_set(key, (const uint8_t *)val, (uint32_t)strlen(val));
}

static void __load_cfg(void)
{
    char proto[8] = "";

    (void)__kv_read(KV_HOST, s_host, sizeof(s_host));
    (void)__kv_read(KV_PASS, s_pass, sizeof(s_pass));
    (void)__kv_read(KV_PROTO, proto, sizeof(proto));
    s_proto = (0 == strcmp(proto, "rdp")) ? SESSION_PROTO_RDP : SESSION_PROTO_VNC;
}

static void __save_cfg(void)
{
    if (NULL != s_ta_host) {
        snprintf(s_host, sizeof(s_host), "%s", lv_textarea_get_text(s_ta_host));
    }
    if (NULL != s_ta_pass) {
        const char *txt = lv_textarea_get_text(s_ta_pass);

        /* 波 2b 防偷窥：口令不回填输入框，空框 = 保持原口令不变；
         * 更换口令直接输入新值（清空口令的场景用"重设后不保存"走会话记录） */
        if ('\0' != txt[0]) {
            snprintf(s_pass, sizeof(s_pass), "%s", txt);
        }
    }
    __kv_write(KV_HOST, s_host);
    __kv_write(KV_PASS, s_pass);
    __kv_write(KV_PROTO, (SESSION_PROTO_RDP == s_proto) ? "rdp" : "vnc");
    PR_NOTICE("VNC cfg saved: proto=%s host=%s pass=%s",
              (SESSION_PROTO_RDP == s_proto) ? "RDP(vnc-backend)" : "VNC", s_host,
              ('\0' != s_pass[0]) ? "(set)" : "(none)");
    __refresh_pass_label();
}

/* "host:port" -> cfg */
static int __parse_target(const char *text, VNC_CFG_T *cfg)
{
    char tmp[64];
    char *colon;
    uint16_t port = 0;

    if (NULL == text || '\0' == text[0]) {
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%s", text);
    colon = strrchr(tmp, ':');
    if (NULL != colon && colon != tmp) {
        char *end = NULL;

        port = (uint16_t)strtoul(colon + 1, &end, 10);
        if (NULL == end || '\0' != *end || 0 == port || port > 65535) {
            return -1;
        }
        *colon = '\0';
    }
    if ('\0' == tmp[0]) {
        return -1;
    }

    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->host, sizeof(cfg->host), "%s", tmp);
    cfg->port = port;
    cfg->dst_w = VNC_W;
    cfg->dst_h = VNC_H;
    cfg->shared = true;

    return 0;
}

static int __connect_host(const char *host, const char *pass)
{
    VNC_CFG_T cfg;

    if (0 != __parse_target(host, &cfg)) {
        PR_ERR("VNC target invalid: %s", host ? host : "-");
        return -1;
    }
    snprintf(cfg.password, sizeof(cfg.password), "%s", pass ? pass : "");

    return vnc_client_open(&cfg);
}

/* ---------- 会话列表 ---------- */

/* 把当前 VNC 目标转成一条会话 */
static int vnc_current_session(SESSION_T *out)
{
    VNC_CFG_T cfg;

    if (NULL == out || 0 != __parse_target(s_host, &cfg)) {
        return -1;
    }

    memset(out, 0, sizeof(*out));
    out->proto = s_proto;
    snprintf(out->host, sizeof(out->host), "%s", cfg.host);
    out->port = (0 != cfg.port) ? cfg.port : 5900;
    snprintf(out->name, sizeof(out->name), "%s", cfg.host);
    /* 当前页上的口令一并存入该会话（v2 起每会话独立） */
    snprintf(out->pass, sizeof(out->pass), "%s", s_pass);

    return 0;
}

/* 会话行点按：口令优先用该会话自己的，没存过才回落到全局 vnc_pass */
static void vnc_connect_session(const SESSION_T *s)
{
    char pass[32] = "";
    uint16_t port = (s->port > 0) ? s->port : 5900;
    char target[80];

    (void)session_store_cred_for(s, pass, sizeof(pass), NULL);
    snprintf(target, sizeof(target), "%s:%u", s->host, (unsigned)port);
    snprintf(s_host, sizeof(s_host), "%s", target);
    snprintf(s_pass, sizeof(s_pass), "%s", pass);
    /* 点 RDP 会话时页面跟随该会话的协议标识，信息条据此显示"非原生 RDP" */
    s_proto = (SESSION_PROTO_RDP == s->proto) ? SESSION_PROTO_RDP : SESSION_PROTO_VNC;

    /* 只记住目标；口令留在会话记录里，不再复制一份到全局 vnc_pass */
    __kv_write(KV_HOST, s_host);

    (void)__connect_host(s_host, s_pass);
    info_refresh();
}

static void sessions_cb(lv_event_t *e)
{
    (void)e;

    ui_sessions_show(s_sess);
}

/* ---------- 信息条 ---------- */

static void info_refresh(void)
{
    VNC_STATE_E st = vnc_client_state();
    char buf[128];
    uint32_t color = 0x94a3b8;

    switch (st) {
    case VNC_ST_READY:
        color = 0x4ade80;
        break;
    case VNC_ST_CONNECTING:
    case VNC_ST_HANDSHAKE:
    case VNC_ST_RETRYING:
        color = 0xfbbf24;
        break;
    case VNC_ST_ERROR:
        color = 0xf87171;
        break;
    default:
        color = 0x94a3b8;
        break;
    }

    if (VNC_ST_ERROR == st && '\0' != vnc_client_last_error()[0]) {
        snprintf(buf, sizeof(buf), "VNC 错误: %s", ui_text_err(vnc_client_last_error()));
    } else if (VNC_ST_READY == st) {
        snprintf(buf, sizeof(buf), "VNC 已连接 %ux%u %ufps %ukB/s", vnc_client_remote_w(),
                 vnc_client_remote_h(), (unsigned)s_fps, (unsigned)s_kbs);
    } else if (VNC_ST_RETRYING == st) {
        snprintf(buf, sizeof(buf), "VNC 重试中 %u/3 %s", (unsigned)vnc_client_retry_count(), s_host);
    } else if (VNC_ST_CONNECTING == st || VNC_ST_HANDSHAKE == st) {
        snprintf(buf, sizeof(buf), "VNC %s %s", ui_text_vnc_state(vnc_client_state_text()), s_host);
    } else if ('\0' != vnc_client_notice()[0]) {
        snprintf(buf, sizeof(buf), "VNC 已断开：%s", vnc_client_notice());
    } else {
        snprintf(buf, sizeof(buf), "VNC 空闲 %s", s_host);
    }

    if (NULL != s_info) {
        if (SESSION_PROTO_RDP == s_proto && VNC_ST_ERROR != st) {
            char rbuf[160];

            snprintf(rbuf, sizeof(rbuf), "RDP/VNC 后端: %s", buf);
            lv_label_set_text(s_info, rbuf);
        } else {
            lv_label_set_text(s_info, buf);
        }
        lv_obj_set_style_text_color(s_info, lv_color_hex(color), 0);
    }
    if (NULL != s_hint) {
        if (VNC_ST_READY == st) {
            lv_obj_add_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
        } else {
            char hb[96];

            if (VNC_ST_ERROR == st) {
                snprintf(hb, sizeof(hb), "错误: %s", ui_text_err(vnc_client_last_error()));
            } else if (VNC_ST_RETRYING == st) {
                snprintf(hb, sizeof(hb), "连接中断，自动重试 %u/3 …",
                         (unsigned)vnc_client_retry_count());
            } else if (VNC_ST_CONNECTING == st || VNC_ST_HANDSHAKE == st) {
                snprintf(hb, sizeof(hb), "正在连接 %s …", s_host);
            } else if ('\0' != vnc_client_notice()[0]) {
                snprintf(hb, sizeof(hb), "%s，点「连接」重试", vnc_client_notice());
            } else {
                snprintf(hb, sizeof(hb), "点「连接」后，触摸和按键发往远端");
            }
            lv_label_set_text(s_hint, hb);
            lv_obj_remove_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ---------- 事件 ---------- */

static void conn_cb(lv_event_t *e)
{
    VNC_STATE_E st = vnc_client_state();

    (void)e;

    if (VNC_ST_READY == st || VNC_ST_CONNECTING == st || VNC_ST_HANDSHAKE == st ||
        VNC_ST_RETRYING == st) {
        PR_NOTICE("VNC user disconnect");
        vnc_client_close();
    } else {
        int rt = __connect_host(s_host, s_pass);

        PR_NOTICE("VNC user connect %s -> %d", s_host, rt);
    }
    info_refresh();
}

static void cfg_open_cb(lv_event_t *e)
{
    (void)e;

    if (NULL == s_overlay) {
        return;
    }
    if (NULL != s_ta_host) {
        lv_textarea_set_text(s_ta_host, s_host);
    }
    if (NULL != s_ta_pass) {
        /* 波 2b 防偷窥（shoulder surfing）：口令不回填，只以 placeholder 提示
         * 是否已设置——连圆点长度都不泄露 */
        lv_textarea_set_text(s_ta_pass, "");
        lv_textarea_set_placeholder_text(s_ta_pass, ('\0' != s_pass[0]) ? "已设置" : "未设置");
    }
    /* 编辑配置时按键要进文本框，不能再转发给远端 */
    ui_kbd_set_raw_cb(NULL);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_overlay);
}

static void cfg_close_cb(lv_event_t *e)
{
    (void)e;

    __save_cfg();
    if (NULL != s_overlay) {
        lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    }
    /* 关闭配置面板后恢复键盘转发，否则软键盘对远端失灵 */
    if (s_visible) {
        ui_kbd_set_raw_cb(__on_kbd_raw);
    }
    ui_kbd_hide();
    info_refresh();
}

static void __proto_btn_sync(void)
{
    lv_obj_t *lbl = NULL;

    if (NULL == s_proto_btn) {
        return;
    }
    lbl = lv_obj_get_child(s_proto_btn, 0);
    if (NULL == lbl) {
        return;
    }
    lv_label_set_text(lbl, (SESSION_PROTO_RDP == s_proto) ? "协议：RDP（xrdp 的 VNC 后端）"
                                                           : "协议：VNC（原生 RFB）");
    /* RDP=紫（UI_COL_PURPLE，远程协议族与 SSH/AI 同标识）/VNC=深青（次操作） */
    lv_obj_set_style_bg_color(s_proto_btn,
                              lv_color_hex((SESSION_PROTO_RDP == s_proto) ? UI_COL_PURPLE : UI_COL_TEAL), 0);
}

static void proto_cb(lv_event_t *e)
{
    (void)e;

    s_proto = (SESSION_PROTO_RDP == s_proto) ? SESSION_PROTO_VNC : SESSION_PROTO_RDP;
    __kv_write(KV_PROTO, (SESSION_PROTO_RDP == s_proto) ? "rdp" : "vnc");
    __proto_btn_sync();
    PR_NOTICE("VNC page proto -> %s", (SESSION_PROTO_RDP == s_proto) ? "RDP(vnc backend)" : "VNC");
}

static void cfg_save_conn_cb(lv_event_t *e)
{
    (void)e;

    __save_cfg();
    if (NULL != s_overlay) {
        lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_visible) {
        ui_kbd_set_raw_cb(__on_kbd_raw);
    }
    ui_kbd_hide();
    (void)__connect_host(s_host, s_pass);
    info_refresh();
}

/* 会话覆盖层里的"配置"按钮：无事件参数版本 */
static void sess_open_cfg(void)
{
    cfg_open_cb(NULL);
}

static void ta_focus_cb(lv_event_t *e)
{
    lv_obj_t *ta = (lv_obj_t *)lv_event_get_target(e);

    ui_kbd_bind(ta);
}

/* 触屏 -> RFB PointerEvent：按下左键、拖动保持左键、长按 600 ms 发右键 */
static void canvas_touch_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    lv_point_t p;
    lv_area_t a;
    int dx = 0;
    int dy = 0;

    if (NULL == indev || NULL == s_canvas) {
        return;
    }
    if (VNC_ST_READY != vnc_client_state()) {
        /* 断线/重连期间复位手势状态，避免残留"按下" */
        s_touch_down = false;
        s_long_fired = false;
        s_dragging = false;
        return;
    }

    lv_indev_get_point(indev, &p);
    lv_obj_get_coords(s_canvas, &a);
    dx = p.x - a.x1;
    dy = p.y - a.y1;

    if (LV_EVENT_PRESSED == code) {
        s_touch_down = true;
        s_long_fired = false;
        s_dragging = false;
        s_touch_t0 = (uint32_t)tal_system_get_millisecond();
        s_touch_p0 = p;
        (void)vnc_client_pointer(RFB_BTN_LEFT, dx, dy);
        return;
    }

    if (LV_EVENT_PRESSING == code) {
        if (!s_touch_down) {
            return;
        }
        if (!s_dragging) {
            int mx = p.x - s_touch_p0.x;
            int my = p.y - s_touch_p0.y;

            mx = (mx < 0) ? -mx : mx;
            my = (my < 0) ? -my : my;
            if (mx > VNC_DRAG_SLOP_PX || my > VNC_DRAG_SLOP_PX) {
                s_dragging = true;
            }
        }

        if (!s_dragging && !s_long_fired &&
            (uint32_t)tal_system_get_millisecond() - s_touch_t0 >= VNC_LONG_PRESS_MS) {
            /* 长按：先松左键，再右键按下+抬起；之后这次触摸不再发左键事件 */
            (void)vnc_client_pointer(0, dx, dy);
            (void)vnc_client_pointer(RFB_BTN_RIGHT, dx, dy);
            (void)vnc_client_pointer(0, dx, dy);
            s_long_fired = true;
            PR_NOTICE("VNC gesture: long press -> right click (%d,%d)", dx, dy);
        } else if (!s_long_fired) {
            (void)vnc_client_pointer(RFB_BTN_LEFT, dx, dy);
        }
        return;
    }

    /* RELEASED / PRESS_LOST：收尾 */
    if (s_touch_down) {
        if (!s_long_fired) {
            (void)vnc_client_pointer(0, dx, dy);
        }
        s_touch_down = false;
        s_long_fired = false;
        s_dragging = false;
    }
}

/* 软键盘 -> RFB KeyEvent */
static void __on_kbd_raw(uint8_t ch)
{
    uint32_t ks = 0;

    if ('\r' == ch || '\n' == ch) {
        ks = KS_ENTER;
    } else if (0x7f == ch) {
        ks = KS_BACKSPACE;
    } else if ('\t' == ch) {
        ks = KS_TAB;
    } else if (0x1b == ch) {
        ks = KS_ESC;
    } else if (ch >= 0x20 && ch <= 0x7e) {
        ks = ch;
    }
    if (0 == ks || VNC_ST_READY != vnc_client_state()) {
        return;
    }
    (void)vnc_client_key(ks, true);
    (void)vnc_client_key(ks, false);
}

static void key_tap(uint32_t ks)
{
    (void)vnc_client_key(ks, true);
    (void)vnc_client_key(ks, false);
}

static void key_ctrl(uint32_t ks)
{
    (void)vnc_client_key(KS_CTRL_L, true);
    key_tap(ks);
    (void)vnc_client_key(KS_CTRL_L, false);
}

static void key_bar_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    if (idx < 0 || idx >= KEY_NUM) {
        return;
    }

    switch (idx) {
    case 0:
        key_ctrl('c');
        break;
    case 1:
        key_ctrl('d');
        break;
    case 2:
        key_tap(KS_ESC);
        break;
    case 3:
        key_tap(KS_TAB);
        break;
    case 4:
        key_tap(KS_LEFT);
        break;
    case 5:
        key_tap(KS_UP);
        break;
    case 6:
        key_tap(KS_DOWN);
        break;
    case 7:
        key_tap(KS_RIGHT);
        break;
    default:
        if (ui_kbd_is_visible()) {
            ui_kbd_hide();
        } else {
            ui_kbd_show();
        }
        break;
    }
}

/* ---------- 页面 ---------- */

static void timer_cb(lv_timer_t *t)
{
    static uint32_t tick = 0;

    (void)t;

    tick++;

    if (s_visible && NULL != s_buf && NULL != s_canvas) {
        if (vnc_client_take_frame(s_buf)) {
            lv_obj_invalidate(s_canvas);
            s_fps_cnt++;
        }
    }

    if (0 == tick % 20) {
        s_fps = s_fps_cnt;
        s_fps_cnt = 0;
        {
            uint32_t rx = vnc_client_rx_bytes();

            s_kbs = (rx - s_rx_last) / 1024;
            s_rx_last = rx;
        }
        info_refresh();
    }

    /* 每 5 s 打一条性能快照，便于不看屏幕也能判断链路是否顺畅；
     * 空闲（无新流量、无新帧）时不打，避免交付固件日志刷屏 */
    if (0 == tick % 100) {
        uint32_t rx_now = vnc_client_rx_bytes();

        if (rx_now != s_rx_logged || s_fps > 0) {
            s_rx_logged = rx_now;
            PR_NOTICE("VNC perf: %u fps, %u kB/s, frames=%u, rx=%u kB", (unsigned)s_fps,
                      (unsigned)s_kbs, (unsigned)vnc_client_frames(), (unsigned)(rx_now / 1024));
        }
    }
}

static void build_overlay(lv_obj_t *page)
{
    lv_obj_t *ov = lv_obj_create(page);

    lv_obj_remove_style_all(ov);
    lv_obj_set_size(ov, 320, PANEL_H);
    lv_obj_set_pos(ov, 0, 0);
    lv_obj_set_style_bg_color(ov, lv_color_hex(0x0f172a), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(ov, lv_color_hex(UI_COL_PRIMARY), 0);
    lv_obj_set_style_border_width(ov, 1, 0);
    lv_obj_set_style_pad_all(ov, 8, 0);
    lv_obj_remove_flag(ov, LV_OBJ_FLAG_SCROLLABLE);

    label_new(ov, "VNC 配置", &lv_font_cjk_16, 0x7dd3fc);

    lv_obj_t *l1 = label_new(ov, "HOST[:端口] 例 192.0.2.3:5900", &lv_font_cjk_16, 0x94a3b8);
    lv_obj_set_pos(l1, 0, 36);

    s_ta_host = textarea_new(ov, 0, 56, 296, 40, s_host);
    lv_obj_add_event_cb(s_ta_host, ta_focus_cb, LV_EVENT_FOCUSED, NULL);

    s_lbl_pass = label_new(ov,
                           ('\0' != s_pass[0]) ? "VNC 密码：已设置（点按重设）" : "VNC 密码：未设置",
                           &lv_font_cjk_16, 0x94a3b8);
    lv_obj_set_pos(s_lbl_pass, 0, 100);

    s_ta_pass = textarea_new(ov, 0, 120, 296, 40, "");
    lv_textarea_set_password_mode(s_ta_pass, true);
    /* 波 2b 防偷窥：建面板就不回填口令，placeholder 只提示"已设置/未设置" */
    lv_textarea_set_placeholder_text(s_ta_pass, ('\0' != s_pass[0]) ? "已设置" : "未设置");
    lv_obj_add_event_cb(s_ta_pass, ta_focus_cb, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *l3 = label_new(ov,
                             "按住拖动；下方按键发 X11: Ctrl+C/D、方向键、TAB/ESC、回车",
                             &lv_font_cjk_16, 0x64748b);
    lv_obj_set_pos(l3, 0, 168);
    lv_obj_set_width(l3, 296);

    btn_new(ov, 0, 216, 140, 40, "保存并连接", UI_COL_PRIMARY, cfg_save_conn_cb);
    btn_new(ov, 156, 216, 140, 40, "关闭", UI_COL_BORDER, cfg_close_cb);

    /* RDP 入口：不实现原生 RDP 协议栈，走 xrdp 的 VNC 后端（仍是 RFB 客户端） */
    s_proto_btn = btn_new(ov, 0, 260, 296, 40, "协议：VNC（原生 RFB）", UI_COL_TEAL, proto_cb);
    {
        lv_obj_t *l4 = label_new(ov,
                                 "RDP 选项只是经 xrdp 的 VNC 后端接入（端口同 5900），"
                                 "非原生 RDP 协议",
                                 &lv_font_cjk_16, UI_COL_TEXT_LO);

        lv_obj_set_pos(l4, 0, 306);
        lv_obj_set_width(l4, 296);
    }
    __proto_btn_sync();

    lv_obj_add_flag(ov, LV_OBJ_FLAG_HIDDEN);
    s_overlay = ov;
}

lv_obj_t *ui_vnc_create(lv_obj_t *page)
{
    s_page = page;

    __load_cfg();

    /* 信息条 */
    lv_obj_t *bar = lv_obj_create(page);

    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, VNC_W, INFO_H);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    s_info = label_new(bar, "VNC 空闲", &lv_font_cjk_16, UI_COL_TEXT_MID);
    lv_obj_set_pos(s_info, 0, 0);
    /* DOT：主机名/错误原因超长时按字素截断，不切半个汉字 */
    lv_label_set_long_mode(s_info, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_info, 170);

    /* 信息条内嵌按钮：高 = INFO_H 32（信息条 32 高规范内），触控高度豁免
     * （波 2c 审查口径，与 ui_term 信息条同款） */
    btn_new(bar, 174, 0, 46, INFO_H, "会话", UI_COL_BORDER, sessions_cb);
    btn_new(bar, 224, 0, 42, INFO_H, "配置", UI_COL_BORDER, cfg_open_cb);
    btn_new(bar, 270, 0, 50, INFO_H, "连接", UI_COL_PRIMARY, conn_cb);

    /* canvas */
    if (NULL == s_buf) {
        s_buf = (uint16_t *)tal_psram_malloc((size_t)VNC_W * VNC_H * 2);
    }
    if (NULL != s_buf) {
        memset(s_buf, 0, (size_t)VNC_W * VNC_H * 2);
        s_canvas = lv_canvas_create(page);
        lv_canvas_set_buffer(s_canvas, s_buf, VNC_W, VNC_H, LV_COLOR_FORMAT_RGB565);
        lv_obj_set_pos(s_canvas, 0, CANVAS_Y);
        lv_obj_set_style_border_width(s_canvas, 0, 0);
        lv_obj_set_style_radius(s_canvas, 0, 0);
        lv_obj_set_style_pad_all(s_canvas, 0, 0);
        lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_canvas, canvas_touch_cb, LV_EVENT_PRESSED, NULL);
        lv_obj_add_event_cb(s_canvas, canvas_touch_cb, LV_EVENT_PRESSING, NULL);
        lv_obj_add_event_cb(s_canvas, canvas_touch_cb, LV_EVENT_RELEASED, NULL);
        /* 手指滑出画布时也要收尾，避免远端左键一直按着 */
        lv_obj_add_event_cb(s_canvas, canvas_touch_cb, LV_EVENT_PRESS_LOST, NULL);
    } else {
        PR_ERR("VNC canvas buffer malloc failed");
    }

    s_hint = label_new(page, "点「连接」后，触摸和按键发往远端", &lv_font_cjk_16,
                       0x94a3b8);
    lv_obj_set_pos(s_hint, 8, 150);
    lv_obj_set_width(s_hint, 304);
    lv_label_set_long_mode(s_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_hint, LV_TEXT_ALIGN_CENTER, 0);

    /* 底部特殊键 */
    {
        int bar_w = KEY_NUM * KEY_W + (KEY_NUM - 1) * KEY_GAP;
        int start_x = (VNC_W - bar_w) / 2;

        for (int i = 0; i < KEY_NUM; i++) {
            lv_obj_t *btn = btn_new(page, start_x + i * (KEY_W + KEY_GAP), KEYS_Y + 2, KEY_W,
                                    KEYS_H - 4, s_key_labels[i],
                                    (KEY_NUM - 1 == i) ? UI_COL_TEAL : UI_COL_CARD, key_bar_cb);

            if (NULL != btn) {
                lv_obj_set_user_data(btn, (void *)(intptr_t)i);
            }
        }
    }

    build_overlay(page);

    /* 会话列表覆盖层：与终端页共用实现，配置按钮复用本页 CFG 面板 */
    {
        static const UI_SESS_CB_T sess_cb = {vnc_connect_session, vnc_current_session, sess_open_cfg};

        s_sess = ui_sessions_attach(page, &sess_cb);
    }

    info_refresh();
    lv_timer_create(timer_cb, 50, NULL);

    PR_NOTICE("VNC page: canvas %dx%d, keys=%d, target=%s", VNC_W, VNC_H, KEY_NUM, s_host);

    return page;
}

void ui_vnc_on_show(void)
{
    s_visible = true;
    s_fps_cnt = 0;
    s_rx_last = vnc_client_rx_bytes();
    ui_kbd_set_raw_cb(__on_kbd_raw);
    vnc_client_set_stream(true);
    info_refresh();
}

void ui_vnc_on_hide(void)
{
    s_visible = false;

    ui_sessions_hide(s_sess);
    ui_kbd_set_raw_cb(NULL);
    ui_kbd_hide();
    vnc_client_set_stream(false);
}

int ui_vnc_make_cfg(VNC_CFG_T *cfg)
{
    if (NULL == cfg) {
        return -1;
    }
    __load_cfg();
    if (0 != __parse_target(s_host, cfg)) {
        return -1;
    }
    snprintf(cfg->password, sizeof(cfg->password), "%s", s_pass);
    return 0;
}
