/**
 * @file ui_settings.c
 * @brief P4 SET 页：Wi-Fi / SSH 字段 + AUTH 开关 + SAVE/WIFI/SSH/RESET KEY
 *
 * SSH 配置除写入 KV（host\nport\nuser\npass\nuse_key）外，还供 TERM 页
 * 通过 ui_settings_apply_cfg() 取用，避免 TERM 重复解析。
 */

#include "ui_settings.h"
#include "ui_font.h"
#include "ui_text.h"
#include "ui_kbd.h"
#include "ui_power.h"
#include "ui_chat.h"
#include "ui_bt.h"
#include "ui_wifi.h"
#include "net_app.h"
#include "key_app.h"
#include "tal_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SET_W        320
#define SET_ROW_H    36
#define SET_TA_H     32
#define SET_LABEL_W  76

#define SSH_CFG_KV_KEY "ssh_cfg"
#define SSH_CFG_KV_LEN 256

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

static bool s_use_key = false;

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

static lv_obj_t *ta_new(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *ta = lv_textarea_create(parent);

    lv_obj_set_pos(ta, x, y);
    lv_obj_set_size(ta, w, h);
    lv_obj_set_style_bg_color(ta, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(ta, lv_color_hex(0xe5e7eb), 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(0x2563eb), 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_radius(ta, 5, 0);
    lv_obj_set_style_pad_all(ta, 4, 0);
    lv_obj_set_style_text_font(ta, &lv_font_cjk_16, 0);
    lv_textarea_set_one_line(ta, true);

    return ta;
}

static lv_obj_t *btn_new(lv_obj_t *parent, int x, int y, int w, int h, const char *text, uint32_t bg,
                         lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl = NULL;

    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x4b5f7d), LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, 5, 0);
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
        lv_label_set_text(s_auth_lbl, s_use_key ? "认证:公钥" : "认证:密码");
    }
    if (NULL != s_auth_btn) {
        lv_obj_set_style_bg_color(s_auth_btn, lv_color_hex(s_use_key ? 0x7c3aed : 0x334155), 0);
    }
    msg_set("已切换目标主机", 0x94a3b8);
}

lv_obj_t *ui_settings_selftest_ta(void)
{
    /* P2 键盘自测借用 host 框（见 ui_settings.h 注释）：调用方负责恢复原文本 */
    return s_host_ta;
}

