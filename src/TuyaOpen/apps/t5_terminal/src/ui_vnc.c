/**
 * @file ui_vnc.c
 * @brief P5 VNC 页（r3b 页壳化改造）：远端画面 + 触屏指针 + 软键盘转发 + 配置覆盖层
 *
 * 线程约定：网络线程只写 PSRAM 帧缓冲；LVGL 定时器里 take_frame 拷进 canvas。
 *
 * r3b 形态化改造（设计系统 v2 §3.1 页壳 / §会话型 workspace，照 ui_term r3a 同款）：
 * - 页壳：ui_ds_page_shell(BACK_LAUNCHER, primary="配置")——标题"VNC 远程"、
 *   返回键（回启动器，连接不断）、页头"配置"打开配置面板（覆盖层改挂页根，
 *   盖住页头）、内容区、底部状态行（主机为空=WARN"未配置主机：点右上角
 *   「配置」填写"、就绪=INFO；文案与颜色都没变不重复 set）。
 * - 未连接形态（客户端状态=IDLE 或 ERROR；r3b2：出错归入未连接，看完原因
 *   直接点"连接"重试）：页壳普通形态，body 里 目标行(12,36,296) 24px 居中
 *   "主机[:端口]"（动态内容只放数字字母与 : . - _，主机为空降级 16px"未配置
 *   主机"）/ 说明行(12,76,296) "协议 VNC|RDP · 右上角「配置」里修改" /
 *   "连接"主按钮(12,136) 296x40 / "会话"次按钮(12,188) 296x40 / 提示(12,240,
 *   296) 可换行。出错/断开残留（初始建连失败停在 ERROR、last_error 有因；
 *   曾就绪后重试耗尽回 IDLE、notice 有因——见 vnc_client.c 自愈逻辑）：页壳
 *   状态行显示原因（ERR，复用 info_refresh 既有文案），提示行换"…点「连接」
 *   重试"。
 * - 连接形态（连接中/握手/已连接/重试中）：
 *   ui_ds_page_workspace(true) 沉浸（页头/状态行隐、body 铺满 412），全部
 *   控件收进透明容器 s_conn_box（挂 body (0,0) 320x412、不可滚不可点）：
 *   信息条 (0,0) 320x32 = 状态字 (4,0,224) + "断开"(228,0,92x32)；canvas
 *   (0,34) 320x334（尺寸=发服务端的缩放目标，不动）；键条 9 键 y=378；
 *   提示 (8,150) 宽 304——容器内几何与改造前的页布局逐像素一致。未连接
 *   形态五个控件随之隐藏。
 * - 形态切换：50 ms 定时器读 vnc_client_state()，"是否在会话中"（非空闲且
 *   非出错）与上次比较，翻转即切（form_apply）；on_show 立即同步一次。
 * - 键盘让位（仅连接形态）：软键盘占屏幕 y>=264，页面顶在 y=68 → 键盘顶在
 *   页内 y=196；50 ms 定时器轮询 ui_kbd_is_visible()，弹出时把 s_conn_box
 *   移到 y=196-412=-216（键条贴键盘上沿，canvas 露底部），收起复位。信息条
 *   不跟着容器滚出屏幕：容器内反向补 +216 回到页内 y=0，并提到 canvas 之上
 *   （信息条底色改不透明面板色，盖住上移后的 canvas 顶部）。配置面板挂页根、
 *   不在连接容器里，其输入框键盘不受影响。
 * - "断开"（信息条 228,0,92x32）：vnc_client_close（原二态按钮的断开分支）；
 *   客户端状态回 IDLE 后形态由定时器切回。二态钮的"连接"分支迁未连接 body
 *   主按钮，信息条原"会话/配置/连接"三钮撤除（会话→未连接 body，配置→页头）。
 * - VNC 画布 + 触摸指针手势（长按右键/拖动）+ 键盘 RFB 转发、键条键值、
 *   vnc_client 协议层、断线重试（RETRYING 3 次）、帧拷链路、配置面板内部
 *   （布局/回填/保存/协议钮）、会话覆盖层业务行为全部不碰。
 *
 * r12 小修：配置面板容器清 CLICKABLE（满层面板默认可点会挡住页头返回键，同
 * ui_term r11b）+ 页壳加 back_gate——面板开着时按返回只关面板，不回启动器。
 */

