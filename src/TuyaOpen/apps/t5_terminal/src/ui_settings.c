/**
 * @file ui_settings.c
 * @brief P4 SET 页：Wi-Fi / SSH 字段 + AUTH 开关 + SAVE/WIFI/SSH/RESET KEY
 *
 * SSH 配置除写入 KV（host\nport\nuser\npass\nuse_key）外，还供 TERM 页
 * 通过 ui_settings_apply_cfg() 取用，避免 TERM 重复解析。
 *
 * 布局（P0-5 修复，P1-3 复查 36 调整）：内容区实际 412 高（480 - 状态栏 28 -
 * 标签栏 40），页可滚动（仅竖向 + 显式样式可见滚动条）。ui_settings_create
 * 用游标 y 按分组累加排布：状态 / 6 个输入行 / 动作行（保存/Wi-Fi/SSH/忘记）/
 * 网关组 / 铃声音量全部压在 0..410 首屏可见；亮度/免息屏、认证/息屏/重置密钥、
 * 跳转行、提示行随页滚动可达（总内容高 554，行程 142）。复核 19 指出的两处
 * 叠压（网关可用行压令牌框、铃声行压亮度滑条）由游标累加自然消除。
 */

#include "ui_settings.h"
#include "ui_font.h"
#include "ui_text.h"
#include "ui_kbd.h"
#include "ui_power.h"
#include "ui_chat.h"
#include "ui_bt.h"
#include "ui_wifi.h"
#include "gateway_client.h"
#include "net_app.h"
#include "key_app.h"
#include "cfg_store.h" /* 阶段2-B：SSH 凭据 / 网关 token 的读写唯一入口 */
#include "ui_theme.h" /* 波 1：设计令牌（内存信息行由状态栏迁入本页） */
#include "ui_ds.h"    /* 阶段3-B：标签/文本框/按钮统一走 ui_ds 工厂 */
#include "tal_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SET_W         320
#define SET_ROW_H     28  /* 输入行高（含行距），波 2b：36→28 */
#define SET_TA_H      28
#define SET_LABEL_W   76
#define SET_LINE_H    16  /* 只读状态/提示行高（cjk16 字高） */
#define SET_BTN_STEP  42  /* 40 高触控行步进（UI_TOUCH_MIN + 2 行距），P0-5 游标式 */

#define SSH_CFG_KV_KEY "ssh_cfg"
#define SSH_CFG_KV_LEN 256

/* ---------- 全局铃声音量三档（v0.12.1 惊艳包 B）----------
 * KV `bell_vol` 0/1/2（安静/标准/最大，默认标准）；系数表为唯一权威取值。
 * 消费点见 ui_settings.h 的 getter 注释；按键音 v0.13 再接（本批不做） */
#define BELL_VOL_KV_KEY "bell_vol"
static uint8_t s_bell_vol = 0xFF; /* 0xFF=未初始化（getter 首次调用 lazy 读 KV） */
static lv_obj_t *s_bellvol_btn = NULL;
static lv_obj_t *s_bellvol_lbl = NULL;

static const char *const BELL_VOL_NAME[3] = {"安静", "标准", "最大"};
static const uint32_t BELL_VOL_GAIN[3] = {30, 70, 100};

static lv_obj_t *s_ssid_ta = NULL;
static lv_obj_t *s_wpass_ta = NULL;
static lv_obj_t *s_host_ta = NULL;
static lv_obj_t *s_port_ta = NULL;
static lv_obj_t *s_user_ta = NULL;
static lv_obj_t *s_pass_ta = NULL;

static lv_obj_t *s_auth_btn = NULL;
static lv_obj_t *s_auth_lbl = NULL;
static lv_obj_t *s_msg_lbl = NULL;
static lv_obj_t *s_wifi_lbl = NULL;
static lv_obj_t *s_key_lbl = NULL;
static lv_obj_t *s_idle_btn = NULL;
static lv_obj_t *s_idle_lbl = NULL;
static lv_obj_t *s_exempt_btn = NULL;
static lv_obj_t *s_exempt_lbl = NULL;
static lv_obj_t *s_mem_lbl = NULL; /* 波 1：内存只读行（原状态栏右侧"内存 %dk/%dk"
                                    * 迁入，腾位给全局事件区；500ms 随状态行刷新） */

/* 波 2b：亮度行（lv_slider 40~100%，0=息屏不在范围；实时生效，见 bright_slider_cb） */
static lv_obj_t *s_bright_slider = NULL;
static lv_obj_t *s_bright_lbl = NULL;

/* 波 2b：危险操作二次确认弹窗（UI_MODAL 规范：黑 60% 遮罩 + 300 面板） */
static lv_obj_t *s_confirm = NULL;
static void (*s_confirm_ok_fn)(void) = NULL;

static bool s_use_key = false;

/* ---------- v0.13 ECS 服务网关分组（HOST/TOKEN/测连/指纹重置）----------
 * 布局紧凑塞进设置页中部空隙：HOST/TOKEN 两行输入 + 一行操作钮（测连/指纹
 * 重置/保存网关）。token 掩码显示，只进 KV 不回显明文。测连结果走 500ms
 * 定时器轮询 gw_status() 快照（与本页 status 行同机制，LVGL 线程内安全）。 */
static lv_obj_t *s_gw_host_ta = NULL;
static lv_obj_t *s_gw_token_ta = NULL;
static lv_obj_t *s_gw_avail_lbl = NULL; /* 可用状态行（在线/离线/检测中） */
static lv_obj_t *s_gw_test_btn = NULL;
static lv_obj_t *s_gw_test_lbl = NULL;
static bool s_gw_testing = false;       /* 测连进行中（禁用按钮 + 轮询） */

/* 前向声明（实现见网关事件段；status_refresh/定时器先于其定义使用） */
static void gw_avail_refresh(void);
static void gw_test_poll(void);

/* ---------- 工具 ---------- */

/* 阶段3-B：标签统一走 ui_ds 组件（cjk_16 字体/字表核对由组件内建，消除
 * ds_lint C4 直引字体）；颜色仍用 ui_theme 令牌覆盖以保持既有三级色阶。
 * w=0：不预设几何，位置/宽度/截断由调用方按原样设置（迁移前逐字一致）。 */
static lv_obj_t *label_new(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *lbl = ui_ds_status_line(parent, 0, 0, 0, text, UI_DS_ST_INFO);

    if (NULL != lbl) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
    }

    return lbl;
}

/* 阶段3-B：文本框统一走 ui_ds_textfield（PANEL 底/BORDER 描边/聚焦 PRIMARY，
 * 字体与字表核对组件内建）。pg 传 NULL：本页是 RESIDENT 页，保留自身
 * ui_settings_on_hide -> ui_kbd_unbind 的收键盘路径，不引入 shell 生命周期。 */
static lv_obj_t *ta_new(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *ta = ui_ds_textfield(NULL, parent, x, y, w, h, NULL, 0, false);

    lv_obj_set_style_pad_all(ta, 4, 0); /* 保持迁移前窄行文本内边距 */
    return ta;
}