/* 从 KV 的 host\nport\nuser\npass\nuse_key 恢复界面 */
static void load_ssh_cfg(void)
{
    uint8_t *val = NULL;
    size_t len = 0;
    char buf[SSH_CFG_KV_LEN + 1];
    size_t n = 0;

    if (0 != tal_kv_get(SSH_CFG_KV_KEY, &val, &len)) {
        return;
    }
    if (NULL == val || len == 0) {
        if (val != NULL) {
            tal_kv_free(val);
        }
        return;
    }

    n = (len < SSH_CFG_KV_LEN) ? len : SSH_CFG_KV_LEN;
    memcpy(buf, val, n);
    buf[n] = '\0';
    tal_kv_free(val);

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
    lv_label_set_text(s_auth_lbl, s_use_key ? "认证:公钥" : "认证:密码");
    lv_obj_set_style_bg_color(s_auth_btn, lv_color_hex(s_use_key ? 0x7c3aed : 0x334155), 0);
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

static void status_refresh(void)
{
    NET_APP_STATE_E st = net_app_state();
    const char *ip = net_app_ip();
    const char *ssid = net_app_ssid();
    const char *pub = key_app_pubkey_line();
    char buf[120];
    char fit[120];
    uint32_t color = 0x94a3b8;

    if (NET_APP_ONLINE == st) {
        color = 0x4ade80;
    } else if (NET_APP_CONNECTING == st) {
        color = 0xfbbf24;
    } else if (NET_APP_FAIL == st) {
        color = 0xf87171;
    }

    if (NULL == s_wifi_lbl) {
        return;
    }

    if (NULL == ip || '\0' == ip[0]) {
        ip = "-";
    }
    if (NULL != ssid && '\0' != ssid[0]) {
        snprintf(buf, sizeof(buf), "Wi-Fi: %s %s (%s)", ui_text_net_state(net_app_state_text()), ip,
                 ssid);
    } else {
        snprintf(buf, sizeof(buf), "Wi-Fi: %s %s", ui_text_net_state(net_app_state_text()), ip);
    }
    ui_text_fit(fit, sizeof(fit), buf, &lv_font_cjk_16, 300);
    lv_label_set_text(s_wifi_lbl, fit);
    lv_obj_set_style_text_color(s_wifi_lbl, lv_color_hex(color), 0);

    if (NULL == pub || '\0' == pub[0]) {
        snprintf(buf, sizeof(buf), "密钥: 未就绪");
        color = 0x94a3b8;
    } else {
        snprintf(buf, sizeof(buf), "密钥: %.28s", pub);
        color = 0x7dd3fc;
    }
    lv_label_set_text(s_key_lbl, buf);
    lv_obj_set_style_text_color(s_key_lbl, lv_color_hex(color), 0);
}

static void status_timer_cb(lv_timer_t *t)
{
    (void)t;
    status_refresh();
}

/* ---------- 事件 ---------- */

static void ta_focus_cb(lv_event_t *e)
{
    ui_kbd_bind((lv_obj_t *)lv_event_get_target(e));
}

static void auth_cb(lv_event_t *e)
{
    (void)e;
    s_use_key = !s_use_key;
    lv_label_set_text(s_auth_lbl, s_use_key ? "认证:公钥" : "认证:密码");
    lv_obj_set_style_bg_color(s_auth_btn, lv_color_hex(s_use_key ? 0x7c3aed : 0x334155), 0);
    msg_set(s_use_key ? "认证方式: 公钥" : "认证方式: 密码", 0x94a3b8);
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
    krt = tal_kv_set(SSH_CFG_KV_KEY, (const uint8_t *)kv, strlen(kv));

    if (0 != krt) {
        msg_set("保存失败：存储写入出错", 0xf87171);
        PR_ERR("SET save failed: kv=%d", krt);
    } else if (0 != rt) {
        msg_set("已保存 SSH，Wi-Fi 未填", 0xfbbf24);
        PR_NOTICE("SET saved ssh_cfg only: host=%s port=%u", cfg.host, (unsigned)cfg.port);
    } else {
        msg_set("已保存 Wi-Fi 与 SSH", 0x4ade80);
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
        msg_set("请先填 SSID", 0xfbbf24);
        return;
    }

    rt = net_app_wifi_connect(ssid, wpass);
    if (0 == rt) {
        msg_set("Wi-Fi 连接中…", 0xfbbf24);
        PR_NOTICE("SET wifi connect: %s", ssid);
    } else {
        msg_set("Wi-Fi 连接失败", 0xf87171);
        PR_ERR("SET wifi connect failed: %d", rt);
    }
    status_refresh();
}

static void forget_cb(lv_event_t *e)
{
    int rt = 0;

    (void)e;

    rt = net_app_forget();
    if (0 != rt) {
        msg_set("忘记失败：存储删除出错", 0xf87171);
        PR_ERR("SET forget wifi failed: %d", rt);
    } else {
        if (NULL != s_ssid_ta) {
            lv_textarea_set_text(s_ssid_ta, "");
        }
        if (NULL != s_wpass_ta) {
            lv_textarea_set_text(s_wpass_ta, "");
        }
        msg_set("已忘记该网络，不再自动重连", 0x4ade80);
        PR_NOTICE("SET wifi forgotten");
    }
    status_refresh();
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
        msg_set("请先填 HOST", 0xfbbf24);
        return;
    }

    if (0 != ssh_client_open(&cfg)) {
        msg_set("SSH 连接失败", 0xf87171);
        PR_ERR("SET ssh open failed: %s:%u", cfg.host, (unsigned)cfg.port);
    } else {
        msg_set("SSH 连接中…", 0xfbbf24);
        PR_NOTICE("SET ssh open: %s:%u user=%s key=%d", cfg.host, (unsigned)cfg.port, cfg.user,
                  cfg.use_key ? 1 : 0);
    }
    status_refresh();
}

static void reset_key_cb(lv_event_t *e)
{
    int drt = 0;

    (void)e;

    /* key_app.h 没有暴露 key_app_reset()：按其头文件约定，私钥存在 KV "ssh_key_ec"，
     * 删掉它并提示重启，key_app_init() 下次启动会重新生成并打印新公钥 */
    if (0 != key_app_init()) {
        msg_set("密钥初始化失败，未重置", 0xf87171);
        PR_ERR("SET key init failed, cannot reset");
        return;
    }

    drt = tal_kv_del("ssh_key_ec");
    if (0 != drt) {
        msg_set("密钥重置失败", 0xf87171);
        PR_ERR("SET key reset failed: %d", drt);
    } else {
        msg_set("密钥已删除，重启后请重新添加公钥", 0xfbbf24);
        PR_NOTICE("SET key deleted from kv, reboot to regenerate and re-add the pubkey");
    }
    status_refresh();
}

/* ---------- 息屏策略 ---------- */