#include "ui_vnc.h"
#include "ui_font.h"
#include "ui_text.h"
#include "ui_kbd.h"
#include "ui_sessions.h"
#include "session_store.h"
#include "ui_ds.h" /* M3.3：按钮/状态行组件（含 ui_theme 令牌） */
#include "vnc_client.h"

#include "cfg_store.h" /* 阶段2-B：VNC 口令属凭据，读写收口到此 */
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

/* 键盘让位：页面容器顶在屏幕 y=68。中文输入激活时软键盘顶 232（含 32 候选栏）
 * → 页内 164；关闭时仍是 264 → 196。运行时统一取 ui_kbd_top_y()-VNC_PAGE_TOP。 */
#define VNC_PAGE_TOP     68
#define VNC_KBD_TOP      164 /* 中文输入激活时页内键盘顶（232-68）；关闭时动态 196 */
#define VNC_KBD_SHIFT_Y  (VNC_KBD_TOP - PANEL_H) /* 激活时让位 -248（关闭时 -216） */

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
static lv_obj_t *s_info_bar = NULL; /* 顶部信息条（状态字 + "断开"），键盘弹出时反向补偿 */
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

/* r3b 页壳与双形态 */
static ui_ds_page_t *s_pg = NULL;     /* 页壳 */
static lv_obj_t *s_conn_box = NULL;   /* 连接形态容器（挂 body (0,0) 320x412） */
static lv_obj_t *s_lbl_target = NULL; /* 未连接：目标行 */
static lv_obj_t *s_lbl_desc = NULL;   /* 未连接：说明行 */
static lv_obj_t *s_btn_conn = NULL;   /* 未连接："连接"主按钮 */
static lv_obj_t *s_btn_sess = NULL;   /* 未连接："会话"次按钮 */
static lv_obj_t *s_lbl_idle = NULL;   /* 未连接：提示行 */

static bool s_conn_form = false; /* 当前形态：false=未连接 true=连接（沉浸） */
static bool s_kbd_shift = false; /* 键盘弹出、s_conn_box 已让位 */
static int s_kbd_shift_top = 0;  /* 上次让位时的键盘顶（IME 候选栏显隐会变） */

/* 页壳状态行缓存：文案+语义色都没变就不重复 set */
static char s_pstat[96];
static ui_ds_st_t s_pstat_st = UI_DS_ST_INFO;
static bool s_pstat_valid = false;

/* 未连接态文案缓存：目标行/说明行变更才 set（避免 50 ms 轮询无效重绘） */
static char s_tgt_last[96];
static bool s_tgt_valid = false;
static bool s_tgt_big = false; /* 目标行当前是否 24px 标题字体 */
static char s_desc_last[64];
static bool s_desc_valid = false;
static char s_idle_hint_last[128];
static bool s_idle_hint_valid = false;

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
static void kbd_shift_apply(bool kbd);
static void __on_kbd_raw(uint8_t ch);

/* ---------- 小工具 ---------- */

/* M3.3：label 工厂收敛为令牌色签名（font 恒 cjk_16、色只收语义宏，
 * sleep/pomo 先例口径），btn_new 已删除（按钮一律 ui_ds_btn*） */
static lv_obj_t *label_new(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);

    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);

    return lbl;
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
    lv_obj_set_style_radius(ta, UI_RADIUS, 0);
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
    /* VNC 口令属凭据：走 cfg_store；无值时置空（面板只显示"未设置"） */
    s_pass[0] = '\0';
    (void)cfg_store_get_cred(KV_PASS, s_pass, sizeof(s_pass), NULL);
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
    /* VNC 口令属凭据：if_changed 避免"只改主机"时重复写同一口令；
     * 口令为空则删除（与旧行为一致：清空即无口令） */
    (void)cfg_store_set_cred_if_changed(KV_PASS, s_pass, strlen(s_pass));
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