/* 阶段3-B：按钮统一走 ui_ds 工厂（40 高/按下态/白字/字表核对组件内建）。
 * 调用方回调仍是 lv_event_cb_t：先按 cb=NULL 建钮，再挂原回调，行为不变。 */
static lv_obj_t *btn_new(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                         ui_ds_btn_style_t style, lv_event_cb_t cb)
{
    lv_obj_t *btn = ui_ds_btn_at(parent, x, y, w, text, style, NULL);

    (void)h; /* 本页按钮恒 40（UI_TOUCH_MIN），高度由组件强制 */
    if (NULL != cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }

    return btn;
}

/* ---------- 危险操作二次确认弹窗（波 2b，UI_MODAL 规范） ---------- */

static void confirm_close(void)
{
    if (NULL != s_confirm) {
        lv_obj_del(s_confirm);
        s_confirm = NULL;
    }
    s_confirm_ok_fn = NULL;
}

static void confirm_ok_cb(lv_event_t *e)
{
    void (*fn)(void) = s_confirm_ok_fn;

    (void)e;
    confirm_close();
    if (NULL != fn) {
        fn();
    }
}

static void confirm_cancel_cb(lv_event_t *e)
{
    (void)e;
    confirm_close();
}

/* 点遮罩 = 取消（与"取消"钮同效，危险动作绝不误触直发） */
static void confirm_show(const char *text, const char *ok_text, void (*on_ok)(void))
{
    lv_obj_t *scrim = NULL;
    lv_obj_t *panel = NULL;
    lv_obj_t *lbl = NULL;

    confirm_close(); /* 幂等 */

    scrim = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(scrim);
    lv_obj_set_pos(scrim, 0, 0);
    lv_obj_set_size(scrim, 320, 480);
    lv_obj_set_style_bg_color(scrim, lv_color_hex(UI_COL_MODAL_SCRIM), 0);
    lv_obj_set_style_bg_opa(scrim, UI_MODAL_SCRIM_OPA, 0);
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scrim, confirm_cancel_cb, LV_EVENT_CLICKED, NULL);

    panel = lv_obj_create(scrim);
    lv_obj_set_pos(panel, 10, 110);
    lv_obj_set_size(panel, UI_MODAL_PANEL_W, 150);
    lv_obj_set_style_bg_color(panel, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_radius(panel, UI_RADIUS_MODAL, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(UI_COL_DANGER), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    lbl = label_new(panel, text, UI_COL_TEXT_HI);
    lv_obj_set_pos(lbl, 12, 14);
    lv_obj_set_width(lbl, UI_MODAL_PANEL_W - 24);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);

    btn_new(panel, 16, 96, 130, UI_MODAL_BTN_H, ok_text, UI_DS_BTN_DANGER, confirm_ok_cb);
    btn_new(panel, 154, 96, 130, UI_MODAL_BTN_H, "取消", UI_DS_BTN_MUTED, confirm_cancel_cb);

    lv_obj_move_foreground(scrim);
    s_confirm = scrim;
    s_confirm_ok_fn = on_ok;
}

/* 取文本框内容，并把换行替换成空格（KV 用 '\n' 分隔字段） */
static void text_copy(char *dst, size_t dst_len, lv_obj_t *ta)
{
    const char *src = (ta != NULL) ? lv_textarea_get_text(ta) : "";
    size_t i = 0;

    while (src != NULL && src[i] != '\0' && i + 1 < dst_len) {
        char c = src[i];

        if (c == '\n' || c == '\r') {
            c = ' ';
        }
        dst[i] = c;
        i++;
    }
    dst[i] = '\0';
}

static void msg_set(const char *text, uint32_t color)
{
    if (NULL == s_msg_lbl) {
        return;
    }
    lv_label_set_text(s_msg_lbl, text);
    lv_obj_set_style_text_color(s_msg_lbl, lv_color_hex(color), 0);
}

/* ---------- 配置 ---------- */

static void cfg_from_ui(SSH_CFG_T *cfg)
{
    char port_text[16] = {0};
    long port = 0;

    memset(cfg, 0, sizeof(*cfg));

    text_copy(cfg->host, sizeof(cfg->host), s_host_ta);
    text_copy(cfg->user, sizeof(cfg->user), s_user_ta);
    text_copy(cfg->password, sizeof(cfg->password), s_pass_ta);

    text_copy(port_text, sizeof(port_text), s_port_ta);
    port = (port_text[0] != '\0') ? atol(port_text) : 0;
    if (port < 1 || port > 65535) {
        port = 22;
    }
    cfg->port = (uint16_t)port;
    cfg->use_key = s_use_key;
}

int ui_settings_apply_cfg(SSH_CFG_T *cfg)
{
    if (NULL == cfg) {
        return -1;
    }
    cfg_from_ui(cfg);

    return (cfg->host[0] != '\0') ? 0 : -1;
}

void ui_settings_set_target(const SSH_CFG_T *cfg)
{
    char port_buf[8];

    if (NULL == cfg) {
        return;
    }
    if (NULL != s_host_ta) {
        lv_textarea_set_text(s_host_ta, cfg->host);
    }
    if (NULL != s_port_ta) {
        snprintf(port_buf, sizeof(port_buf), "%u", (unsigned)((0 != cfg->port) ? cfg->port : 22));
        lv_textarea_set_text(s_port_ta, port_buf);
    }
    if (NULL != s_user_ta) {
        lv_textarea_set_text(s_user_ta, cfg->user);
    }
    if (NULL != s_pass_ta && '\0' != cfg->password[0]) {
        lv_textarea_set_text(s_pass_ta, cfg->password);
    }

    s_use_key = cfg->use_key;
    if (NULL != s_auth_lbl) {
        lv_label_set_text(s_auth_lbl, s_use_key ? "认证：公钥" : "认证：密码");
    }
    if (NULL != s_auth_btn) {
        ui_ds_btn_set_style(s_auth_btn, s_use_key ? UI_DS_BTN_PRIMARY : UI_DS_BTN_SECONDARY);
    }
    msg_set("已切换目标主机", UI_COL_TEXT_MID);
}

lv_obj_t *ui_settings_selftest_ta(void)
{
    /* P2 键盘自测借用 host 框（见 ui_settings.h 注释）：调用方负责恢复原文本 */
    return s_host_ta;
}