static void power_labels_refresh(void)
{
    char buf[32];
    uint32_t m = ui_power_idle_min();

    if (NULL != s_idle_lbl) {
        if (0 == m) {
            snprintf(buf, sizeof(buf), "息屏:关");
        } else {
            snprintf(buf, sizeof(buf), "息屏:%u分", (unsigned)m);
        }
        lv_label_set_text(s_idle_lbl, buf);
    }
    if (NULL != s_exempt_lbl) {
        snprintf(buf, sizeof(buf), "免息屏:%s", ui_power_exempt_enabled() ? "开" : "关");
        lv_label_set_text(s_exempt_lbl, buf);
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
    msg_set((0 == next) ? "息屏已关闭" : "息屏时间已更新", 0x94a3b8);
}

static void exempt_cb(lv_event_t *e)
{
    bool on = !ui_power_exempt_enabled();

    (void)e;

    ui_power_set_exempt_enabled(on);
    power_labels_refresh();
    msg_set(on ? "录音/VNC 时保持亮屏" : "已关闭免息屏，录音/VNC 也会息屏", 0x94a3b8);
}

/* ---------- 对外接口 ---------- */

lv_obj_t *ui_settings_create(lv_obj_t *page)
{
    lv_obj_t *lbl = NULL;
    static const char *row_names[6] = {"SSID", "Wi-Fi密码", "HOST", "端口", "用户", "密码"};
    lv_obj_t **row_tas[6] = {&s_ssid_ta, &s_wpass_ta, &s_host_ta, &s_port_ta, &s_user_ta, &s_pass_ta};

    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);

    /* 6 个输入行：左标签 + 右文本框，点文本框弹软键盘 */
    for (int i = 0; i < 6; i++) {
        int y = i * SET_ROW_H + 2;

        lbl = label_new(page, row_names[i], &lv_font_cjk_16, 0x94a3b8);
        lv_obj_set_pos(lbl, 6, y + 8);
        lv_obj_set_width(lbl, SET_LABEL_W);

        *row_tas[i] = ta_new(page, 6 + SET_LABEL_W + 4, y, SET_W - (6 + SET_LABEL_W + 4) - 6, SET_TA_H);
        lv_obj_add_event_cb(*row_tas[i], ta_focus_cb, LV_EVENT_FOCUSED, NULL);
    }
    lv_textarea_set_text(s_port_ta, "22");

    /* AUTH 开关 + SAVE / WIFI / SSH */
    s_auth_btn = btn_new(page, 6, 216, 86, 34, "认证:密码", 0x334155, auth_cb);
    s_auth_lbl = lv_obj_get_child(s_auth_btn, 0);
    btn_new(page, 96, 216, 50, 34, "保存", 0x2563eb, save_cb);
    btn_new(page, 150, 216, 54, 34, "Wi-Fi", 0x0f766e, wifi_cb);
    btn_new(page, 208, 216, 52, 34, "SSH", 0x7c3aed, ssh_cb);
    btn_new(page, 264, 216, 50, 34, "忘记", 0xb45309, forget_cb);

    /* RESET KEY + 提示 */
    btn_new(page, 6, 254, 120, 32, "重置密钥", 0xdc2626, reset_key_cb);
    lbl = label_new(page, "重置后需重新添加公钥", &lv_font_cjk_16, 0x64748b);
    lv_obj_set_pos(lbl, 132, 262);

    /* 状态行：wifi / key / 最近一次操作结果 */
    s_wifi_lbl = label_new(page, "Wi-Fi: 未连接 -", &lv_font_cjk_16, 0x94a3b8);
    lv_obj_set_pos(s_wifi_lbl, 6, 296);
    lv_obj_set_width(s_wifi_lbl, SET_W - 12);
    lv_label_set_long_mode(s_wifi_lbl, LV_LABEL_LONG_DOT);

    s_key_lbl = label_new(page, "密钥: -", &lv_font_cjk_16, 0x7dd3fc);
    lv_obj_set_pos(s_key_lbl, 6, 320);
    lv_obj_set_width(s_key_lbl, SET_W - 12);
    lv_label_set_long_mode(s_key_lbl, LV_LABEL_LONG_DOT);

    s_msg_lbl = label_new(page, "点输入框即可输入", &lv_font_cjk_16, 0x64748b);
    lv_obj_set_pos(s_msg_lbl, 6, 344);
    lv_obj_set_width(s_msg_lbl, SET_W - 12);
    lv_label_set_long_mode(s_msg_lbl, LV_LABEL_LONG_DOT);

    /* 息屏策略：时间循环 + 豁免开关 */
    s_idle_btn = btn_new(page, 6, 356, 140, 24, "息屏:5分", 0x334155, idle_cb);
    s_idle_lbl = lv_obj_get_child(s_idle_btn, 0);
    s_exempt_btn = btn_new(page, 152, 356, 162, 24, "免息屏:开", 0x334155, exempt_cb);
    s_exempt_lbl = lv_obj_get_child(s_exempt_btn, 0);

    /* AI 对话 / AI 配置 / 蓝牙 / Wi-Fi：都走全屏覆盖层，不新增页签 */
    btn_new(page, 6, 386, 74, 24, "AI 对话", 0x2563eb, ai_chat_cb);
    btn_new(page, 82, 386, 74, 24, "AI 配置", 0x7c3aed, ai_cfg_cb);
    btn_new(page, 158, 386, 74, 24, "蓝牙", 0x0e7490, bt_cb);
    btn_new(page, 234, 386, 80, 24, "Wi-Fi 扫描", 0x0f766e, wifi_scan_cb);

    load_wifi_cfg();
    load_ssh_cfg();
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
}