static void sessions_cb(void *ud)
{
    (void)ud;

    ui_sessions_show(s_sess);
}

/* ---------- 信息条 ---------- */

static void info_refresh(void)
{
    VNC_STATE_E st = vnc_client_state();
    char buf[128];
    ui_ds_st_t st_col = UI_DS_ST_INFO;

    /* M3.3：五态着色收敛为语义枚举（组件内映射令牌，应用不再持色值） */
    switch (st) {
    case VNC_ST_READY:
        st_col = UI_DS_ST_OK;
        break;
    case VNC_ST_CONNECTING:
    case VNC_ST_HANDSHAKE:
    case VNC_ST_RETRYING:
        st_col = UI_DS_ST_WARN;
        break;
    case VNC_ST_ERROR:
        st_col = UI_DS_ST_ERR;
        break;
    default:
        st_col = UI_DS_ST_INFO;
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
            ui_ds_status_line_set(s_info, rbuf, st_col);
        } else {
            ui_ds_status_line_set(s_info, buf, st_col);
        }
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

/* ---------- 未连接形态刷新 ---------- */

static void idle_refresh(void)
{
    char tgt[96];
    char desc[64];
    char reason[128];
    char hb[128];
    bool no_host = ('\0' == s_host[0]);
    bool want_big;
    bool aftermath;

    if (NULL == s_lbl_target || NULL == s_lbl_desc) {
        return;
    }

    /* r3b2：上一次连接的出错/断开残留——初始建连失败停在 ERROR（last_error
     * 有因）；曾就绪后重试耗尽回 IDLE（notice 有因，见 vnc_client.c 自愈）。
     * 状态行显示原因（ERR，复用 info_refresh 既有文案），提示行给"点「连接」
     * 重试"，用户直接点"连接"即可重试 */
    if (VNC_ST_ERROR == vnc_client_state() && '\0' != vnc_client_last_error()[0]) {
        snprintf(reason, sizeof(reason), "VNC 错误: %s", ui_text_err(vnc_client_last_error()));
        snprintf(hb, sizeof(hb), "错误: %s，点「连接」重试", ui_text_err(vnc_client_last_error()));
        aftermath = true;
    } else if ('\0' != vnc_client_notice()[0]) {
        snprintf(reason, sizeof(reason), "VNC 已断开：%s", vnc_client_notice());
        snprintf(hb, sizeof(hb), "%s，点「连接」重试", vnc_client_notice());
        aftermath = true;
    } else {
        aftermath = false;
    }

    /* 提示行：出错残留时换"重试"指引，否则保持默认提示（变更才 set） */
    {
        const char *hint_want =
            aftermath ? hb : "连上后进入全屏，触摸和按键发往远端；要换主机先断开";

        if (!s_idle_hint_valid || 0 != strcmp(s_idle_hint_last, hint_want)) {
            snprintf(s_idle_hint_last, sizeof(s_idle_hint_last), "%s", hint_want);
            s_idle_hint_valid = true;
            lv_label_set_text(s_lbl_idle, s_idle_hint_last);
        }
    }

    /* 目标行：主机非空=24px 居中"主机[:端口]"（动态内容只含数字字母与
     * : . - _）；主机为空=16px 常规字体"未配置主机"（cjk_24 不放中文字样，
     * 字表原因，与 ui_term 同口径） */
    if (no_host) {
        snprintf(tgt, sizeof(tgt), "未配置主机");
    } else {
        snprintf(tgt, sizeof(tgt), "%s", s_host);
    }
    want_big = !no_host;
    if (!s_tgt_valid || s_tgt_big != want_big || 0 != strcmp(s_tgt_last, tgt)) {
        snprintf(s_tgt_last, sizeof(s_tgt_last), "%s", tgt);
        s_tgt_big = want_big;
        s_tgt_valid = true;
        lv_obj_set_style_text_font(s_lbl_target, s_tgt_big ? UI_FONT_TITLE : UI_FONT_BODY, 0);
        lv_label_set_text(s_lbl_target, s_tgt_last);
    }

    /* 说明行：协议与修改入口 */
    snprintf(desc, sizeof(desc), "协议 %s · 右上角「配置」里修改",
             (SESSION_PROTO_RDP == s_proto) ? "RDP" : "VNC");
    if (!s_desc_valid || 0 != strcmp(s_desc_last, desc)) {
        snprintf(s_desc_last, sizeof(s_desc_last), "%s", desc);
        s_desc_valid = true;
        lv_label_set_text(s_lbl_desc, s_desc_last);
    }

    /* 页壳状态行：出错/断开残留（ERR）> 未配置主机（WARN）> 就绪（INFO） */
    if (aftermath) {
        page_status_set(reason, UI_DS_ST_ERR);
    } else if (no_host) {
        page_status_set("未配置主机：点右上角「配置」填写", UI_DS_ST_WARN);
    } else {
        page_status_set("就绪", UI_DS_ST_INFO);
    }
}

/* ---------- 形态切换 ---------- */

/* r3b2：会话进行中=非空闲且非出错——ERROR 归未连接形态（初始建连失败停在
 * ERROR 不自动重试；重试环内的瞬态 ERROR 窗口远小于一个定时器 tick），用户
 * 看到错误直接点"连接"重试 */
static bool vnc_in_session(void)
{
    VNC_STATE_E st = vnc_client_state();

    return (VNC_ST_IDLE != st && VNC_ST_ERROR != st);
}

/* "是否在会话中"翻转时调用（50 ms 定时器/on_show）：未连接=页壳普通
 * 形态+body 五控件；连接=页壳沉浸（header/status 隐、body 铺满 412）+
 * s_conn_box 上屏（键盘已弹则带着让位） */
static void form_apply(void)
{
    bool conn = vnc_in_session();

    if (conn == s_conn_form || NULL == s_conn_box || NULL == s_pg) {
        return;
    }
    s_conn_form = conn;
    if (conn) {
        /* 未连接控件先隐，页壳进沉浸，连接容器上屏 */
        lv_obj_add_flag(s_lbl_target, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lbl_desc, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_conn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_sess, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lbl_idle, LV_OBJ_FLAG_HIDDEN);
        ui_ds_page_workspace(s_pg, true);
        kbd_shift_apply(ui_kbd_is_visible());
        lv_obj_remove_flag(s_conn_box, LV_OBJ_FLAG_HIDDEN);
        PR_NOTICE("VNC form -> connect");
    } else {
        /* 连接容器下屏，页壳回普通形态，未连接控件上屏；键盘一并收起 */
        lv_obj_add_flag(s_conn_box, LV_OBJ_FLAG_HIDDEN);
        kbd_shift_apply(false); /* 容器与信息条都复位，下次连接从头算 */
        if (ui_kbd_is_visible()) {
            ui_kbd_hide();
        }
        ui_ds_page_workspace(s_pg, false);
        lv_obj_remove_flag(s_lbl_target, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_lbl_desc, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_conn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_sess, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_lbl_idle, LV_OBJ_FLAG_HIDDEN);
        idle_refresh();
        PR_NOTICE("VNC form -> idle");
    }
}

/* 键盘让位同步：容器 s_conn_box 上移让键条贴键盘上沿；信息条反向补偿 +
 * 提到 canvas 之上，页内坐标仍回到 (0,0)。信息条是容器的子对象，若跟着
 * 一起上移会被顶出屏幕，用户看不到连接状态也点不到"断开"（与 ui_term 同款
 * 问题），所以单独补回。form_apply 首次进连接形态、定时器轮询、on_show 三处共用 */
static void kbd_shift_apply(bool kbd)
{
    int top = 0;
    int shift = 0;

    if (NULL == s_conn_box) {
        return;
    }
    top = kbd ? ui_kbd_top_y() : 0;
    shift = kbd ? (top - VNC_PAGE_TOP - PANEL_H) : 0;
    s_kbd_shift = kbd;
    s_kbd_shift_top = top;
    lv_obj_set_pos(s_conn_box, 0, shift);
    if (NULL != s_info_bar) {
        lv_obj_set_pos(s_info_bar, 0, -shift);
        if (kbd) {
            /* canvas 上移后其顶部会压到信息条这一带：信息条必须盖在上面 */
            lv_obj_move_foreground(s_info_bar);
        }
    }
}

/* 键盘让位轮询（仅连接形态调用）：键盘顶在页内 y=196，弹出时容器上移到
 * y=-216（键条贴键盘上沿，canvas 露底部），信息条补回原位，收起复位 */
static void kbd_shift_sync(void)
{
    bool kbd = ui_kbd_is_visible();
    int top = kbd ? ui_kbd_top_y() : 0;

    if (NULL == s_conn_box) {
        return;
    }
    if (kbd == s_kbd_shift && top == s_kbd_shift_top) {
        return;
    }
    kbd_shift_apply(kbd);
}

/* ---------- 事件 ---------- */

/* 未连接形态"连接"：发起连接（原二态按钮的未连接分支；点后客户端状态离开
 * IDLE，形态切换由 50 ms 定时器执行） */
static void conn_cb(void *ud)
{
    int rt;

    (void)ud;

    if (vnc_in_session()) {
        return; /* 按钮只在未连接形态可见（空闲/出错都可点），这里兜底防抖 */
    }
    rt = __connect_host(s_host, s_pass);
    PR_NOTICE("VNC user connect %s -> %d", s_host, rt);
    info_refresh();
}

/* 连接形态信息条"断开"：关闭连接（原二态按钮的断开分支）；客户端状态回
 * IDLE 后形态由 50 ms 定时器切回未连接 */
static void disconnect_cb(void *ud)
{
    (void)ud;

    PR_NOTICE("VNC user disconnect");
    vnc_client_close();
    info_refresh();
}

/* 页头"配置"（void 无参版，会话覆盖层的"配置"钮同用） */
static void cfg_open_cb(void)
{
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

static void cfg_close_cb(void *ud)
{
    (void)ud;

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
    idle_refresh(); /* 主机/协议可能已变：未连接行的目标/说明/状态行跟着刷 */
}

/* r12：返回键拦截（与 ui_term.c term_back_gate 同构）：配置面板开着 → 先关
 * 面板（走「关闭」钮同款 cfg_close_cb，含其既有保存语义）不放行导航，再按
 * 一次返回才离开页面。r11b 教训：满层面板默认 CLICKABLE 会挡住页头返回键，
 * 见 build_overlay */
static bool vnc_back_gate(void)
{
    if (NULL != s_overlay && !lv_obj_has_flag(s_overlay, LV_OBJ_FLAG_HIDDEN)) {
        cfg_close_cb(NULL);
        return false;
    }
    return true;
}

/* 协议钮运行时同步：文本随协议切换，style 随协议切 TEAL（VNC）/PURPLE（RDP）
 * （M3.3：原"取 child(0) 改 label+手写 bg_color"收敛为组件 set_text/set_style） */
static void __proto_btn_sync(void)
{
    if (NULL == s_proto_btn) {
        return;
    }
    ui_ds_btn_set_text(s_proto_btn, (SESSION_PROTO_RDP == s_proto)
                                        ? "协议：RDP（xrdp 的 VNC 后端）"
                                        : "协议：VNC（原生 RFB）");
    /* RDP = 主色（选中态）/ VNC = 石板灰（次操作），文字里已写明协议名 */
    ui_ds_btn_set_style(s_proto_btn,
                        (SESSION_PROTO_RDP == s_proto) ? UI_DS_BTN_PRIMARY : UI_DS_BTN_SECONDARY);
}

static void proto_cb(void *ud)
{
    (void)ud;

    s_proto = (SESSION_PROTO_RDP == s_proto) ? SESSION_PROTO_VNC : SESSION_PROTO_RDP;
    __kv_write(KV_PROTO, (SESSION_PROTO_RDP == s_proto) ? "rdp" : "vnc");
    __proto_btn_sync();
    idle_refresh(); /* 未连接形态的说明行显示协议名，跟着切 */
    PR_NOTICE("VNC page proto -> %s", (SESSION_PROTO_RDP == s_proto) ? "RDP(vnc backend)" : "VNC");
}

static void cfg_save_conn_cb(void *ud)
{
    (void)ud;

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
    idle_refresh();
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

static void key_bar_cb(void *ud)
{
    int idx = (int)(intptr_t)ud;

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

    if (!s_visible) {
        return;
    }

    /* 形态切换："是否在会话中"（非空闲且非出错）与上次比较，翻转即切 */
    if (vnc_in_session() != s_conn_form) {
        form_apply();
    }

    /* 键盘让位轮询：只在连接形态生效（配置面板挂页根、不在连接容器里，
     * 其输入框触发的键盘不受影响） */
    if (s_conn_form) {
        kbd_shift_sync();
    }

    if (NULL != s_buf && NULL != s_canvas) {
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

    /* 未连接形态：目标/说明行与页壳状态行按保存的连接信息刷新 */
    if (!s_conn_form) {
        idle_refresh();
    }
}

static void build_overlay(lv_obj_t *page)
{
    lv_obj_t *ov = lv_obj_create(page);

    lv_obj_remove_style_all(ov);
    lv_obj_set_size(ov, 320, PANEL_H);
    lv_obj_set_pos(ov, 0, 0);
    /* M3.3 令牌收编：满屏底 0x0f172a 并入 UI_COL_BG（近同值，视觉无差异） */
    lv_obj_set_style_bg_color(ov, lv_color_hex(UI_COL_BG), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(ov, lv_color_hex(UI_COL_PRIMARY), 0);
    lv_obj_set_style_border_width(ov, 1, 0);
    lv_obj_set_style_pad_all(ov, 8, 0);
    lv_obj_remove_flag(ov, LV_OBJ_FLAG_SCROLLABLE);

    label_new(ov, "VNC 配置", UI_COL_ACCENT);

    lv_obj_t *l1 = label_new(ov, "HOST[:端口] 例 192.0.2.3:5900", UI_COL_TEXT_MID);
    lv_obj_set_pos(l1, 0, 36);

    s_ta_host = textarea_new(ov, 0, 56, 296, 40, s_host);
    lv_obj_add_event_cb(s_ta_host, ta_focus_cb, LV_EVENT_FOCUSED, NULL);

    s_lbl_pass = label_new(ov,
                           ('\0' != s_pass[0]) ? "VNC 密码：已设置（点按重设）" : "VNC 密码：未设置",
                           UI_COL_TEXT_MID);
    lv_obj_set_pos(s_lbl_pass, 0, 100);

    s_ta_pass = textarea_new(ov, 0, 120, 296, 40, "");
    lv_textarea_set_password_mode(s_ta_pass, true);
    /* 波 2b 防偷窥：建面板就不回填口令，placeholder 只提示"已设置/未设置" */
    lv_textarea_set_placeholder_text(s_ta_pass, ('\0' != s_pass[0]) ? "已设置" : "未设置");
    lv_obj_add_event_cb(s_ta_pass, ta_focus_cb, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *l3 = label_new(ov,
                             "按住拖动；下方按键发 X11: Ctrl+C/D、方向键、TAB/ESC、回车",
                             UI_COL_TEXT_LO);
    lv_obj_set_pos(l3, 0, 168);
    lv_obj_set_width(l3, 296);

    ui_ds_btn_at(ov, 0, 216, 140, "保存并连接", UI_DS_BTN_PRIMARY, cfg_save_conn_cb);
    ui_ds_btn_at(ov, 156, 216, 140, "关闭", UI_DS_BTN_SECONDARY, cfg_close_cb);

    /* r12（r11b 同款修复）：lv_obj 默认 CLICKABLE（liblvgl v9），满层面板会
     * 挡住页头返回键——清掉，让返回键穿透到页壳（vnc_back_gate 负责关面板） */
    lv_obj_remove_flag(ov, LV_OBJ_FLAG_CLICKABLE);

    /* RDP 入口：不实现原生 RDP 协议栈，走 xrdp 的 VNC 后端（仍是 RFB 客户端）；
     * 初始 TEAL，__proto_btn_sync 按协议切 TEAL/PURPLE */
    s_proto_btn = ui_ds_btn_at(ov, 0, 260, 296, "协议：VNC（原生 RFB）", UI_DS_BTN_TEAL, proto_cb);
    {
        lv_obj_t *l4 = label_new(ov,
                                 "RDP 选项只是经 xrdp 的 VNC 后端接入（端口同 5900），"
                                 "非原生 RDP 协议",
                                 UI_COL_TEXT_LO);

        lv_obj_set_pos(l4, 0, 306);
        lv_obj_set_width(l4, 296);
    }
    __proto_btn_sync();

    lv_obj_add_flag(ov, LV_OBJ_FLAG_HIDDEN);
    s_overlay = ov;
}

lv_obj_t *ui_vnc_create(lv_obj_t *page)
{
    ui_ds_page_cfg_t page_cfg = {0};
    lv_obj_t *body = NULL;
    lv_obj_t *bar = NULL;

    if (NULL != s_pg) {
        return s_page; /* 已建（常驻页只建一次） */
    }

    s_page = page;
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);

    __load_cfg();

    /* 页壳：标题"VNC 远程"/返回键（BACK_LAUNCHER，常驻页回启动器、连接不断）/
     * 页头主操作"配置"/内容区/底部状态行全部组件拥有；status0 留空，状态行
     * 由页面按主机是否已配置写 */
    page_cfg.title = "VNC 远程";
    page_cfg.back = UI_DS_BACK_LAUNCHER;
    page_cfg.back_gate = vnc_back_gate; /* r12：配置面板开着时返回只关面板 */
    page_cfg.primary_text = "配置";
    page_cfg.primary_cb = cfg_open_cb;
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
    lv_obj_set_size(s_conn_box, VNC_W, PANEL_H);
    lv_obj_remove_flag(s_conn_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_conn_box, LV_OBJ_FLAG_CLICKABLE); /* 透明容器自身不可点 */

    /* 顶部信息条：VNC 状态 + "断开"（原"会话"迁未连接 body、"配置"迁页头、
     * 二态"连接/断开"拆为 未连接"连接"+连接中"断开"）；底色改不透明面板色
     * 同 ui_term——键盘弹出时它要盖住上移后的 canvas 顶部，透明会让远端
     * 画面透过状态字，"断开"钮也读不清 */
    bar = lv_obj_create(s_conn_box);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, VNC_W, INFO_H);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    s_info_bar = bar;

    /* 状态行：语义色五态 + DOT 截断（主机名/错误原因超长按字素截断）组件内建；
     * 状态字加宽 170→224（右让"断开"） */
    s_info = ui_ds_status_line(bar, 4, 0, 224, "VNC 空闲", UI_DS_ST_INFO);

    /* 信息条内嵌按钮：高 = INFO_H 32（信息条 32 高规范内），触控高度豁免
     * （波 2c 审查口径，与 ui_term 信息条同款；豁免口径见 ui_ds.h
     * ui_ds_btn_bar_at 注释） */
    ui_ds_btn_bar_at(bar, 228, 0, 92, INFO_H, "断开", UI_DS_BTN_SECONDARY, disconnect_cb);

    /* canvas：缓冲只分配一次（320x334 尺寸同时是发服务端的缩放目标，不动） */
    if (NULL == s_buf) {
        s_buf = (uint16_t *)tal_psram_malloc((size_t)VNC_W * VNC_H * 2);
    }
    if (NULL != s_buf) {
        memset(s_buf, 0, (size_t)VNC_W * VNC_H * 2);
        s_canvas = lv_canvas_create(s_conn_box);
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

    /* hint 行保留手写（需 WRAP 多行居中，组件 status_line 为单行 DOT），
     * 色走令牌；改挂连接容器，几何原样 */
    s_hint = label_new(s_conn_box, "点「连接」后，触摸和按键发往远端", UI_COL_TEXT_MID);
    lv_obj_set_pos(s_hint, 8, 150);
    lv_obj_set_width(s_hint, 304);
    lv_label_set_long_mode(s_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_hint, LV_TEXT_ALIGN_CENTER, 0);

    /* 底部特殊键：键帽 32 高键条豁免口径（见 ui_ds.h ui_ds_btn_bar_at 注释）；
     * 键帽=CARD、KBD 开关=TEAL（原字面量同值收编）；改挂连接容器，几何原样 */
    {
        int bar_w = KEY_NUM * KEY_W + (KEY_NUM - 1) * KEY_GAP;
        int start_x = (VNC_W - bar_w) / 2;

        for (int i = 0; i < KEY_NUM; i++) {
            lv_obj_t *btn = ui_ds_btn_bar_at(s_conn_box, start_x + i * (KEY_W + KEY_GAP),
                                             KEYS_Y + 2, KEY_W, KEYS_H - 4, s_key_labels[i],
                                             (KEY_NUM - 1 == i) ? UI_DS_BTN_TEAL : UI_DS_BTN_CARD,
                                             key_bar_cb);

            if (NULL != btn) {
                lv_obj_set_user_data(btn, (void *)(intptr_t)i);
            }
        }
    }

    /* 建完退回普通形态，连接容器整体隐藏待命 */
    ui_ds_page_workspace(s_pg, false);
    lv_obj_add_flag(s_conn_box, LV_OBJ_FLAG_HIDDEN);

    /* ---- 未连接形态（body 普通形态 320x332，屏幕 y=112 起，坐标相对 body）---- */

    /* 目标行 (12,36,296)：24px 标题字体水平居中"主机[:端口]"（动态内容只含
     * 数字字母与 : . - _）；主机为空降级 16px"未配置主机"（见 idle_refresh） */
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

    /* "连接"主按钮 (12,136) 296x40：原二态信息条钮的"连接"分支迁此 */
    s_btn_conn = ui_ds_btn_at(body, 12, 136, 296, "连接", UI_DS_BTN_PRIMARY, conn_cb);

    /* "会话"次按钮 (12,188) 296x40：打开会话覆盖层（原信息条"会话"迁此） */
    s_btn_sess = ui_ds_btn_at(body, 12, 188, 296, "会话", UI_DS_BTN_SECONDARY, sessions_cb);

    /* 提示 (12,240,296)：三级字色，允许自动换行 */
    s_lbl_idle = ui_ds_status_line(body, 12, 240, 296,
                                   "连上后进入全屏，触摸和按键发往远端；要换主机先断开",
                                   UI_DS_ST_DIM);
    lv_label_set_long_mode(s_lbl_idle, LV_LABEL_LONG_WRAP);

    info_refresh();
    idle_refresh();
    lv_timer_create(timer_cb, 50, NULL);

    /* 配置面板与会话列表覆盖层：改挂页壳页根（320x412，盖住页头/状态行/body），
     * 内部一切不变；会话"配置"按钮复用本页 CFG 面板 */
    build_overlay(ui_ds_page_root(s_pg));
    {
        static const UI_SESS_CB_T sess_cb = {vnc_connect_session, vnc_current_session, cfg_open_cb};

        s_sess = ui_sessions_attach(ui_ds_page_root(s_pg), &sess_cb);
    }

    PR_NOTICE("VNC page: shell+forms ready, canvas %dx%d, keys=%d, target=%s", VNC_W, VNC_H,
              KEY_NUM, s_host);

    return s_page;
}

void ui_vnc_on_show(void)
{
    s_visible = true;
    s_fps_cnt = 0;
    s_rx_last = vnc_client_rx_bytes();
    ui_kbd_set_raw_cb(__on_kbd_raw);
    vnc_client_set_stream(true);

    /* 页壳生命周期：状态行复位后按当前形态立即同步一次（离开页面连接不断，
     * 回来还是连接形态）；键盘让位与未连接文案一并刷 */
    ui_ds_page_on_show(s_pg);
    page_status_reset();
    form_apply();
    kbd_shift_sync();
    idle_refresh();
    info_refresh();
}

void ui_vnc_on_hide(void)
{
    s_visible = false;

    ui_sessions_hide(s_sess);
    ui_kbd_set_raw_cb(NULL);
    ui_kbd_hide();
    vnc_client_set_stream(false);
    ui_ds_page_on_hide(s_pg); /* 页壳统一收尾：清状态行/关弹窗/解绑键盘 */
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