/* 从 KV 的 host\nport\nuser\npass\nuse_key 恢复界面（密码属凭据，经 cfg_store 读） */
static void load_ssh_cfg(void)
{
    char buf[SSH_CFG_KV_LEN + 1];
    size_t n = 0;

    if (CFG_STORE_OK != cfg_store_get_cred(SSH_CFG_KV_KEY, buf, sizeof(buf), &n) || 0 == n) {
        return;
    }

    char *p = buf;
    char *line = NULL;
    char *nl = NULL;

    /* host */
    nl = strchr(p, '\n');
    if (nl != NULL) {
        *nl = '\0';
    }
    lv_textarea_set_text(s_host_ta, p);
    if (nl == NULL) {
        return;
    }
    p = nl + 1;

    /* port */
    line = p;
    nl = strchr(p, '\n');
    if (nl == NULL) {
        return;
    }
    *nl = '\0';
    lv_textarea_set_text(s_port_ta, line);
    p = nl + 1;

    /* user */
    line = p;
    nl = strchr(p, '\n');
    if (nl == NULL) {
        return;
    }
    *nl = '\0';
    lv_textarea_set_text(s_user_ta, line);
    p = nl + 1;

    /* password */
    line = p;
    nl = strchr(p, '\n');
    if (nl == NULL) {
        return;
    }
    *nl = '\0';
    lv_textarea_set_text(s_pass_ta, line);
    p = nl + 1;

    /* use_key */
    s_use_key = (atoi(p) != 0);
    lv_label_set_text(s_auth_lbl, s_use_key ? "认证：公钥" : "认证：密码");
    ui_ds_btn_set_style(s_auth_btn, s_use_key ? UI_DS_BTN_PRIMARY : UI_DS_BTN_SECONDARY);
}

static void load_wifi_cfg(void)
{
    char ssid[64] = {0};
    char pass[80] = {0};
    int rt = 0;

    /* 返回 1 表示取到凭据，0 无凭据，<0 参数/KV 错误 */
    rt = net_app_load_cfg(ssid, sizeof(ssid), pass, sizeof(pass));
    if (rt <= 0) {
        return;
    }
    lv_textarea_set_text(s_ssid_ta, ssid);
    lv_textarea_set_text(s_wpass_ta, pass);
}

/* ---------- 状态行 ---------- */

/* 性能优化：status_refresh 由 500ms 定时器无条件调用，但设置页静止时三项文本
 * （Wi-Fi / 密钥 / 内存）几乎不变，无条件 lv_label_set_text 会每 500ms 触发一次
 * 整页重绘。为每项缓存上次渲染文本，相同则跳过 set_text/invalidate——静止时
 * 设置页零重绘。文本变了才刷新。三个缓冲各自独立（长度差异大，复用同一缓冲
 * 需处理前缀，直接各留一份更直白）。内存项含动态数字，变化时才写。 */
static char s_wifi_txt[120] = {0};
static char s_key_txt[120] = {0};
static char s_mem_txt[48] = {0};

static void status_set_text(lv_obj_t *lbl, const char *txt, char *cache, size_t cache_sz)
{
    if (NULL == lbl) {
        return;
    }
    if (0 == strcmp(cache, txt)) {
        return; /* 文本未变：跳过 set_text（含 invalidate），静止页零重绘 */
    }
    snprintf(cache, cache_sz, "%s", txt);
    lv_label_set_text(lbl, txt);
}

static void status_refresh(void)
{
    NET_APP_STATE_E st = net_app_state();
    const char *ip = net_app_ip();
    const char *ssid = net_app_ssid();
    const char *pub = key_app_pubkey_line();
    char buf[120];
    uint32_t color = UI_COL_TEXT_MID;

    if (NET_APP_ONLINE == st) {
        color = UI_COL_OK;
    } else if (NET_APP_CONNECTING == st) {
        color = UI_COL_WARN;
    } else if (NET_APP_FAIL == st) {
        color = UI_COL_ERR_TEXT;
    }

    if (NULL == s_wifi_lbl) {
        return;
    }

    if (NULL == ip || '\0' == ip[0]) {
        ip = "-";
    }
    if (NULL != ssid && '\0' != ssid[0]) {
        snprintf(buf, sizeof(buf), "Wi-Fi：%s %s (%s)", ui_text_net_state(net_app_state_text()), ip,
                 ssid);
    } else {
        snprintf(buf, sizeof(buf), "Wi-Fi：%s %s", ui_text_net_state(net_app_state_text()), ip);
    }
    /* 阶段3-B：原 ui_text_fit(...,&lv_font_cjk_16,300) 需直引字体（ds_lint C4）。
     * 标签本身已 LV_LABEL_LONG_DOT（宽 314），像素级预截断交由 DOT 兜底，
     * 观感等价，同时去除本页最后一处字体直引。 */
    status_set_text(s_wifi_lbl, buf, s_wifi_txt, sizeof(s_wifi_txt));
    lv_obj_set_style_text_color(s_wifi_lbl, lv_color_hex(color), 0);

    if (NULL == pub || '\0' == pub[0]) {
        snprintf(buf, sizeof(buf), "密钥：未就绪");
        color = UI_COL_TEXT_MID;
    } else {
        snprintf(buf, sizeof(buf), "密钥：%.28s", pub);
        color = UI_COL_ACCENT;
    }
    status_set_text(s_key_lbl, buf, s_key_txt, sizeof(s_key_txt));
    lv_obj_set_style_text_color(s_key_lbl, lv_color_hex(color), 0);

    /* 波 1：内存只读行（原状态栏右侧迁入）。格式沿用状态栏旧文案（字表已
     * 核对）：内存=SRAM 空闲，斜杠后=PSRAM 空闲；三级灰只读，不可交互 */
    if (NULL != s_mem_lbl) {
        /* SRAM 空闲按 k、PSRAM 空闲按 M：两个都按 k 时约 16 个字符，108px 宽
         * 的标签装不下，真机上整行被省略成"内…" */
        snprintf(buf, sizeof(buf), "内存 %dk/%dM",
                 (int)(tal_system_get_free_heap_size() / 1024),
                 (int)(tal_psram_get_free_heap_size() / (1024 * 1024)));
        status_set_text(s_mem_lbl, buf, s_mem_txt, sizeof(s_mem_txt));
    }
    gw_avail_refresh(); /* v0.13：网关可用状态行（在线/未连接/检测中） */
}

static void status_timer_cb(lv_timer_t *t)
{
    (void)t;
    status_refresh();
    gw_test_poll();    /* v0.13：轮询网关测连结果（无进行中时轻量 no-op） */
}

/* ---------- 事件 ---------- */

/* P2-1（复查 36）：键盘顶在屏幕 y=284（480 - KBD_H 196，见 ui_kbd.c）。页面
 * 内容区从 y=68 起，页内 y>216 的输入框弹键盘后会被整块盖住。聚焦时若输入框
 * 底边在键盘顶之下，把 page 滚到"底边露在键盘上方"——LVGL 只保证对象在页
 * 视口内可见，不知道软键盘区域，需本层补。滚动量受页面最大行程约束（本页
 * 内容 554/视口 412 → 142），网关令牌框（页内 280..308）需 92，可达。 */
#define SET_KBD_TOP_ABS 284 /* 480 - 196（ui_kbd.c KBD_H） */

static void ta_focus_cb(lv_event_t *e)
{
    lv_obj_t *ta = (lv_obj_t *)lv_event_get_target(e);
    lv_obj_t *page = NULL;

    ui_kbd_bind(ta);

    page = (NULL != ta) ? lv_obj_get_parent(ta) : NULL;
    if (NULL != page) {
        lv_area_t a;

        lv_obj_get_coords(ta, &a);
        if (a.y2 > SET_KBD_TOP_ABS) {
            /* 正值向下滚：内容上移，输入框底边露在键盘上方（留 4px 余量） */
            lv_obj_scroll_by(page, 0, a.y2 - SET_KBD_TOP_ABS + 4, LV_ANIM_OFF);
        }
    }
}

static void auth_cb(lv_event_t *e)
{
    (void)e;
    s_use_key = !s_use_key;
    lv_label_set_text(s_auth_lbl, s_use_key ? "认证：公钥" : "认证：密码");
    ui_ds_btn_set_style(s_auth_btn, s_use_key ? UI_DS_BTN_PRIMARY : UI_DS_BTN_SECONDARY);
    msg_set(s_use_key ? "认证方式：公钥" : "认证方式：密码", UI_COL_TEXT_MID);
}

static void save_cb(lv_event_t *e)
{
    char ssid[64] = {0};
    char wpass[80] = {0};
    SSH_CFG_T cfg;
    char kv[SSH_CFG_KV_LEN];
    int rt = 0;
    int krt = 0;

    (void)e;

    text_copy(ssid, sizeof(ssid), s_ssid_ta);
    text_copy(wpass, sizeof(wpass), s_wpass_ta);

    /* 没填 SSID 时只存 SSH 配置，避免 net_app_save_cfg 报参数错误 */
    if ('\0' != ssid[0]) {
        rt = net_app_save_cfg(ssid, wpass);
    } else {
        rt = 1;
    }

    cfg_from_ui(&cfg);
    snprintf(kv, sizeof(kv), "%s\n%u\n%s\n%s\n%d", cfg.host, (unsigned)cfg.port, cfg.user,
             cfg.password, cfg.use_key ? 1 : 0);
    /* 凭据含 SSH 密码：经 cfg_store 落盘；if_changed 避免"打开→保存"空写 flash */
    krt = cfg_store_set_cred_if_changed(SSH_CFG_KV_KEY, kv, strlen(kv));

    if (0 != krt) {
        msg_set("保存失败：存储写入出错", UI_COL_ERR_TEXT);
        PR_ERR("SET save failed: kv=%d", krt);
    } else if (0 != rt) {
        msg_set("已保存 SSH，Wi-Fi 未填", UI_COL_WARN);
        PR_NOTICE("SET saved ssh_cfg only: host=%s port=%u", cfg.host, (unsigned)cfg.port);
    } else {
        msg_set("已保存 Wi-Fi 与 SSH", UI_COL_OK);
        PR_NOTICE("SET saved: ssid=%s host=%s port=%u key=%d", ssid, cfg.host, (unsigned)cfg.port,
                  cfg.use_key ? 1 : 0);
    }
    status_refresh();
}

static void wifi_cb(lv_event_t *e)
{
    char ssid[64] = {0};
    char wpass[80] = {0};
    int rt = 0;

    (void)e;

    text_copy(ssid, sizeof(ssid), s_ssid_ta);
    text_copy(wpass, sizeof(wpass), s_wpass_ta);
    if ('\0' == ssid[0]) {
        msg_set("请先填 SSID", UI_COL_WARN);
        return;
    }

    rt = net_app_wifi_connect(ssid, wpass);
    if (0 == rt) {
        msg_set("Wi-Fi 连接中…", UI_COL_WARN);
        PR_NOTICE("SET wifi connect: %s", ssid);
    } else {
        msg_set("Wi-Fi 连接失败", UI_COL_ERR_TEXT);
        PR_ERR("SET wifi connect failed: %d", rt);
    }
    status_refresh();
}

/* 忘记（清 Wi-Fi 凭据）的执行体：confirm_show 确认后才走到这里 */
static void forget_apply(void)
{
    int rt = net_app_forget();

    if (0 != rt) {
        msg_set("忘记失败：存储删除出错", UI_COL_ERR_TEXT);
        PR_ERR("SET forget wifi failed: %d", rt);
    } else {
        if (NULL != s_ssid_ta) {
            lv_textarea_set_text(s_ssid_ta, "");
        }
        if (NULL != s_wpass_ta) {
            lv_textarea_set_text(s_wpass_ta, "");
        }
        msg_set("已忘记该网络，不再自动重连", UI_COL_OK);
        PR_NOTICE("SET wifi forgotten");
    }
    status_refresh();
}

/* 波 2b：清凭据不可逆，加二次确认（UI_MODAL 规范） */
static void forget_cb(lv_event_t *e)
{
    (void)e;
    confirm_show("确认清除 Wi-Fi 凭据？清除后不再自动重连该网络。", "确认忘记", forget_apply);
}

static void ai_chat_cb(lv_event_t *e)
{
    (void)e;
    ui_chat_open();
}

static void ai_cfg_cb(lv_event_t *e)
{
    (void)e;
    ui_chat_open_cfg();
}

static void bt_cb(lv_event_t *e)
{
    (void)e;
    ui_bt_open();
}

static void wifi_scan_cb(lv_event_t *e)
{
    (void)e;
    ui_wifi_open();
}

static void ssh_cb(lv_event_t *e)
{
    SSH_CFG_T cfg;

    (void)e;

    if (0 != ui_settings_apply_cfg(&cfg)) {
        msg_set("请先填 HOST", UI_COL_WARN);
        return;
    }

    if (0 != ssh_client_open(&cfg)) {
        msg_set("SSH 连接失败", UI_COL_ERR_TEXT);
        PR_ERR("SET ssh open failed: %s:%u", cfg.host, (unsigned)cfg.port);
    } else {
        msg_set("SSH 连接中…", UI_COL_WARN);
        PR_NOTICE("SET ssh open: %s:%u user=%s key=%d", cfg.host, (unsigned)cfg.port, cfg.user,
                  cfg.use_key ? 1 : 0);
    }
    status_refresh();
}

/* 重置密钥的执行体：confirm_show 确认后才走到这里 */
static void reset_key_apply(void)
{
    int drt = 0;

    /* key_app.h 没有暴露 key_app_reset()：按其头文件约定，私钥存在 KV "ssh_key_ec"，
     * 删掉它并提示重启，key_app_init() 下次启动会重新生成并打印新公钥 */
    if (0 != key_app_init()) {
        msg_set("密钥初始化失败，未重置", UI_COL_ERR_TEXT);
        PR_ERR("SET key init failed, cannot reset");
        return;
    }

    drt = cfg_store_set_cred("ssh_key_ec", NULL, 0); /* len=0 → 删除该凭据 */
    if (CFG_STORE_OK != drt) {
        msg_set("密钥重置失败", UI_COL_ERR_TEXT);
        PR_ERR("SET key reset failed: %d", drt);
    } else {
        msg_set("密钥已删除，重启后请重新添加公钥", UI_COL_WARN);
        PR_NOTICE("SET key deleted from kv, reboot to regenerate and re-add the pubkey");
    }
    status_refresh();
}

/* 波 2b：删私钥不可逆（本机登录凭据全失效），加二次确认（UI_MODAL 规范） */
static void reset_key_cb(lv_event_t *e)
{
    (void)e;
    confirm_show("确认重置密钥？删除后需重新添加公钥，重启生效。", "确认重置", reset_key_apply);
}

/* ---------- v0.13 ECS 服务网关分组 ---------- */

/* 测连按钮启用/禁用视觉切换（阶段3-B：按钮已是 ui_ds 组件，禁用态由
 * ui_ds_btn_set_enabled 统一承载——灰底/弱字/清 CLICKABLE；启用恢复 TEAL） */
static void gw_test_btn_set(bool en)
{
    ui_ds_btn_set_enabled(s_gw_test_btn, en);
}

/* 取网关输入（host/token），host 必填 */
static bool gw_inputs(char *host, size_t host_len, char *token, size_t token_len)
{
    text_copy(host, host_len, s_gw_host_ta);
    text_copy(token, token_len, s_gw_token_ta);
    return ('\0' != host[0]);
}

/* 测连执行体：发 PING（gen 记账，轮询据此判定完成） */
static void gw_test_apply(void)
{
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];
    int rt = 0;

    if (!gw_inputs(host, sizeof(host), token, sizeof(token))) {
        msg_set("请先填网关地址", UI_COL_WARN);
        return;
    }
    /* 凭据先落 KV：测连也要带 token（服务端 401 判定），保存与测连解耦，
     * 这样用户"只测连不保存"也能验证 token 是否正确 */
    if ('\0' != token[0]) {
        (void)gw_cfg_save(NULL, token);
    }
    rt = gw_ping();
    if (0 == rt) {
        s_gw_testing = true;
        gw_test_btn_set(false);
        if (NULL != s_gw_test_lbl) {
            lv_label_set_text(s_gw_test_lbl, "测连中");
        }
        msg_set("网关测连中…", UI_COL_WARN);
    } else {
        msg_set("网关忙，请稍后再试", UI_COL_WARN);
    }
}

/* 轮询测连结果（500ms 定时器，LVGL 线程）：状态从 BUSY 落定后取快照显示 */
static void gw_test_poll(void)
{
    gw_status_t st;
    char buf[120];

    if (!s_gw_testing) {
        return;
    }
    gw_status(&st);
    if (GW_BUSY == st.state) {
        return; /* 仍在跑 */
    }
    /* 完成/失败：还原按钮 + 显示人话结果 */
    s_gw_testing = false;
    gw_ack(); /* 消费快照后回 IDLE（契约 §9：DONE/ERROR → IDLE） */
    gw_test_btn_set(true);
    if (NULL != s_gw_test_lbl) {
        lv_label_set_text(s_gw_test_lbl, "测连");
    }
    if ('\0' != st.err_text[0]) {
        /* 有错误文案 → 展示失败原因（err_text 优先） */
        snprintf(buf, sizeof(buf), "网关连接失败（%s）", st.err_text);
        msg_set(buf, UI_COL_ERR_TEXT);
    } else if (GW_DONE == st.state) {
        snprintf(buf, sizeof(buf), "网关在线，耗时 %u ms", (unsigned)st.elapsed_ms);
        msg_set(buf, UI_COL_OK);
    } else {
        snprintf(buf, sizeof(buf), "网关连接失败");
        msg_set(buf, UI_COL_ERR_TEXT);
    }
}

/* 可用状态行刷新（随 status_refresh 调）：在线绿/离线灰/未配置中灰 */
static void gw_avail_refresh(void)
{
    if (NULL == s_gw_avail_lbl) {
        return;
    }
    if (s_gw_testing) {
        lv_label_set_text(s_gw_avail_lbl, "网关：检测中");
        lv_obj_set_style_text_color(s_gw_avail_lbl, lv_color_hex(UI_COL_WARN), 0);
        return;
    }
    if (gw_available()) {
        lv_label_set_text(s_gw_avail_lbl, "网关：在线");
        lv_obj_set_style_text_color(s_gw_avail_lbl, lv_color_hex(UI_COL_OK), 0);
    } else {
        lv_label_set_text(s_gw_avail_lbl, "网关：未连接");
        lv_obj_set_style_text_color(s_gw_avail_lbl, lv_color_hex(UI_COL_TEXT_MID), 0);
    }
}

static void gw_test_cb(lv_event_t *e)
{
    (void)e;
    gw_test_apply();
}

/* 保存网关配置（host + 可选 token），即时生效 */
static void gw_save_cb(lv_event_t *e)
{
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];

    (void)e;
    if (!gw_inputs(host, sizeof(host), token, sizeof(token))) {
        msg_set("请先填网关地址", UI_COL_WARN);
        return;
    }
    if (0 != gw_cfg_save(host, ('\0' != token[0]) ? token : NULL)) {
        msg_set("网关保存失败：存储出错", UI_COL_ERR_TEXT);
        PR_ERR("SET gw save failed");
        return;
    }
    msg_set("网关配置已保存，即时生效", UI_COL_OK);
    PR_NOTICE("SET gw saved: host=%s token=%s", host, ('\0' != token[0]) ? "set" : "kept");
    gw_avail_refresh();
}

/* 指纹重置执行体：confirm 确认后清 gw_pin */
static void gw_forget_pin_apply(void)
{
    gw_forget_pin();
    msg_set("网关指纹已清除，下次连接重新固定", UI_COL_WARN);
}

static void gw_reset_pin_cb(lv_event_t *e)
{
    (void)e;
    confirm_show("清除网关证书指纹？下次连接将重新固定新证书指纹。", "确认清除",
                 gw_forget_pin_apply);
}

/* 从 KV 回填网关 HOST/TOKEN
 *
 * 掩码铁律（阶段 2-B）：输入框只回填真值，遮挡交给控件的 password 模式
 * （s_gw_token_ta 已设 lv_textarea_set_password_mode）。绝不把 "********"
 * 写进输入框——否则保存/测连会把它当真 token 落盘，静默毁掉凭据（审计 06/09
 * 号 P1）。清空输入框表示"保持原值"：gw_cfg_save 对空 token 不写。 */
static void load_gw_cfg(void)
{
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];

    if (0 != gw_cfg_load(host, sizeof(host), token, sizeof(token))) {
        return;
    }
    if (NULL != s_gw_host_ta && '\0' != host[0]) {
        lv_textarea_set_text(s_gw_host_ta, host);
    }
    if (NULL != s_gw_token_ta && '\0' != token[0]) {
        lv_textarea_set_text(s_gw_token_ta, token); /* password 模式显示为圆点 */
    }
}

/* ---------- 息屏策略 ---------- */

static void power_labels_refresh(void)
{
    char buf[32];
    uint32_t m = ui_power_idle_min();

    if (NULL != s_idle_lbl) {
        if (0 == m) {
            snprintf(buf, sizeof(buf), "息屏：关");
        } else {
            snprintf(buf, sizeof(buf), "息屏：%u分", (unsigned)m);
        }
        lv_label_set_text(s_idle_lbl, buf);
    }
    if (NULL != s_exempt_lbl) {
        snprintf(buf, sizeof(buf), "免息屏：%s", ui_power_exempt_enabled() ? "开" : "关");
        lv_label_set_text(s_exempt_lbl, buf);
    }
}

/* 波 2b：亮度滑条实时生效（直调 ui_power 的 set_bright_ext；0=息屏不在范围） */
static void bright_slider_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    int v = (int)lv_slider_get_value(slider);

    (void)e;

    if (v < 40) {
        v = 40;
    } else if (v > 100) {
        v = 100;
    }
    ui_power_set_bright_ext((uint8_t)v);
    if (NULL != s_bright_lbl) {
        lv_label_set_text_fmt(s_bright_lbl, "亮度 %d%%", v);
    }
}

static void idle_cb(lv_event_t *e)
{
    static const uint32_t opts[] = {0, 1, 3, 5, 10, 30};
    uint32_t cur = ui_power_idle_min();
    uint32_t next = opts[0];
    int n = (int)(sizeof(opts) / sizeof(opts[0]));

    (void)e;

    for (int i = 0; i < n; i++) {
        if (opts[i] == cur) {
            next = opts[(i + 1) % n];
            break;
        }
    }
    ui_power_set_idle_min(next);
    power_labels_refresh();
    msg_set((0 == next) ? "息屏已关闭" : "息屏时间已更新", UI_COL_TEXT_MID);
}

static void exempt_cb(lv_event_t *e)
{
    bool on = !ui_power_exempt_enabled();

    (void)e;

    ui_power_set_exempt_enabled(on);
    power_labels_refresh();
    msg_set(on ? "录音/VNC 时保持亮屏" : "已关闭免息屏，录音/VNC 也会息屏", UI_COL_TEXT_MID);
}

/* ---------- 铃声音量（惊艳包 B）---------- */

static void bellvol_lbl_refresh(void)
{
    if (0xFF == s_bell_vol) {
        return;
    }
    if (NULL != s_bellvol_lbl) {
        char buf[24];

        snprintf(buf, sizeof(buf), "%s", BELL_VOL_NAME[s_bell_vol]);
        lv_label_set_text(s_bellvol_lbl, buf);
    }
}

/* 点按循环切换：安静 → 标准 → 最大 → 安静…；KV 立即写，下一声铃即生效 */
static void bellvol_cb(lv_event_t *e)
{
    uint8_t next;

    (void)e;

    next = (s_bell_vol >= 2) ? 0 : (uint8_t)(s_bell_vol + 1);
    s_bell_vol = next;
    {
        char buf[4];

        snprintf(buf, sizeof(buf), "%u", (unsigned)next);
        if (0 != tal_kv_set(BELL_VOL_KV_KEY, (const uint8_t *)buf, strlen(buf))) {
            PR_ERR("SET bell vol save failed");
        }
    }
    bellvol_lbl_refresh();
    msg_set("铃声音量已更新，下一声响铃生效", UI_COL_TEXT_MID);
}

uint32_t ui_settings_bell_gain_pct(void)
{
    if (0xFF == s_bell_vol) {
        /* lazy 读 KV（任意线程首调；见头文件并发注释）：限长解析同 sleepbox 惯例 */
        uint8_t *val = NULL;
        size_t len = 0;

        s_bell_vol = 1; /* 默认标准（无 KV / 脏值） */
        if (0 == tal_kv_get(BELL_VOL_KV_KEY, &val, &len) && NULL != val && len > 0) {
            char num[8];
            int v;

            size_t n = (len < sizeof(num) - 1) ? len : (sizeof(num) - 1);

            memcpy(num, val, n);
            num[n] = '\0';
            tal_kv_free(val);
            v = atoi(num);
            if (v >= 0 && v <= 2) {
                s_bell_vol = (uint8_t)v;
            }
        }
        PR_DEBUG("SET bell vol loaded: %u", s_bell_vol);
    }
    return BELL_VOL_GAIN[s_bell_vol];
}

/* ---------- 对外接口 ---------- */

lv_obj_t *ui_settings_create(lv_obj_t *page)
{
    lv_obj_t *lbl = NULL;
    static const char *row_names[6] = {"SSID", "Wi-Fi密码", "HOST", "端口", "用户", "密码"};
    lv_obj_t **row_tas[6] = {&s_ssid_ta, &s_wpass_ta, &s_host_ta, &s_port_ta, &s_user_ta, &s_pass_ta};
    int y = 2; /* 布局游标（P0-5）：分组依次累加，不再硬编码绝对 y；页高 412
                * 装不下的尾部随页滚动可达（总内容高 554，行程 142） */

    /* P0-5：页改可滚动（仅竖向 + 常显滚动条）。v0.13 按 480 页高排布而内容区
     * 实际 412 且不可滚动，row2/row3/提示行被整行裁剪——蓝牙/AI 对话/Wi-Fi
     * 扫描入口功能级消失、row2 成"有色无字"假按钮条。现配置区压在 0..410
     * 不滚动即可用，三行操作钮与提示行滚动可达 */
    lv_obj_add_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(page, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(page, LV_SCROLLBAR_MODE_ON);
    /* P1-3 附加（复查 36）：page_new 做了 remove_style_all，主题默认滚动条样式
     * 一并被剥离，LV_SCROLLBAR_MODE_ON 实际画不出可见条——用户没有"下面还有
     * 内容"的提示。这里显式给滚动条 part 尺寸/颜色/圆角，保证可发现性。 */
    lv_obj_set_style_width(page, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(page, 2, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(page, lv_color_hex(UI_COL_TEXT_LO), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(page, LV_OPA_60, LV_PART_SCROLLBAR);

    /* 状态行置顶（波 2b：底部腾给操作区，wifi / key 两行只读） */
    s_wifi_lbl = label_new(page, "Wi-Fi：未连接 -", UI_COL_TEXT_MID);
    lv_obj_set_pos(s_wifi_lbl, 6, y);
    lv_obj_set_width(s_wifi_lbl, SET_W - 12);
    lv_label_set_long_mode(s_wifi_lbl, LV_LABEL_LONG_DOT);
    y += SET_LINE_H + 2; /* → 20 */

    s_key_lbl = label_new(page, "密钥：-", UI_COL_ACCENT);
    lv_obj_set_pos(s_key_lbl, 6, y);
    lv_obj_set_width(s_key_lbl, SET_W - 12);
    lv_label_set_long_mode(s_key_lbl, LV_LABEL_LONG_DOT);
    y += SET_LINE_H + 6; /* → 42：输入区起点（原 SET_INPUT_Y0） */

    /* 6 个输入行：左标签 + 右文本框，点文本框弹软键盘（行高 28，同波 2b） */
    for (int i = 0; i < 6; i++) {
        int ry = y + i * SET_ROW_H;

        lbl = label_new(page, row_names[i], UI_COL_TEXT_MID);
        lv_obj_set_pos(lbl, 6, ry + 6);
        lv_obj_set_width(lbl, SET_LABEL_W);

        *row_tas[i] = ta_new(page, 6 + SET_LABEL_W + 4, ry, SET_W - (6 + SET_LABEL_W + 4) - 6, SET_TA_H);
        lv_obj_add_event_cb(*row_tas[i], ta_focus_cb, LV_EVENT_FOCUSED, NULL);
        /* 两个密码框（Wi-Fi 密码 / SSH 密码）打码，不把明文摆在屏幕上。
         * LVGL 会让刚输入的那个字符短暂明文显示，小键盘上够看清 */
        if (1 == i || 5 == i) {
            lv_textarea_set_password_mode(*row_tas[i], true);
        }
    }
    lv_textarea_set_text(s_port_ta, "22");
    y += 6 * SET_ROW_H + 8; /* → 218：与最后一行输入框留 8px，按钮行不再紧贴密码框 */

    /* P1-3（复查 36）：动作行（保存/Wi-Fi/SSH/忘记）上移到 6 输入行之后——
     * v0.13 网关组加入后游标在亮度行已到 412 折叠线，动作行整行落在 412
     * 之下（首屏完全不可见、需盲滑才能看到保存）。现在顺序：
     * 输入(6行 42..210) → 动作行(210..250) → 网关组(252..368) →
     * 铃音量(370..410) → 亮度/免息屏(412..452，滚动可达) → row3 → 跳转行。
     * 首屏不滚动即可见：保存/Wi-Fi/SSH/忘记、网关地址/令牌/可用态与
     * 测连/保存网关/指纹重置、铃声音量。取舍：亮度/免息屏（低频、可滚动）
     * 让位给保存与网关入口；总内容高 554 不变，滚动行程仍 142。
     * 网关输入框随之上移（令牌页内 y=280..308），配合 ta_focus_cb 的
     * 键盘让位滚动，P2-1（令牌框被键盘遮）一并解决。 */
    btn_new(page, 6, y, 84, UI_TOUCH_MIN, "保存", UI_DS_BTN_PRIMARY, save_cb);
    btn_new(page, 94, y, 80, UI_TOUCH_MIN, "Wi-Fi", UI_DS_BTN_TEAL, wifi_cb);
    btn_new(page, 178, y, 62, UI_TOUCH_MIN, "SSH", UI_DS_BTN_PURPLE, ssh_cb);
    btn_new(page, 244, y, 70, UI_TOUCH_MIN, "忘记", UI_DS_BTN_WARN, forget_cb);
    y += SET_BTN_STEP; /* → 252：网关组起点 */

    /* v0.13 ECS 服务网关组：HOST / TOKEN 两行输入（沿用 SSH 输入行风格）。
     * TOKEN 走 password 掩码，只进 KV 不回显明文；保存即时生效。可用状态行
     * （在线/未连接/检测中）占独立一行——复核 19：旧版压在令牌框下半部叠字；
     * 测连结果复用底部 msg 行 + 500ms 定时器轮询。
     * 字表：网关地址令牌测连指纹重置已核对（font_audit 通过）。 */
    {
        int gw_w = SET_W - (6 + SET_LABEL_W + 4) - 6;

        lbl = label_new(page, "网关地址", UI_COL_ACCENT);
        lv_obj_set_pos(lbl, 6, y + 6);
        lv_obj_set_width(lbl, SET_LABEL_W);
        s_gw_host_ta = ta_new(page, 6 + SET_LABEL_W + 4, y, gw_w, SET_TA_H);
        lv_textarea_set_max_length(s_gw_host_ta, GW_HOST_MAX);
        lv_obj_add_event_cb(s_gw_host_ta, ta_focus_cb, LV_EVENT_FOCUSED, NULL);
        y += SET_ROW_H; /* → 280 */

        lbl = label_new(page, "令牌", UI_COL_ACCENT);
        lv_obj_set_pos(lbl, 6, y + 6);
        lv_obj_set_width(lbl, SET_LABEL_W);
        s_gw_token_ta = ta_new(page, 6 + SET_LABEL_W + 4, y, gw_w, SET_TA_H);
        lv_textarea_set_password_mode(s_gw_token_ta, true);
        lv_textarea_set_max_length(s_gw_token_ta, GW_TOKEN_MAX);
        lv_obj_add_event_cb(s_gw_token_ta, ta_focus_cb, LV_EVENT_FOCUSED, NULL);
        y += SET_ROW_H; /* → 308 */

        s_gw_avail_lbl = label_new(page, "网关：未连接", UI_COL_TEXT_MID);
        lv_obj_set_pos(s_gw_avail_lbl, 6, y + 2);
        lv_obj_set_width(s_gw_avail_lbl, 200);
        lv_label_set_long_mode(s_gw_avail_lbl, LV_LABEL_LONG_DOT);
        y += SET_LINE_H + 4; /* → 328 */

        s_gw_test_btn = btn_new(page, 6, y, 84, UI_TOUCH_MIN, "测连", UI_DS_BTN_TEAL, gw_test_cb);
        s_gw_test_lbl = lv_obj_get_child(s_gw_test_btn, 0);
        btn_new(page, 96, y, 96, UI_TOUCH_MIN, "保存网关", UI_DS_BTN_PRIMARY, gw_save_cb);
        btn_new(page, 198, y, 116, UI_TOUCH_MIN, "指纹重置", UI_DS_BTN_WARN, gw_reset_pin_cb);
        y += SET_BTN_STEP; /* → 370 */
    }

    /* 铃声音量行（v0.12.1 惊艳包 B）：左标签动态显示当前档 + 点按循环切换钮
     * （与息屏钮同交互）。消费点为 kitchen/pomo 到点铃与留言提示音
     * （audio_app_play_extern_vol 统一缩放）；白噪音（sleepbox 自有三档）
     * 与备忘录回放不受影响。复核 19：旧版硬编码 y302 压住亮度滑条（仅余
     * 8px 可拖），游标累加后随组推进，不再叠压 */
    {
        /* 左侧固定标签"铃声音量"，右侧按钮直接显示当前档位（点按循环）——与下面
         * "认证：密码""息屏：5分"两钮同一交互。旧版把"铃声音量：标准"整句塞进
         * 78px 的标签里，真机上折成两行 */
        lbl = label_new(page, "铃声音量", UI_COL_TEXT_MID);
        lv_obj_set_pos(lbl, 6, y + 12);
        s_bellvol_btn = btn_new(page, 88, y, 132, UI_TOUCH_MIN, "标准", UI_DS_BTN_TEAL,
                                bellvol_cb);
        s_bellvol_lbl = lv_obj_get_child(s_bellvol_btn, 0);
        ui_settings_bell_gain_pct(); /* lazy 读 KV 初始化档位缓存 */
        bellvol_lbl_refresh();
        y += SET_BTN_STEP; /* → 412 */
    }

    /* 亮度行（波 2b 新增）：滑条 40~100%，拖动实时生效；0=息屏不在范围。
     * 免息屏开关同排收纳（屏显功耗三控件：亮度/息屏/免息屏 分两行）。
     * P1-3 后本行位于 412 折叠线下（滚动 42px 可达），首屏优先给保存/网关。
     * 左标签动态显示当前百分比："亮度 100%"（%为 ASCII，字表 0x20-0x7E 已含） */
    s_bright_lbl = label_new(page, "亮度 100%", UI_COL_TEXT_MID);
    lv_obj_set_pos(s_bright_lbl, 6, y + 12);
    lv_obj_set_width(s_bright_lbl, 78);
    lv_label_set_long_mode(s_bright_lbl, LV_LABEL_LONG_DOT);

    s_bright_slider = lv_slider_create(page);
    lv_obj_set_pos(s_bright_slider, 88, y);
    /* 滑条 118 宽（88..206）：滑到最右时圆钮右缘约 218，不再压到 x=224 的免息屏钮
     * （原 132 宽时圆钮探到 232，真机上盖住按钮左缘） */
    lv_obj_set_size(s_bright_slider, 118, UI_TOUCH_MIN);
    lv_slider_set_range(s_bright_slider, 40, 100);
    {
        int cur = (int)ui_power_brightness();

        if (cur < 40 || cur > 100) {
            cur = UI_POWER_BRIGHT_FULL; /* 默认 100；DIM/OFF 态读到的低值不进滑条 */
        }
        lv_slider_set_value(s_bright_slider, cur, LV_ANIM_OFF);
        lv_label_set_text_fmt(s_bright_lbl, "亮度 %d%%", cur);
    }
    lv_obj_add_event_cb(s_bright_slider, bright_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);

    s_exempt_btn = btn_new(page, 224, y, 90, UI_TOUCH_MIN, "免息屏：开", UI_DS_BTN_SECONDARY,
                           exempt_cb);
    s_exempt_lbl = lv_obj_get_child(s_exempt_btn, 0);
    y += SET_BTN_STEP; /* → 454：折叠线以下（row3/跳转行/提示行滚动可达） */

    /* 动作行（保存/Wi-Fi/SSH/忘记）已按 P1-3 上移到 6 输入行之后（y=210），
     * 这里不再重复创建——首屏不滚动即可见保存入口。 */

    /* 认证切换 / 息屏循环 / 重置密钥（危险钮：二次确认弹窗，说明随弹窗展示） */
    s_auth_btn = btn_new(page, 6, y, 100, UI_TOUCH_MIN, "认证：密码", UI_DS_BTN_SECONDARY, auth_cb);
    s_auth_lbl = lv_obj_get_child(s_auth_btn, 0);
    s_idle_btn = btn_new(page, 110, y, 96, UI_TOUCH_MIN, "息屏：5分", UI_DS_BTN_SECONDARY, idle_cb);
    s_idle_lbl = lv_obj_get_child(s_idle_btn, 0);
    btn_new(page, 210, y, 104, UI_TOUCH_MIN, "重置密钥", UI_DS_BTN_DANGER, reset_key_cb);
    y += SET_BTN_STEP; /* → 496 */

    /* 跳转行：AI 对话 / AI 配置 / 蓝牙 / Wi-Fi 扫描（都走全屏覆盖层，不新增页签）。
     * P0-5：此行旧版 y434 整颗在 412 容器外（蓝牙面板全仓唯一入口随之消失），
     * 游标重排后滚动可达（滚到 s=142 时窗口 142..554 覆盖本行 496..536）。
     * 阶段3-B：蓝牙钮原色 0x0e7490（色板外 cyan-700，审计 10 号 P1）收编为
     * PURPLE——与 AI 配置/SSH/远程类"连接协议"语义同档，色板内唯一取值。 */
    btn_new(page, 6, y, 74, UI_TOUCH_MIN, "AI 对话", UI_DS_BTN_PRIMARY, ai_chat_cb);
    btn_new(page, 84, y, 74, UI_TOUCH_MIN, "AI 配置", UI_DS_BTN_PURPLE, ai_cfg_cb);
    btn_new(page, 162, y, 52, UI_TOUCH_MIN, "蓝牙", UI_DS_BTN_PURPLE, bt_cb);
    btn_new(page, 218, y, 96, UI_TOUCH_MIN, "Wi-Fi 扫描", UI_DS_BTN_TEAL, wifi_scan_cb);
    y += SET_BTN_STEP; /* → 538 */

    /* 底部一行：左=最近一次操作结果，右=内存只读（波 1 迁入文案，零新增字） */
    s_msg_lbl = label_new(page, "点输入框即可输入", UI_COL_TEXT_LO);
    lv_obj_set_pos(s_msg_lbl, 6, y);
    lv_obj_set_width(s_msg_lbl, 196);
    lv_label_set_long_mode(s_msg_lbl, LV_LABEL_LONG_DOT);

    s_mem_lbl = label_new(page, "内存 0k/0k", UI_COL_TEXT_LO);
    lv_obj_set_pos(s_mem_lbl, 206, y);
    lv_obj_set_width(s_mem_lbl, 108);
    lv_label_set_long_mode(s_mem_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_mem_lbl, LV_TEXT_ALIGN_RIGHT, 0);

    load_wifi_cfg();
    load_ssh_cfg();
    load_gw_cfg();
    power_labels_refresh();
    status_refresh();
    lv_timer_create(status_timer_cb, 500, NULL);

    PR_NOTICE("SET page ready: fields=6, kv key=%s", SSH_CFG_KV_KEY);

    return page;
}

void ui_settings_on_show(void)
{
    status_refresh();
}

void ui_settings_on_hide(void)
{
    /* RESIDENT 页切走只做键盘清理（wave3b 真机修复 §3）：键盘是挂在活动
     * 屏幕根上的全局组件，本页不留 on_hide 时切页后键盘仍显示且 s_ta 悬垂
     * 指向本页输入框——别的页底部被键盘遮挡、按键字符打进隐藏页。unbind
     * 同时清 textarea/raw 两种绑定并隐藏；回本页时点输入框 focus 重新
     * bind（ta_focus_cb），行为不变。TERM/VNC 的 raw 回调在其 on_show 里
     * 重设（__app_switch_to 先 hide 后 show），此处清理不影响它们 */
    ui_kbd_unbind();

    /* P3-4（复查 36）：确认框的 scrim 挂在 lv_screen_active()（屏幕级，不是
     * 页根），on_hide 不关会残留在新页之上遮住整屏。confirm_close 幂等，
     * 无弹窗时安全空操作。 */
    confirm_close();
}
