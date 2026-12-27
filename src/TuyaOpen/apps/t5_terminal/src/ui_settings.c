/**
 * @file ui_settings.c
 * @brief SET 页（r3）：中心页分组导航 + 子页（Wi-Fi/网关/显示/关于/备份与恢复，
 *        另挂扫描/对话/AI 配置/蓝牙四个外部提供的页壳）
 *
 * r12：SSH 连接子页删除——SSH 主机管理统一在 SSH 终端页（ui_term 主机列表），
 * 全局 "ssh_cfg" KV 的读写由终端页经 cfg_store 直接完成，不再经本页。
 *
 * 布局（r3 中心页 + 子页）：页不再是一张长滚动页。中心页（hub，320x412）=
 * 标题"设置" + 两组 ui_ds_nav_row 卡片（Wi-Fi/服务网关/AI 助手/蓝牙、
 * 显示与声音/关于，每行"名称……状态 >"）+ 底部操作结果行；子页
 * = ui_ds_page_shell 骨架（返回键 → sub_close），body 为竖向弹性列，
 * 初始隐藏。控件仍只在 ui_settings_create 里创建一次，子页切换只做
 * 挪容器/显隐（sub_open/sub_close）。
 * 键盘避让：密码类输入行在键盘顶（屏幕 y=264）之下，聚焦时 ta_focus_cb 沿
 * 祖先找可滚动的 body 滚动让位。500ms 定时器同时刷新中心页行值
 * （hub_refresh，文本没变不重绘）。
 */

#include "ui_settings.h"
#include "ui_font.h"
#include "ui_text.h"
#include "ui_kbd.h"
#include "ui_power.h"
#include "ui_chat.h"
#include "ui_bt.h"
#include "bt_app.h"   /* r3：中心页蓝牙行状态（bt_app_enabled） */
#include "llm_client.h" /* r3：中心页 AI 行状态（llm_has_key） */
#include "ui_wifi.h"
#include "gateway_client.h"
#include "net_app.h"
#include "cfg_backup.h" /* r13：配置与凭据加密备份到 TF 卡 */
#include "fs_app.h" /* r3：关于页存储空间（fs_app_space 总量/可用） */
#include "ui_theme.h" /* 波 1：设计令牌（内存信息行由状态栏迁入本页） */
#include "ui_ds.h"    /* 阶段3-B：标签/文本框/按钮统一走 ui_ds 工厂 */
#include "tal_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SET_W         320
#define SET_HUB_H     412 /* 中心页高（480 - 状态栏 28 - 标签栏 40） */
#define SET_CARD_W    296 /* 320 - 2*UI_PAD_PAGE */
#define SET_NAV_H     UI_DS_NAV_H /* 中心页导航行高 48 */
#define SET_FORM_H    48  /* 子页表单行高：左标签 + 右输入框（40 高） */
#define SET_FLBL_W    88  /* 表单行左标签宽 */
#define SET_TA_H      40  /* 输入框高（触控档） */
/* 关于页版本号：与 app_default.config 的 CONFIG_PROJECT_VERSION 同步
 * （构建产物名 t5_terminal_0.13.0 同源），工程无运行时可读版本宏 */
#define SET_VERSION_STR "0.13.0"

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

static lv_obj_t *s_msg_lbl = NULL;
static lv_obj_t *s_wifi_lbl = NULL;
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
/* “中文输入”开关（KV ime_cn，默认关）：控制键盘层云输入法激活 */
static lv_obj_t *s_ime_btn = NULL;
static lv_obj_t *s_ime_lbl = NULL;

/* ---------- r4a2：AI 配置子页（key/服务/模型 + 指纹重置 + 清空对话/保存）---------- */
static lv_obj_t *s_ai_key_ta = NULL;    /* API 密钥（掩码，永不回填，留空=不修改） */
static lv_obj_t *s_ai_host_ta = NULL;
static lv_obj_t *s_ai_model_ta = NULL;
static lv_obj_t *s_ai_pin_lbl = NULL;   /* 证书指纹值标签（已固定/未设置） */
static bool s_ai_cfg_from_chat = false; /* 配置页来源：true=从对话页进入（返回回对话页） */

/* ---------- r3：中心页（hub）+ 子页（shell）导航结构 ----------
 * 控件仍只建一次（ui_settings_create 内），改的是挂载容器与显隐：hub 常驻
 * 分组列表；子页 = ui_ds_page_shell 骨架（back=UI_DS_BACK_CB → sub_close）。
 * 打开 = 隐 hub + 显子页 + msg 行挪到子页 body 底部；关闭逆向。
 * r12：SET_SUB_SSH 删除（SSH 主机管理在终端页），其后枚举值前移。 */
typedef enum {
    SET_SUB_WIFI = 0,
    SET_SUB_GW,
    SET_SUB_DISP,
    SET_SUB_ABOUT,
    SET_SUB_WIFI_SCAN, /* r4a1：Wi-Fi 扫描列表（ui_wifi 提供） */
    SET_SUB_CHAT,      /* r4a2：AI 助手对话子页（ui_chat 提供页壳） */
    SET_SUB_AI_CFG,    /* r4a2：AI 配置子页（本文件表单自建） */
    SET_SUB_BT,        /* r4a3：蓝牙子页（ui_bt 提供页壳） */
    SET_SUB_BACKUP,    /* r13：备份与恢复（配置加密备份到 TF 卡） */
    SET_SUB_N
} set_sub_e;

#define SET_NAV_N 7 /* 中心页行数：4 + 3（显示与声音/备份与恢复/关于） */

static lv_obj_t *s_hub = NULL;                  /* 中心页容器 320x412 */
static lv_obj_t *s_nav_row[SET_NAV_N] = {0};    /* 中心页 6 行 */
static char s_hub_txt[SET_NAV_N][24] = {{0}};   /* 行状态值缓存（没变不重绘） */
static ui_ds_page_t *s_sub_pg[SET_SUB_N] = {0}; /* 子页 shell */
static lv_obj_t *s_sub_body[SET_SUB_N] = {0};   /* 子页 body（flex 列） */
static int s_sub_cur = -1;                      /* 当前子页，-1=中心页 */

static lv_obj_t *s_about_ver_lbl = NULL; /* 关于页：版本 / 存储空间（只读） */
static lv_obj_t *s_about_fs_lbl = NULL;

/* 前向声明（实现见网关事件段；status_refresh/定时器先于其定义使用） */
static void gw_avail_refresh(void);
static void gw_test_poll(void);
static void sub_close(void); /* 子页返回（ui_ds_page_shell cfg.on_back） */
static void hub_refresh(void); /* 中心页行状态（status_timer_cb 先于定义使用） */
static void kbd_pad_apply(bool on); /* C2：键盘态 body 底部内边距（sub_close 先于定义使用） */
static void bk_page_open(void); /* r13：进备份子页触发卡/文件状态查询 */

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

    /* one_line 模式会把高度改成内容高（LV_SIZE_CONTENT，真机实测 30）：
     * 重设回调用方高度（r3 表单输入框统一 40 触控档）；上下 pad 取
     * (40-行高20-上下边框2)/2=9，单行文本在 40 高框内垂直居中 */
    lv_obj_set_height(ta, h);
    lv_obj_set_style_pad_top(ta, 9, 0);
    lv_obj_set_style_pad_bottom(ta, 9, 0);
    lv_obj_set_style_pad_left(ta, 4, 0);
    lv_obj_set_style_pad_right(ta, 4, 0);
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

/* ---------- 取文本框内容，并把换行替换成空格（KV 用 '\n' 分隔字段） ---------- */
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

static void msg_clear(void); /* R3：前向声明（msg_timer_cb 先于其定义使用） */

static lv_timer_t *s_msg_timer = NULL; /* R3：提示行自动消失的一次性定时器 */

/* R3：3.5s 到点清提示行；repeat_count=1，触发后 LVGL 已自删定时器，指针置空
 * 防悬垂。定时器随 RESIDENT 页常驻，无需额外清理 */
static void msg_timer_cb(lv_timer_t *t)
{
    (void)t;
    s_msg_timer = NULL;
    msg_clear();
}

static void msg_set(const char *text, uint32_t color)
{
    if (NULL == s_msg_lbl) {
        return;
    }
    lv_label_set_text(s_msg_lbl, text);
    lv_obj_set_style_text_color(s_msg_lbl, lv_color_hex(color), 0);
    lv_obj_remove_flag(s_msg_lbl, LV_OBJ_FLAG_HIDDEN);
    if (NULL != s_msg_timer) {
        lv_timer_reset(s_msg_timer); /* R3：连续提示重新计时 */
    } else {
        s_msg_timer = lv_timer_create(msg_timer_cb, 3500, NULL);
        lv_timer_set_repeat_count(s_msg_timer, 1);
    }
}

/* B1：提示行默认隐藏，只在操作有结果时由 msg_set 点亮；进/退子页清残留 */
static void msg_clear(void)
{
    if (NULL == s_msg_lbl) {
        return;
    }
    lv_label_set_text(s_msg_lbl, "");
    lv_obj_add_flag(s_msg_lbl, LV_OBJ_FLAG_HIDDEN);
}

/* ---------- 配置 ---------- */

lv_obj_t *ui_settings_wifi_ssid_ta(void)
{
    /* P2 键盘自测借用 Wi-Fi SSID 框（见 ui_settings.h 注释）：调用方负责
     * 恢复原文本，不触发保存 */
    return s_ssid_ta;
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

    /* r3b D5：状态词 + IP（SSID 就在上方输入框里不再重复；IP 为空只显示状态词）。
     * r4a1b P3：FAIL 态给可操作诊断（旧扫描页丢失的提示迁回） */
    if (NET_APP_FAIL == st) {
        uint32_t rc = net_app_reconnect_count();

        if (rc > 0) {
            snprintf(buf, sizeof(buf), "连接失败 %u 次，重试中（请检查密码）", (unsigned)rc);
        } else {
            snprintf(buf, sizeof(buf), "连接失败，正在重试（请检查密码）");
        }
    } else if (NULL != ip && '\0' != ip[0]) {
        snprintf(buf, sizeof(buf), "%s %s", ui_text_net_state(net_app_state_text()), ip);
    } else {
        snprintf(buf, sizeof(buf), "%s", ui_text_net_state(net_app_state_text()));
    }
    /* 阶段3-B：原 ui_text_fit(...,&lv_font_cjk_16,300) 需直引字体（ds_lint C4）。
     * 标签本身已 LV_LABEL_LONG_DOT（宽 314），像素级预截断交由 DOT 兜底，
     * 观感等价，同时去除本页最后一处字体直引。 */
    status_set_text(s_wifi_lbl, buf, s_wifi_txt, sizeof(s_wifi_txt));
    lv_obj_set_style_text_color(s_wifi_lbl, lv_color_hex(color), 0);

    /* 波 1：内存只读行（原状态栏右侧迁入）。格式沿用状态栏旧文案（字表已
     * 核对）：内存=SRAM 空闲，斜杠后=PSRAM 空闲；三级灰只读，不可交互 */
    if (NULL != s_mem_lbl) {
        /* SRAM 空闲按 k、PSRAM 空闲按 M：两个都按 k 时约 16 个字符，108px 宽
         * 的标签装不下，真机上整行被省略成"内…" */
        snprintf(buf, sizeof(buf), "%dk / %dM",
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
    hub_refresh();     /* r3：中心页行状态（hub 隐藏时只更新缓存/隐藏标签） */
    gw_test_poll();    /* v0.13：轮询网关测连结果（无进行中时轻量 no-op） */
}

/* ---------- r3：中心页行状态（文本没变不重绘，同 status_set_text 口径） ---------- */

static void hub_set(int idx, const char *txt)
{
    if (0 == strcmp(s_hub_txt[idx], txt)) {
        return; /* 文本没变：跳过（含 invalidate），静止页零重绘 */
    }
    snprintf(s_hub_txt[idx], sizeof(s_hub_txt[0]), "%s", txt);
    ui_ds_nav_row_set_value(s_nav_row[idx], txt);
}

static void hub_refresh(void)
{
    char buf[64];

    hub_set(0, (NET_APP_ONLINE == net_app_state()) ? "已连接" : "未连接");
    /* r12：SSH 连接行删除（主机管理在 SSH 终端页），后续行前移一位 */
    hub_set(1, gw_available() ? "已连接" : "未连接");
    hub_set(2, llm_has_key() ? "已配置" : "未配置");
    hub_set(3, bt_app_enabled() ? "开" : "关");
    snprintf(buf, sizeof(buf), "亮度 %d%%", (int)ui_power_brightness());
    hub_set(4, buf);
    /* 行 5（备份与恢复）/行 6（关于）无状态值 */
}

/* ---------- r3：子页显隐（中心页 ↔ 子页；控件与回调不动，只挪 msg 行） ---------- */

static void sub_close(void)
{
    if (s_sub_cur < 0 || NULL == s_sub_pg[s_sub_cur]) {
        return;
    }
    if (SET_SUB_WIFI_SCAN == s_sub_cur) {
        ui_wifi_on_hide(); /* r4a1：离开扫描页停 500ms 扫描定时器 */
    }
    if (SET_SUB_CHAT == s_sub_cur) {
        ui_chat_on_hide(); /* r4a2：离开对话页停定时器（生成中则取消，同旧 chat_close） */
    }
    if (SET_SUB_BT == s_sub_cur) {
        ui_bt_on_hide(); /* r4a3：离开蓝牙页停 400ms 刷新定时器 */
    }
    if (SET_SUB_BACKUP == s_sub_cur) {
        /* r13：离开备份页先关口令/确认弹窗并收键盘（弹窗挂在子页 root，
         * 页面隐藏后仍会随 root 一起不可见，但键盘是全局组件必须收） */
        ui_ds_page_on_hide(s_sub_pg[s_sub_cur]);
    }
    ui_kbd_unbind(); /* 子页输入框可能绑着键盘：回中心页前收起（同 on_hide 口径） */
    kbd_pad_apply(false); /* C4：键盘态加大的底部内边距复原 + body 回顶 */
    lv_obj_set_parent(s_msg_lbl, s_hub); /* 操作结果行挪回中心页底部 */
    lv_obj_set_pos(s_msg_lbl, UI_PAD_PAGE, 391); /* pos 复位（扫描页改过） */
    msg_clear(); /* B1：回中心页不带走子页残留提示 */
    lv_obj_remove_flag(s_hub, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_ds_page_root(s_sub_pg[s_sub_cur]), LV_OBJ_FLAG_HIDDEN);
    s_sub_cur = -1;
}

static void sub_open(int idx)
{
    if (idx < 0 || idx >= SET_SUB_N || NULL == s_sub_pg[idx] || s_sub_cur == idx) {
        return;
    }
    if (s_sub_cur >= 0) {
        sub_close(); /* 防御：已有子页开着先关（正常只有中心页/一个子页两态） */
    }
    lv_obj_set_parent(s_msg_lbl, s_sub_body[idx]); /* msg 行挪到子页 body 底部 */
    /* r4a1：扫描页 body 非 flex（ui_ds_list 绝对坐标），msg 行按 body 内
     * 坐标放底部（body 高 332）；其余子页 flex 接管位置，hub 坐标由
     * sub_close 复位，此处对 flex 子页设 pos 无副作用 */
    lv_obj_set_pos(s_msg_lbl, UI_PAD_PAGE,
                   (SET_SUB_WIFI_SCAN == idx || SET_SUB_BT == idx) ? 300 : 391);
    msg_clear(); /* B1：进入子页不带上一页残留提示 */
    lv_obj_scroll_to_y(s_sub_body[idx], 0, LV_ANIM_OFF); /* 上次滚动位置复位 */
    lv_obj_add_flag(s_hub, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(ui_ds_page_root(s_sub_pg[idx]), LV_OBJ_FLAG_HIDDEN);
    s_sub_cur = idx;
    if (SET_SUB_WIFI_SCAN == idx) {
        ui_wifi_on_show(); /* r4a1：进扫描页刷列表/自动扫描/起定时器 */
    }
    if (SET_SUB_CHAT == idx) {
        ui_chat_on_show(); /* r4a2：进对话页刷状态行/按钮、起 100ms 定时器 */
    }
    if (SET_SUB_BT == idx) {
        ui_bt_on_show(); /* r4a3：进蓝牙页刷开关/列表、起 400ms 定时器 */
    }
    if (SET_SUB_BACKUP == idx) {
        bk_page_open(); /* r13：进页重查卡/文件状态（插拔卡后状态会变） */
    }
}

/* 中心页导航行回调（ui_ds_btn_cb_t）：user_data = 子页枚举值 */
static void hub_nav_cb(void *ud)
{
    sub_open((int)(intptr_t)ud);
}

/* ---------- 事件 ---------- */

/* P2-1（复查 36）：键盘顶在屏幕 y=264（480 - KBD_H 216，见 ui_kbd.c）。r3b 起
 * 键盘让位统一为"锚点行"规则（C1-C4）：每个带输入框的子页登记末组按钮行为
 * 锚点（s_kbd_anchor）；聚焦时 kbd_pad_apply 先加大 body 底部内边距给行程，
 * 再按 need/limit 公式滚 body——锚点按钮行完整可见优先、聚焦框完整可见保底、
 * 聚焦框顶不滚出 body 顶为限。收起由 100ms 定时器检测 true→false 回弹。 */
/* 键盘顶/高度：开启中文输入时键盘总高 216+32（候选栏），顶 232；关闭时
 * 仍是 216/顶 264。运行时统一用 ui_kbd_top_y()/ui_kbd_height() 取值，
 * 确保不开中文输入的用户让位与改造前逐像素一致。 */
#define SET_KBD_TOP_ABS 232 /* 480 - 248（ui_kbd.c KBD_H 216 + 候选栏 32） */
#define SET_KBD_VIEW_BOT (ui_kbd_top_y() - 1) /* 键盘弹出时可视区底边（263/231） */
#define SET_KBD_H 248 /* 开启中文输入时的最大键盘高度（关闭时 216） */

static lv_obj_t *s_kbd_anchor[SET_SUB_N] = {0}; /* C1：各子页锚点（显示/关于页为 NULL） */
static lv_obj_t *s_kbd_hide[SET_SUB_N] = {0}; /* R1：键盘弹出时隐藏的状态行（Wi-Fi/网关页登记，其余 NULL） */
static bool s_kbd_vis_last = false; /* C4：上次键盘可见态（100ms 定时器判定） */
static int s_kbd_top_last = 0;      /* 上次键盘顶（IME 候选栏显隐会变 264/232） */

/* C2：键盘弹出期间给当前子页 body 加大底部内边距，给内容留出滚上来的行程；
 * 收起时恢复默认并回顶。中心页（s_sub_cur<0）无子页 body，直接忽略 */
static void kbd_pad_apply(bool on)
{
    int idx = s_sub_cur;
    lv_obj_t *hide = NULL;

    if (idx < 0 || NULL == s_sub_body[idx]) {
        return;
    }
    if (SET_SUB_CHAT == idx) {
        return; /* r4a2：对话页 body 自管键盘让位（flex 收缩），锚点/加 pad 机制不适用 */
    }
    /* 键盘高度动态：关中文输入 216 / 开且网关可用 248（含 32 候选栏） */
    lv_obj_set_style_pad_bottom(s_sub_body[idx],
                                on ? (UI_PAD_PAGE + ui_kbd_height() + UI_GAP) : UI_PAD_PAGE, 0);
    /* R1：键盘弹出时隐藏当前子页登记的状态行（Wi-Fi=s_wifi_lbl / 网关=
     * s_gw_avail_lbl，其余子页为 NULL），flex 重排后按钮行整行升入键盘上方
     * 可视区；status_refresh 照常写文本，与 HIDDEN 标志互不影响。收起时还原
     * （NULL 判空） */
    hide = s_kbd_hide[idx];
    if (NULL != hide) {
        if (on) {
            lv_obj_add_flag(hide, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(hide, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (on) {
        msg_clear(); /* R1：提示行也一并隐藏（防遮挡；下次 msg_set 重新点亮） */
    } else {
        lv_obj_scroll_to_y(s_sub_body[idx], 0, LV_ANIM_OFF);
    }
}

/* C4：键盘收起检测（100ms）：仅在子页打开时工作，键盘 true→false 时回弹 */
static void kbd_hide_timer_cb(lv_timer_t *t)
{
    bool vis = ui_kbd_is_visible();
    int top = vis ? ui_kbd_top_y() : 0;

    (void)t;
    if (s_sub_cur < 0) {
        s_kbd_vis_last = false;
        s_kbd_top_last = 0;
        return;
    }
    if (s_kbd_vis_last && !vis) {
        kbd_pad_apply(false);
    } else if (vis && top != s_kbd_top_last) {
        /* 键盘在屏期间中文输入开关/网关可用态变化 → 让位量随 232/264 更新 */
        kbd_pad_apply(true);
    }
    s_kbd_vis_last = vis;
    s_kbd_top_last = top;
}

static void ta_focus_cb(lv_event_t *e)
{
    lv_obj_t *ta = (lv_obj_t *)lv_event_get_target(e);
    lv_obj_t *scroller = NULL;
    lv_obj_t *anchor = NULL;
    lv_area_t a;
    lv_area_t body_a;
    int need = 0;
    int limit = 0;
    int need_floor = 0;
    int shift = 0;

    ui_kbd_bind(ta);
    kbd_pad_apply(true); /* C2：先给行程（pad_bottom +216），再算滚动量 */

    /* r3：输入框挂在子页 body 的表单行容器里（不是滚动容器本身），沿祖先
     * 链找最近的 LV_OBJ_FLAG_SCROLLABLE（= 子页 body），键盘让位滚它。
     * 从 parent 起查：textarea 自身默认带 SCROLLABLE（文本横向滚动用），
     * 真机 r3 教训——从 ta 起查会停在输入框自身、body 不滚 */
    for (scroller = (NULL != ta) ? lv_obj_get_parent(ta) : NULL; NULL != scroller;
         scroller = lv_obj_get_parent(scroller)) {
        if (lv_obj_has_flag(scroller, LV_OBJ_FLAG_SCROLLABLE)) {
            break;
        }
    }
    if (NULL == scroller) {
        return;
    }
    /* r4a1：聚焦先回顶，再让位——"从下面的输入框切到上面的输入框"时不被
     * 上次滚动量带偏（回顶后 pad 已在上一行 kbd_pad_apply(true) 生效） */
    lv_obj_scroll_to_y(scroller, 0, LV_ANIM_OFF);
    lv_obj_update_layout(scroller); /* pad 刚变过，取更新后的坐标 */

    anchor = (s_sub_cur >= 0 && s_sub_cur < SET_SUB_N) ? s_kbd_anchor[s_sub_cur] : NULL;
    lv_obj_get_coords(ta, &a);
    lv_obj_get_coords(scroller, &body_a);

    /* R1：need 让锚点按钮行底边离键盘顶 8px（状态行已藏、按钮行整行升入可视区） */
    if (NULL != anchor) {
        lv_area_t an;

        lv_obj_get_coords(anchor, &an);
        need = (int)an.y2 + 8 - SET_KBD_VIEW_BOT;
    }
    /* R1：保底行程 = 聚焦框完整可见（底边留 4px 余量），不滚出半截 */
    if ((int)a.y2 + 4 > SET_KBD_VIEW_BOT) {
        need_floor = (int)a.y2 + 4 - SET_KBD_VIEW_BOT;
    }
    /* 行程上限：聚焦框顶边不能滚出 body 顶（留 8px） */
    limit = (int)a.y1 - ((int)body_a.y1 + 8);
    /* R1：按钮行能整行露出才滚 need，否则只保聚焦框完整可见（键盘上方可视区
     * 160px 装不下整页内容时宁可不露按钮行，也不露半截） */
    shift = (need <= limit) ? need : need_floor;
    if (shift < 0) {
        shift = 0;
    }
    if (shift > 0) {
        /* LVGL9 scroll_by 的 dy 负值 = 内容上移；超出最大行程自动截断 */
        lv_obj_scroll_by(scroller, 0, -shift, LV_ANIM_OFF);
    }
}

/* r3b A1：Wi-Fi 页保存 = 写凭据 + 立即发起连接（原 save_cb 只存不连，用户
 * 填完点保存毫无反应）。net_app_wifi_connect 返回 tal_wifi_station_connect
 * 的返回值：0（OPRT_OK）=已发起，非 0=未能发起。
 * R2：配置没变且已在线时只保存不重连——同一 AP 重复 connect 底层立即返回
 * 失败，界面会先闪"连接失败"约 2.3s 才恢复"已联网" */
static void wifi_save_cb(lv_event_t *e)
{
    char ssid[64] = {0};
    char wpass[80] = {0};
    char old_ssid[64] = {0};
    char old_wpass[80] = {0};
    int rt = 0;

    (void)e;
    text_copy(ssid, sizeof(ssid), s_ssid_ta);
    text_copy(wpass, sizeof(wpass), s_wpass_ta);
    if ('\0' == ssid[0]) {
        msg_set("请先填写 SSID", UI_COL_WARN);
        return;
    }
    /* R2：已存凭据与界面值逐字相同且在线 → 只走保存（内部 if_changed，同值
     * 不真写 flash），不发起连接 */
    if (1 == net_app_load_cfg(old_ssid, sizeof(old_ssid), old_wpass, sizeof(old_wpass)) &&
        0 == strcmp(ssid, old_ssid) && 0 == strcmp(wpass, old_wpass) &&
        NET_APP_ONLINE == net_app_state()) {
        if (0 != net_app_save_cfg(ssid, wpass)) {
            msg_set("保存失败：存储写入出错", UI_COL_ERR_TEXT);
            PR_ERR("SET wifi save failed: kv write error");
            return;
        }
        msg_set("已保存", UI_COL_OK);
        PR_NOTICE("SET wifi saved (unchanged & online, no reconnect): ssid=%s", ssid);
        status_refresh();
        return;
    }
    if (0 != net_app_save_cfg(ssid, wpass)) {
        msg_set("保存失败：存储写入出错", UI_COL_ERR_TEXT);
        PR_ERR("SET wifi save failed: kv write error");
        return;
    }
    rt = net_app_wifi_connect(ssid, wpass);
    if (0 == rt) {
        msg_set("已保存，正在连接…", UI_COL_OK);
        PR_NOTICE("SET wifi saved and connecting: ssid=%s", ssid);
    } else {
        msg_set("已保存，但连接未能发起", UI_COL_WARN);
        PR_ERR("SET wifi connect not started: %d", rt);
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

/* ---------- r4a2：AI 对话子页接入 + AI 配置子页 ---------- */

/* 对话页"返回" → 设置中心页（shell on_back 直调） */
static void chat_back_cb(void)
{
    sub_close();
}

/* 对话页页头"配置" → AI 配置子页，记下来源（返回时回对话页） */
static void chat_cfg_cb(void)
{
    s_ai_cfg_from_chat = true;
    sub_open(SET_SUB_AI_CFG);
}

/* 配置页"返回"：从对话页进来的回对话页，否则回中心页（进入时置位、返回后清） */
static void ai_cfg_back_cb(void)
{
    if (s_ai_cfg_from_chat) {
        s_ai_cfg_from_chat = false;
        sub_open(SET_SUB_CHAT); /* sub_open 内部先 sub_close 当前页，无递归 */
    } else {
        sub_close();
    }
}

/* 保存：密钥框有内容才用新值，否则沿用已存密钥（密钥框永不回填，留空=不修改） */
static void ai_save_cb(lv_event_t *e)
{
    char key[LLM_KEY_MAX + 1] = {0};
    char host[LLM_HOST_MAX + 1] = {0};
    char model[LLM_MODEL_MAX + 1] = {0};
    const char *new_key = NULL;
    int rt = 0;

    (void)e;
    (void)llm_load_cfg(key, sizeof(key), host, sizeof(host), model, sizeof(model));

    new_key = (NULL != s_ai_key_ta) ? lv_textarea_get_text(s_ai_key_ta) : NULL;
    if (NULL != new_key && '\0' != new_key[0]) {
        snprintf(key, sizeof(key), "%s", new_key);
    }

    rt = llm_save_cfg(key,
                      (NULL != s_ai_host_ta) ? lv_textarea_get_text(s_ai_host_ta) : NULL,
                      (NULL != s_ai_model_ta) ? lv_textarea_get_text(s_ai_model_ta) : NULL);
    if (0 != rt) {
        msg_set("保存失败，请检查服务地址", UI_COL_ERR_TEXT);
        return;
    }
    msg_set("AI 配置已保存", UI_COL_OK);
    lv_textarea_set_text(s_ai_key_ta, ""); /* 已存 KV，框内不留明文 */
    lv_textarea_set_placeholder_text(s_ai_key_ta,
                                     llm_has_key() ? "已配置，留空则不修改" : "尚未配置");
    ui_chat_notify_cfg(); /* 对话页状态行同步（就绪/请先配置） */
}

/* 重置指纹执行体：confirm_show 确认后走到这里 */
static void ai_pin_reset_apply(void)
{
    llm_forget_pin();
    msg_set("证书指纹已重置", UI_COL_WARN);
    if (NULL != s_ai_pin_lbl) {
        lv_label_set_text(s_ai_pin_lbl,
                          ('\0' != llm_pin_text()[0]) ? "已固定" : "未设置");
    }
}

static void ai_pin_reset_cb(lv_event_t *e)
{
    (void)e;
    confirm_show("确认重置证书指纹？下次连接将重新固定。", "确认重置", ai_pin_reset_apply);
}

/* 清空对话执行体：confirm_show 确认后走到这里。
 * r4a3：删掉多余的 llm_clear_context()——ui_chat_clear() 内部已会调它。
 * 现在 ui_chat_clear() 调的是 llm_clear_history()（清多轮上下文，不动配置），
 * 语义没变，这里保持只转调。 */
static void ai_clear_apply(void)
{
    ui_chat_clear();
    msg_set("对话已清空", UI_COL_TEXT_MID);
}

static void ai_clear_cb(lv_event_t *e)
{
    (void)e;
    confirm_show("确认清空对话记录？", "确认清空", ai_clear_apply);
}

/* r4a3：蓝牙子页返回（ui_ds_page_shell cfg.on_back）→ 回设置中心页 */
static void bt_back_cb(void)
{
    sub_close();
}

/* r4a1：扫描页返回 → 切回 Wi-Fi 子页（不是中心页）。扫描页开着时
 * s_sub_cur == SET_SUB_WIFI_SCAN，sub_open(SET_SUB_WIFI) 走"先 sub_close
 * 再开"的既有路径，无递归（sub_close 按 s_sub_cur 关当前页，不碰新页） */
static void scan_back_cb(void)
{
    sub_open(SET_SUB_WIFI);
}

/* 扫描页点结果行：当前已连接的网络不改任何输入框；其余回填 SSID、清空
 * Wi-Fi 密码框后切回 Wi-Fi 子页（连接动作由用户点"保存"触发，既有逻辑） */
static void scan_pick_cb(int idx)
{
    NET_APP_AP_T ap;
    char buf[112];

    if (!net_app_scan_get(idx, &ap)) {
        return; /* 取不到结果：什么都不做 */
    }
    if (NET_APP_ONLINE == net_app_state() && 0 == strcmp(ap.ssid, net_app_ssid())) {
        sub_open(SET_SUB_WIFI);
        msg_set("已连接到此网络", UI_COL_OK);
        return;
    }
    if ('\0' == ap.ssid[0]) {
        /* r4a1b P4：隐藏网络 SSID 未知，回填会把 SSID 框清空还连带清密码——
         * 不改任何输入框，让用户在 Wi-Fi 子页手动输入 */
        sub_open(SET_SUB_WIFI);
        msg_set("隐藏网络请手动输入名称和密码", UI_COL_WARN);
        return;
    }
    lv_textarea_set_text(s_ssid_ta, ap.ssid);
    lv_textarea_set_text(s_wpass_ta, "");
    sub_open(SET_SUB_WIFI);
    if (0 == ap.security) {
        snprintf(buf, sizeof(buf), "已选 %.32s（开放网络），点「保存」即可连接", ap.ssid);
    } else {
        snprintf(buf, sizeof(buf), "已选 %.32s，请输入密码后点「保存」", ap.ssid);
    }
    msg_set(buf, UI_COL_WARN);
}

/* r9：扫描挪到 Wi-Fi 子页页头主操作槽（primary_cb 为无参签名）；
 * 本回调原仅内容区按钮一处使用，直接改签名，逻辑不变 */
static void wifi_scan_cb(void)
{
    sub_open(SET_SUB_WIFI_SCAN);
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

/* 可用状态行刷新（随 status_refresh 调）：在线绿/离线灰/检测中橙。
 * r3b D9：500ms 无条件 set_text 会让静止页整行重绘，改走 status_set_text
 * 文本判重 + 颜色判重，静止时零重绘 */
static char s_gw_avail_txt[24] = {0};
static uint32_t s_gw_avail_col = 0xFFFFFFFFu;

static void gw_avail_refresh(void)
{
    const char *txt = "网关：未连接";
    uint32_t color = UI_COL_TEXT_MID;

    if (NULL == s_gw_avail_lbl) {
        return;
    }
    if (s_gw_testing) {
        txt = "网关：检测中";
        color = UI_COL_WARN;
    } else if (gw_available()) {
        txt = "网关：在线";
        color = UI_COL_OK;
    }
    status_set_text(s_gw_avail_lbl, txt, s_gw_avail_txt, sizeof(s_gw_avail_txt));
    if (color != s_gw_avail_col) {
        s_gw_avail_col = color;
        lv_obj_set_style_text_color(s_gw_avail_lbl, lv_color_hex(color), 0);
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

/* 中文输入开关状态刷新：开=绿(SECONDARY→SUCCESS)，关=灰(SECONDARY) */
static void ime_sw_refresh(void)
{
    bool on = gw_ime_enabled();

    if (NULL != s_ime_lbl) {
        lv_label_set_text(s_ime_lbl, on ? "开" : "关");
    }
    if (NULL != s_ime_btn) {
        ui_ds_btn_set_style(s_ime_btn, on ? UI_DS_BTN_SUCCESS : UI_DS_BTN_SECONDARY);
    }
}

/* 点按切换并落 KV（ime_cn）：立即通知键盘层重新判定激活态 */
static void ime_sw_cb(lv_event_t *e)
{
    bool on = !gw_ime_enabled();

    (void)e;
    if (OPRT_OK != gw_ime_set_enabled(on)) {
        msg_set("保存失败：存储写入出错", UI_COL_ERR_TEXT);
        return;
    }
    ime_sw_refresh();
    msg_set(on ? "中文输入已开启" : "中文输入已关闭", UI_COL_OK);
    ui_kbd_ime_poll(); /* 键盘若开着，立即切换 216/248 几何与候选栏 */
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

    /* r3b D6：左标签承载名称，按钮只显示值；免息屏样式随开关同步 */
    if (NULL != s_idle_lbl) {
        if (0 == m) {
            snprintf(buf, sizeof(buf), "关");
        } else {
            snprintf(buf, sizeof(buf), "%u 分", (unsigned)m);
        }
        lv_label_set_text(s_idle_lbl, buf);
    }
    if (NULL != s_exempt_lbl) {
        bool on = ui_power_exempt_enabled();

        lv_label_set_text(s_exempt_lbl, on ? "开" : "关");
        ui_ds_btn_set_style(s_exempt_btn, on ? UI_DS_BTN_SUCCESS : UI_DS_BTN_SECONDARY);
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
        lv_label_set_text_fmt(s_bright_lbl, "%d%%", v); /* r3b D6：百分比单独标签 */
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

/* ---------- r3：中心页 + 子页布局工具 ---------- */

/* 透明无样式盒（显式宽高；hub/卡片/行容器；子件按坐标摆，不参与弹性布局） */
static lv_obj_t *box_new(lv_obj_t *parent, int w, int h)
{
    lv_obj_t *box = lv_obj_create(parent);

    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, w, h);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    return box;
}

/* 卡片：CARD 底 + BORDER 描边 + 圆角（中心页分组容器；clip_corner 裁掉
 * 行按下态在圆角处的直角溢出） */
static lv_obj_t *card_new(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *card = box_new(parent, w, h);

    lv_obj_set_pos(card, x, y);
    lv_obj_set_style_bg_color(card, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, UI_RADIUS, 0);
    lv_obj_set_style_clip_corner(card, true, 0);
    return card;
}

/* 只读状态行作为 flex 子项：占满行宽，DOT 截断 */
static lv_obj_t *line_new(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *lbl = label_new(parent, text, color);

    lv_obj_set_width(lbl, LV_PCT(100));
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    return lbl;
}

/* 表单行（flex 子项，高 48）：左标签(88, TEXT_MID) + 右输入框(40 高，
 * 占其余宽)。pw=true 打密码掩码。聚焦弹键盘 + 滚动让位走 ta_focus_cb */
static lv_obj_t *form_row(lv_obj_t *parent, const char *name, lv_obj_t **ta_out, bool pw)
{
    lv_obj_t *row = box_new(parent, LV_PCT(100), SET_FORM_H);
    lv_obj_t *lbl = label_new(row, name, UI_COL_TEXT_MID);
    lv_obj_t *ta = ta_new(row, SET_FLBL_W + UI_GAP, 4, SET_CARD_W - SET_FLBL_W - UI_GAP,
                          SET_TA_H);

    lv_obj_set_pos(lbl, 0, 16);
    lv_obj_set_width(lbl, SET_FLBL_W);
    lv_obj_add_event_cb(ta, ta_focus_cb, LV_EVENT_FOCUSED, NULL);
    if (pw) {
        lv_textarea_set_password_mode(ta, true);
    }
    if (NULL != ta_out) {
        *ta_out = ta;
    }
    return row;
}

/* 按钮行：普通容器（按钮按坐标摆）作为 flex 子项，高 40 */
static lv_obj_t *btn_row_new(lv_obj_t *parent)
{
    return box_new(parent, LV_PCT(100), UI_DS_BTN_H);
}

/* 建一个子页骨架：ui_ds_page_shell（标题 + 返回键）+ 竖向弹性列 body，
 * 根容器初始隐藏。cfg 字符串为引用语义（字面量常量串）。
 * r4a2：on_back 参数化（AI 配置页返回要去向随来源，其余子页固定 sub_close）。
 * r9：primary_text/primary_cb 参数化页头主操作槽（仅 Wi-Fi 子页传"扫描"，
 * 其余子页传 NULL 保持无主操作） */
static void sub_shell_new(int idx, lv_obj_t *page, const char *title, void (*on_back)(void),
                          const char *primary_text, void (*primary_cb)(void))
{
    ui_ds_page_cfg_t cfg = {0};

    cfg.title = title;
    cfg.back = UI_DS_BACK_CB;
    cfg.on_back = on_back;
    cfg.primary_text = primary_text;
    cfg.primary_cb = primary_cb;
    s_sub_pg[idx] = ui_ds_page_shell(page, &cfg);
    s_sub_body[idx] = ui_ds_page_body(s_sub_pg[idx]);

    lv_obj_set_flex_flow(s_sub_body[idx], LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_sub_body[idx], LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(s_sub_body[idx], UI_PAD_PAGE, 0);
    lv_obj_set_style_pad_right(s_sub_body[idx], UI_PAD_PAGE, 0);
    lv_obj_set_style_pad_top(s_sub_body[idx], UI_PAD_PAGE, 0);
    lv_obj_set_style_pad_bottom(s_sub_body[idx], UI_PAD_PAGE, 0);
    lv_obj_set_style_pad_row(s_sub_body[idx], UI_GAP, 0);
    /* 竖向可滚动：密码类输入行在键盘顶（屏幕 264）之下，聚焦时 ta_focus_cb
     * 沿祖先找到 body 滚动让位 */
    lv_obj_add_flag(s_sub_body[idx], LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_sub_body[idx], LV_DIR_VER);

    lv_obj_add_flag(ui_ds_page_root(s_sub_pg[idx]), LV_OBJ_FLAG_HIDDEN);
}

/* ---------- r13：备份与恢复子页（TF 卡加密备份） ----------
 * 线程模型（照 weather_client/llm_client 的"工作线程 + UI 定时器取快照"）：
 *   - UI 线程只做：弹窗收口令、把 op+口令塞进请求槽、200ms 定时器取结果；
 *   - 工作线程（cfg_bk）做 PBKDF2/AES/卡读写（cfg_backup_* 全是同步阻塞），
 *     结果写回 s_bk_meta/s_bk_res 后置 s_bk_done；
 *   - 请求/结果交换都在 s_bk_lock 内，UI 绝不直接碰正在写的结果缓冲。
 * 为什么不用 lv_async_call：本页是 RESIDENT 页，工作线程完成时页面可能已被
 * 切走；轮询模型能在回调里先判断"还在不在本页"，避免给隐藏页弹重启确认。 */
#define BK_OP_NONE    0
#define BK_OP_QUERY   1
#define BK_OP_BACKUP  2
#define BK_OP_RESTORE 3

static lv_obj_t *s_bk_card_lbl = NULL;  /* "TF 卡已就绪"/"未插 TF 卡" */
static lv_obj_t *s_bk_file_lbl = NULL;  /* "上次备份 …"/"卡上没有备份" */
static lv_obj_t *s_bk_backup_btn = NULL;
static lv_obj_t *s_bk_restore_btn = NULL;

static THREAD_HANDLE s_bk_thrd = NULL;
static MUTEX_HANDLE s_bk_lock = NULL;
static int s_bk_req = BK_OP_NONE;  /* UI 写，工作线程取走 */
static int s_bk_done = BK_OP_NONE; /* 工作线程写，UI 取走 */
static int s_bk_rc = CFG_BACKUP_OK;
static cfg_backup_result_t s_bk_res;
static cfg_backup_meta_t s_bk_meta;
static char s_bk_pass[CFG_BACKUP_PASS_MAX + 1]; /* 请求槽里的口令，取走即清零 */

static bool s_bk_busy = false;   /* UI 线程私有：已下单、结果还没处理 */
static bool s_bk_card_ok = false;
static bool s_bk_has_file = false;
static char s_bk_pass1[CFG_BACKUP_PASS_MAX + 1]; /* 第一次输入的口令，等第二次比对 */

/* 允许点击的按钮 = 卡/文件状态 + 空闲；忙碌时两个都灰 */
static void bk_buttons_refresh(void)
{
    if (NULL == s_bk_backup_btn || NULL == s_bk_restore_btn) {
        return;
    }
    ui_ds_btn_set_enabled(s_bk_backup_btn, !s_bk_busy && s_bk_card_ok);
    ui_ds_btn_set_enabled(s_bk_restore_btn, !s_bk_busy && s_bk_has_file);
}

/* ISO8601 "2026-12-21T02:03:04Z" → "2026-12-21 02:03"（状态行省空间） */
static void bk_fmt_time(const char *iso, char *out, size_t cap)
{
    if (NULL != iso && strlen(iso) >= 16 && 'T' == iso[10]) {
        snprintf(out, cap, "%.10s %.5s", iso, iso + 11);
    } else {
        snprintf(out, cap, "%s", (NULL != iso) ? iso : "-");
    }
}

static void bk_apply_meta(const cfg_backup_meta_t *m, int rc)
{
    char date[24];
    char buf[96];

    if (NULL == m) {
        return;
    }
    s_bk_card_ok = m->card_ready;
    s_bk_has_file = m->has_file && m->meta_ok;

    if (NULL != s_bk_card_lbl) {
        lv_label_set_text(s_bk_card_lbl, m->card_ready ? "TF 卡已就绪" : "未插 TF 卡");
    }
    if (NULL != s_bk_file_lbl) {
        if (!m->card_ready) {
            snprintf(buf, sizeof(buf), "备份：无卡");
        } else if (!m->has_file) {
            snprintf(buf, sizeof(buf), "卡上没有备份");
        } else if (m->meta_ok) {
            bk_fmt_time(m->created, date, sizeof(date));
            snprintf(buf, sizeof(buf), "上次备份 %s，%d 项", date, m->items);
        } else if (CFG_BACKUP_ERR_VERSION == rc) {
            snprintf(buf, sizeof(buf), "备份文件版本不认识");
        } else {
            snprintf(buf, sizeof(buf), "备份文件无法读取");
        }
        lv_label_set_text(s_bk_file_lbl, buf);
    }
    bk_buttons_refresh();
}

/* 操作失败文案（备份/恢复分开：同一个错误码用户看到的动作不同） */
static const char *bk_err_text(int op, int rc)
{
    switch (rc) {
    case CFG_BACKUP_ERR_NO_CARD:
        return "未插 TF 卡";
    case CFG_BACKUP_ERR_NO_FILE:
        return "卡上没有备份";
    case CFG_BACKUP_ERR_AUTH:
        return "口令错误或文件已损坏";
    case CFG_BACKUP_ERR_VERSION:
        return "备份文件版本不认识";
    case CFG_BACKUP_ERR_BAD_FORMAT:
        return "备份文件损坏或格式不支持";
    case CFG_BACKUP_ERR_NOSPACE:
        return "备份内容过大";
    case CFG_BACKUP_ERR_EMPTY:
        return "没有可备份的配置";
    case CFG_BACKUP_ERR_IO:
        return "TF 卡读写失败";
    case CFG_BACKUP_ERR_CRYPTO:
        return (BK_OP_BACKUP == op) ? "加密失败" : "解密失败";
    default:
        return (BK_OP_BACKUP == op) ? "备份失败" : "恢复失败";
    }
}

/* 工作线程：常驻轮询请求槽（线程函数返回会留僵尸任务，见 tf_check 注释） */
static void bk_thread(void *arg)
{
    (void)arg;

    while (1) {
        int op = BK_OP_NONE;
        int rc = CFG_BACKUP_OK;
        char pass[CFG_BACKUP_PASS_MAX + 1];
        cfg_backup_meta_t meta;
        cfg_backup_result_t res;

        memset(pass, 0, sizeof(pass));
        memset(&meta, 0, sizeof(meta));
        meta.items = -1;
        memset(&res, 0, sizeof(res));

        tal_mutex_lock(s_bk_lock);
        op = s_bk_req;
        if (BK_OP_NONE != op) {
            memcpy(pass, s_bk_pass, sizeof(pass));
            memset(s_bk_pass, 0, sizeof(s_bk_pass)); /* 口令不在共享槽里多留一拍 */
            s_bk_req = BK_OP_NONE;
        }
        tal_mutex_unlock(s_bk_lock);

        if (BK_OP_QUERY == op) {
            rc = cfg_backup_query(&meta);
        } else if (BK_OP_BACKUP == op) {
            rc = cfg_backup_create(pass, &res);
            if (CFG_BACKUP_OK == rc) {
                (void)cfg_backup_query(&meta); /* 备份后刷新状态行日期/条目数 */
            }
        } else if (BK_OP_RESTORE == op) {
            rc = cfg_backup_restore(pass, &res);
        }

        if (BK_OP_NONE != op) {
            tal_mutex_lock(s_bk_lock);
            s_bk_rc = rc;
            s_bk_res = res;
            s_bk_meta = meta;
            s_bk_done = op;
            tal_mutex_unlock(s_bk_lock);
            memset(pass, 0, sizeof(pass)); /* 用完清零：口令不留在工作线程栈上 */
        }
        tal_system_sleep(100);
    }
}

/* 下单：op+口令交给工作线程；口令立即拷进请求槽，调用方缓冲自行清理 */
static bool bk_start(int op, const char *pass)
{
    if (NULL == s_bk_lock || NULL == s_bk_thrd) {
        msg_set("备份线程未就绪", UI_COL_ERR_TEXT);
        return false;
    }
    if (s_bk_busy) {
        return false; /* 上一单还没回来：防连点/重入 */
    }
    s_bk_busy = true;
    tal_mutex_lock(s_bk_lock);
    s_bk_req = op;
    s_bk_pass[0] = '\0';
    if (NULL != pass) {
        snprintf(s_bk_pass, sizeof(s_bk_pass), "%s", pass);
    }
    tal_mutex_unlock(s_bk_lock);

    if (BK_OP_QUERY == op) {
        if (NULL != s_bk_card_lbl) {
            lv_label_set_text(s_bk_card_lbl, "正在检查 TF 卡…");
        }
        if (NULL != s_bk_file_lbl) {
            lv_label_set_text(s_bk_file_lbl, "正在读取备份信息…");
        }
    }
    bk_buttons_refresh();
    return true;
}

/* 恢复成功：给"立即重启"确认（配置写到 KV，运行中的模块不会热加载） */
static void bk_reboot_cb(void *ud)
{
    (void)ud;
    PR_NOTICE("cfg restore: reboot now");
    tal_system_reset();
}

static void bk_ask_reboot(void)
{
    ui_ds_modal_cfg_t cfg = {0};

    cfg.title = "恢复完成";
    cfg.msg = "配置已恢复，重启后生效。";
    cfg.ok_text = "立即重启";
    cfg.ok_w = 88;
    cfg.on_ok = bk_reboot_cb;
    ui_ds_modal_open(s_sub_pg[SET_SUB_BACKUP], &cfg);
}

/* 结果处理（LVGL 线程，200ms 定时器内） */
static void bk_handle_done(int op, int rc, const cfg_backup_result_t *res,
                           const cfg_backup_meta_t *meta)
{
    bool on_page = (SET_SUB_BACKUP == s_sub_cur);
    char buf[64];

    if (BK_OP_QUERY == op) {
        bk_apply_meta(meta, rc);
        if (CFG_BACKUP_OK != rc && on_page) {
            msg_set(bk_err_text(op, rc), UI_COL_ERR_TEXT);
        }
        return;
    }
    if (BK_OP_BACKUP == op) {
        if (CFG_BACKUP_OK == rc) {
            bk_apply_meta(meta, CFG_BACKUP_OK);
            snprintf(buf, sizeof(buf), "已备份 %d 项", (NULL != res) ? res->items : 0);
            if (on_page) {
                msg_set(buf, UI_COL_OK);
            }
            PR_NOTICE("SET backup ok: %d item(s)", (NULL != res) ? res->items : 0);
        } else {
            bk_buttons_refresh();
            if (on_page) {
                msg_set(bk_err_text(op, rc), UI_COL_ERR_TEXT);
            }
            PR_ERR("SET backup failed: %d", rc);
        }
        return;
    }
    if (BK_OP_RESTORE == op) {
        bk_buttons_refresh();
        if (CFG_BACKUP_OK == rc) {
            snprintf(buf, sizeof(buf), "已恢复 %d 项，重启后生效",
                     (NULL != res) ? res->items : 0);
            if (on_page) {
                msg_set(buf, UI_COL_OK);
                bk_ask_reboot();
            }
            PR_NOTICE("SET restore ok: %d item(s), %d changed",
                      (NULL != res) ? res->items : 0, (NULL != res) ? res->changed : 0);
        } else {
            if (on_page) {
                msg_set(bk_err_text(op, rc), UI_COL_ERR_TEXT);
            }
            PR_ERR("SET restore failed: %d", rc);
        }
    }
}

/* 200ms 轮询：工作线程完成才碰 UI（与 gateway 的 500ms 轮询同思路） */
static void bk_poll_timer_cb(lv_timer_t *t)
{
    int op = BK_OP_NONE;
    int rc = CFG_BACKUP_OK;
    cfg_backup_result_t res;
    cfg_backup_meta_t meta;

    (void)t;
    if (!s_bk_busy || NULL == s_bk_lock) {
        return;
    }
    memset(&res, 0, sizeof(res));
    memset(&meta, 0, sizeof(meta));
    meta.items = -1;

    tal_mutex_lock(s_bk_lock);
    op = s_bk_done;
    if (BK_OP_NONE != op) {
        rc = s_bk_rc;
        res = s_bk_res;
        meta = s_bk_meta;
        s_bk_done = BK_OP_NONE;
    }
    tal_mutex_unlock(s_bk_lock);

    if (BK_OP_NONE == op) {
        return; /* 还在算/还在读写卡 */
    }
    s_bk_busy = false;
    bk_handle_done(op, rc, &res, &meta);
    bk_buttons_refresh();
}

/* 进子页触发查询 */
static void bk_page_open(void)
{
    (void)bk_start(BK_OP_QUERY, NULL);
}

/* ---------- 备份流程：口令两次 + 写卡 ---------- */

static void bk_backup_pass2_cb(const char *text, void *ud)
{
    bool same = (NULL != text) && (0 == strcmp(text, s_bk_pass1));

    (void)ud;
    memset(s_bk_pass1, 0, sizeof(s_bk_pass1));
    if (!same) {
        msg_set("两次口令不一致，请重试", UI_COL_ERR_TEXT);
        return;
    }
    if (bk_start(BK_OP_BACKUP, text)) {
        msg_set("正在备份…", UI_COL_TEXT_MID);
    }
}

/* 第二次输入被取消/页面切走：第一次输入的口令不能在静态区留着 */
static void bk_pass_cancel_cb(void *ud)
{
    (void)ud;
    memset(s_bk_pass1, 0, sizeof(s_bk_pass1));
}

static void bk_backup_pass1_cb(const char *text, void *ud)
{
    ui_ds_modal_cfg_t cfg = {0};

    (void)ud;
    if (NULL == text || strlen(text) < CFG_BACKUP_PASS_MIN) {
        msg_set("口令至少 4 个字符", UI_COL_WARN);
        return;
    }
    snprintf(s_bk_pass1, sizeof(s_bk_pass1), "%s", text);
    cfg.title = "再次输入口令";
    cfg.ok_text = "确定";
    cfg.prompt_max = CFG_BACKUP_PASS_MAX;
    cfg.prompt_password = true;
    cfg.on_ok_text = bk_backup_pass2_cb;
    cfg.on_cancel = bk_pass_cancel_cb;
    ui_ds_modal_open(s_sub_pg[SET_SUB_BACKUP], &cfg);
}

static void bk_backup_clicked(void *ud)
{
    ui_ds_modal_cfg_t cfg = {0};

    (void)ud;
    if (!s_bk_card_ok) {
        msg_set("未插 TF 卡", UI_COL_WARN);
        return;
    }
    cfg.title = "设置备份口令";
    cfg.ok_text = "下一步";
    cfg.prompt_max = CFG_BACKUP_PASS_MAX;
    cfg.prompt_password = true;
    cfg.on_ok_text = bk_backup_pass1_cb;
    ui_ds_modal_open(s_sub_pg[SET_SUB_BACKUP], &cfg);
}

/* ---------- 恢复流程：危险确认 + 口令 + 重启确认 ---------- */

static void bk_restore_pass_cb(const char *text, void *ud)
{
    (void)ud;
    if (NULL == text || strlen(text) < CFG_BACKUP_PASS_MIN) {
        msg_set("口令至少 4 个字符", UI_COL_WARN);
        return;
    }
    if (bk_start(BK_OP_RESTORE, text)) {
        msg_set("正在恢复…", UI_COL_TEXT_MID);
    }
}

static void bk_restore_confirm_cb(void *ud)
{
    ui_ds_modal_cfg_t cfg = {0};

    (void)ud;
    cfg.title = "输入备份口令";
    cfg.ok_text = "恢复";
    cfg.prompt_max = CFG_BACKUP_PASS_MAX;
    cfg.prompt_password = true;
    cfg.on_ok_text = bk_restore_pass_cb;
    ui_ds_modal_open(s_sub_pg[SET_SUB_BACKUP], &cfg);
}

static void bk_restore_clicked(void *ud)
{
    ui_ds_modal_cfg_t cfg = {0};

    (void)ud;
    if (!s_bk_has_file) {
        msg_set("卡上没有备份", UI_COL_WARN);
        return;
    }
    cfg.title = "恢复配置？";
    /* 两行各 ≤17 汉字（modal 正文只放两行）：第一行 ~206px、第二行 ~240px */
    cfg.msg = "将覆盖本机 Wi-Fi、主机、密钥\n等配置，建议先备份当前配置。";
    cfg.danger = true;
    cfg.ok_text = "继续恢复";
    cfg.ok_w = 88;
    cfg.on_ok = bk_restore_confirm_cb;
    ui_ds_modal_open(s_sub_pg[SET_SUB_BACKUP], &cfg);
}

/* 建线程与锁（ui_settings_create 调用一次；失败时按钮仍在，bk_start 会提示） */
static void bk_init(void)
{
    THREAD_CFG_T thrd;

    if (OPRT_OK != tal_mutex_create_init(&s_bk_lock)) {
        s_bk_lock = NULL;
        PR_ERR("SET backup: mutex create failed");
        return;
    }
    memset(&thrd, 0, sizeof(thrd));
    /* PBKDF2 + 两份 64KB 级缓冲 + cJSON：12KB 栈偏紧，给 16KB；PSRAM 栈 */
    thrd.stackDepth = 16 * 1024;
    thrd.priority = THREAD_PRIO_3;
    thrd.thrdname = "cfg_bk";
    thrd.psram_mode = 1;
    if (OPRT_OK != tal_thread_create_and_start(&s_bk_thrd, NULL, NULL, bk_thread, NULL, &thrd)) {
        s_bk_thrd = NULL;
        PR_ERR("SET backup: thread create failed");
        return;
    }
    PR_NOTICE("SET backup worker ready");
}

/* ---------- 对外接口 ---------- */

lv_obj_t *ui_settings_create(lv_obj_t *page)
{
    lv_obj_t *lbl = NULL;
    lv_obj_t *card = NULL;
    lv_obj_t *row = NULL;
    char buf[48];
    uint64_t fs_total = 0;
    uint64_t fs_free = 0;

    /* ============ 中心页（hub）：标题 + 两组导航卡片 ============ */
    s_hub = box_new(page, SET_W, SET_HUB_H);

    lbl = lv_label_create(s_hub);
    lv_label_set_text(lbl, "设置");
    lv_obj_set_style_text_font(lbl, UI_FONT_TITLE, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COL_ACCENT), 0);
    lv_obj_set_pos(lbl, UI_PAD_PAGE, 8);

    /* 第一组（4 行，y41..233）：Wi-Fi/服务网关/AI 助手/蓝牙（r12：SSH 连接行
     * 删除，主机管理在 SSH 终端页） */
    card = card_new(s_hub, UI_PAD_PAGE, 41, SET_CARD_W, 4 * SET_NAV_H);
    s_nav_row[0] = ui_ds_nav_row(card, "Wi-Fi", hub_nav_cb);
    lv_obj_set_user_data(s_nav_row[0], (void *)(intptr_t)SET_SUB_WIFI);
    s_nav_row[1] = ui_ds_nav_row(card, "服务网关", hub_nav_cb);
    lv_obj_set_user_data(s_nav_row[1], (void *)(intptr_t)SET_SUB_GW);
    /* r4a2：AI 助手改走统一导航（sub_open(SET_SUB_CHAT)）——未配置时对话页
     * 内有引导提示 + 页头「配置」按钮，无需跳过子页；r4a3：蓝牙同走统一导航
     * （sub_open(SET_SUB_BT)，ui_bt 已迁为子页，ui_bt_open 覆盖层废除） */
    s_nav_row[2] = ui_ds_nav_row(card, "AI 助手", hub_nav_cb);
    lv_obj_set_user_data(s_nav_row[2], (void *)(intptr_t)SET_SUB_CHAT);
    s_nav_row[3] = ui_ds_nav_row(card, "蓝牙", hub_nav_cb);
    lv_obj_set_user_data(s_nav_row[3], (void *)(intptr_t)SET_SUB_BT);

    /* 第二组（3 行，y247..391，与第一组保持 14px 间距）：显示与声音/
     * 备份与恢复/关于（r13：备份行插在关于之前） */
    card = card_new(s_hub, UI_PAD_PAGE, 247, SET_CARD_W, 3 * SET_NAV_H);
    s_nav_row[4] = ui_ds_nav_row(card, "显示与声音", hub_nav_cb);
    lv_obj_set_user_data(s_nav_row[4], (void *)(intptr_t)SET_SUB_DISP);
    s_nav_row[5] = ui_ds_nav_row(card, "备份与恢复", hub_nav_cb);
    lv_obj_set_user_data(s_nav_row[5], (void *)(intptr_t)SET_SUB_BACKUP);
    s_nav_row[6] = ui_ds_nav_row(card, "关于", hub_nav_cb);
    lv_obj_set_user_data(s_nav_row[6], (void *)(intptr_t)SET_SUB_ABOUT);

    /* 底部操作结果行（y391..411，屏幕 459..479；打开子页时挪到子页 body）。
     * r3b B1：默认隐藏（空文本），只有 msg_set 有话要说时才出现 */
    s_msg_lbl = label_new(s_hub, "", UI_COL_TEXT_LO);
    lv_obj_set_pos(s_msg_lbl, UI_PAD_PAGE, 391);
    lv_obj_set_width(s_msg_lbl, SET_CARD_W);
    lv_label_set_long_mode(s_msg_lbl, LV_LABEL_LONG_DOT);
    msg_clear();

    /* ============ 子页骨架（初始隐藏；shell 根 320x412 挂 tab 页） ============ */
    /* r9：Wi-Fi 子页页头主操作 = "扫描"（与扫描页/蓝牙页同形态）。
     * r12：SSH 连接子页删除（SSH 主机管理在终端页） */
    sub_shell_new(SET_SUB_WIFI, page, "Wi-Fi", sub_close, "扫描", wifi_scan_cb);
    sub_shell_new(SET_SUB_GW, page, "服务网关", sub_close, NULL, NULL);
    sub_shell_new(SET_SUB_DISP, page, "显示与声音", sub_close, NULL, NULL);
    sub_shell_new(SET_SUB_ABOUT, page, "关于", sub_close, NULL, NULL);
    sub_shell_new(SET_SUB_BACKUP, page, "备份与恢复", sub_close, NULL, NULL);
    sub_shell_new(SET_SUB_AI_CFG, page, "AI 配置", ai_cfg_back_cb, NULL, NULL); /* r4a2：返回随来源 */

    /* r4a1：第 6 子页 = Wi-Fi 扫描列表（ui_wifi 提供，形态同 shell 页壳）；
     * 返回/点行经回调切回 Wi-Fi 子页并回填。键盘锚点/隐藏行该下标保持 NULL
     * （扫描页无输入框），显隐由上面 sub_open/sub_close 统一管理 */
    s_sub_pg[SET_SUB_WIFI_SCAN] = ui_wifi_create(page, scan_back_cb, scan_pick_cb);
    s_sub_body[SET_SUB_WIFI_SCAN] = ui_ds_page_body(s_sub_pg[SET_SUB_WIFI_SCAN]);

    /* r4a2：第 7 子页 = AI 助手对话（ui_chat 提供页壳，形态同扫描页接入）。
     * 键盘让位由对话页自管（body flex 收缩），s_kbd_anchor/hide 该下标保持
     * NULL（ui_settings 的 kbd_pad_apply 对 SET_SUB_CHAT 短路） */
    s_sub_pg[SET_SUB_CHAT] = ui_chat_create(page, chat_back_cb, chat_cfg_cb);
    s_sub_body[SET_SUB_CHAT] = ui_ds_page_body(s_sub_pg[SET_SUB_CHAT]);

    /* r4a3：第 9 子页 = 蓝牙（ui_bt 提供页壳，形态同扫描页接入）。
     * 无输入框，s_kbd_anchor/hide 该下标保持 NULL，显隐由 sub_open/sub_close
     * 统一管理 */
    s_sub_pg[SET_SUB_BT] = ui_bt_create(page, bt_back_cb);
    s_sub_body[SET_SUB_BT] = ui_ds_page_body(s_sub_pg[SET_SUB_BT]);

    /* ---- Wi-Fi 子页：SSID / 密码 两行 + 状态行 + 保存/忘记（r9：扫描挪页头） ---- */
    {
        lv_obj_t *body = s_sub_body[SET_SUB_WIFI];

        form_row(body, "SSID", &s_ssid_ta, false);
        form_row(body, "密码", &s_wpass_ta, true); /* r3b D5：页标题已是 Wi-Fi */
        s_wifi_lbl = line_new(body, "未连接", UI_COL_TEXT_MID);
        s_kbd_hide[SET_SUB_WIFI] = s_wifi_lbl; /* R1：登记键盘弹出时要隐藏的状态行 */
        row = btn_row_new(body);
        s_kbd_anchor[SET_SUB_WIFI] = row; /* C1：锚点 = 末输入框后的按钮行 */
        /* r9：两等宽 140（x=0/156）；保存=主、忘记=危险红。扫描已挪页头
         * 主操作槽（sub_shell_new 的 primary 参数），逻辑不变 */
        btn_new(row, 0, 0, 140, UI_TOUCH_MIN, "保存", UI_DS_BTN_PRIMARY, wifi_save_cb);
        btn_new(row, 156, 0, 140, UI_TOUCH_MIN, "忘记", UI_DS_BTN_DANGER, forget_cb);
    }

    /* ---- 服务网关子页：地址 / 令牌 两行 + 可用状态行 + 测连/保存/指纹重置 ---- */
    {
        lv_obj_t *body = s_sub_body[SET_SUB_GW];

        form_row(body, "网关地址", &s_gw_host_ta, false);
        lv_textarea_set_max_length(s_gw_host_ta, GW_HOST_MAX);
        form_row(body, "令牌", &s_gw_token_ta, true);
        lv_textarea_set_max_length(s_gw_token_ta, GW_TOKEN_MAX);
        /* 中文输入开关：左标签 + 右侧 132x40 切换钮（沿用显示页规格） */
        row = box_new(body, LV_PCT(100), SET_FORM_H);
        lbl = label_new(row, "中文输入", UI_COL_TEXT_MID);
        lv_obj_set_pos(lbl, 0, 16);
        lv_obj_set_width(lbl, SET_FLBL_W);
        s_ime_btn = btn_new(row, 96, 4, 132, UI_TOUCH_MIN, "关", UI_DS_BTN_SECONDARY,
                            ime_sw_cb);
        s_ime_lbl = lv_obj_get_child(s_ime_btn, 0);
        ime_sw_refresh();
        s_gw_avail_lbl = line_new(body, "网关：未连接", UI_COL_TEXT_MID);
        s_kbd_hide[SET_SUB_GW] = s_gw_avail_lbl; /* R1：登记键盘弹出时要隐藏的状态行 */
        row = btn_row_new(body);
        s_kbd_anchor[SET_SUB_GW] = row; /* C1：锚点 = 末输入框后的按钮行 */
        /* r3b D2/D4：三等分 94 宽（x=0/101/202）；测连=次要、指纹重置=危险红 */
        s_gw_test_btn = btn_new(row, 0, 0, 94, UI_TOUCH_MIN, "测连", UI_DS_BTN_SECONDARY,
                                gw_test_cb);
        s_gw_test_lbl = lv_obj_get_child(s_gw_test_btn, 0);
        btn_new(row, 101, 0, 94, UI_TOUCH_MIN, "保存", UI_DS_BTN_PRIMARY, gw_save_cb);
        btn_new(row, 202, 0, 94, UI_TOUCH_MIN, "指纹重置", UI_DS_BTN_DANGER, gw_reset_pin_cb);
    }

    /* ---- 显示与声音子页：亮度 / 铃声音量 / 息屏 / 免息屏 四行（均为点按/拖动控件，
     *      无输入框；息屏/免息屏文案由 power_labels_refresh 维护，回调不动） ---- */
    {
        lv_obj_t *body = s_sub_body[SET_SUB_DISP];
        int cur = (int)ui_power_brightness();

        /* r3b D6：四行统一"左标签(x0 宽88) + 右控件(x96 宽132 高40 y4)"；
         * 亮度百分比单独标签放滑条右侧（x236 宽60 右对齐） */
        row = box_new(body, LV_PCT(100), SET_FORM_H); /* 亮度：标签 + 滑条 + 百分比 */
        lbl = label_new(row, "亮度", UI_COL_TEXT_MID);
        lv_obj_set_pos(lbl, 0, 14);
        lv_obj_set_width(lbl, SET_FLBL_W);
        s_bright_slider = lv_slider_create(row);
        lv_obj_set_pos(s_bright_slider, 96, 4);
        lv_obj_set_size(s_bright_slider, 132, UI_TOUCH_MIN);
        lv_slider_set_range(s_bright_slider, 40, 100);
        if (cur < 40 || cur > 100) {
            cur = UI_POWER_BRIGHT_FULL; /* 默认 100；DIM/OFF 态读到的低值不进滑条 */
        }
        lv_slider_set_value(s_bright_slider, cur, LV_ANIM_OFF);
        s_bright_lbl = label_new(row, "", UI_COL_TEXT_HI);
        lv_obj_set_pos(s_bright_lbl, 236, 14);
        lv_obj_set_width(s_bright_lbl, 60);
        lv_label_set_long_mode(s_bright_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(s_bright_lbl, LV_TEXT_ALIGN_RIGHT, 0);
        lv_label_set_text_fmt(s_bright_lbl, "%d%%", cur);
        lv_obj_add_event_cb(s_bright_slider, bright_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);

        row = box_new(body, LV_PCT(100), SET_FORM_H); /* 铃声音量：标签 + 档位钮 */
        lbl = label_new(row, "铃声音量", UI_COL_TEXT_MID);
        lv_obj_set_pos(lbl, 0, 14);
        lv_obj_set_width(lbl, SET_FLBL_W);
        s_bellvol_btn = btn_new(row, 96, 4, 132, UI_TOUCH_MIN, "标准", UI_DS_BTN_SECONDARY,
                                bellvol_cb);
        s_bellvol_lbl = lv_obj_get_child(s_bellvol_btn, 0);

        row = box_new(body, LV_PCT(100), SET_FORM_H); /* 息屏：点按循环切换 */
        lbl = label_new(row, "息屏时间", UI_COL_TEXT_MID);
        lv_obj_set_pos(lbl, 0, 14);
        lv_obj_set_width(lbl, SET_FLBL_W);
        s_idle_btn = btn_new(row, 96, 4, 132, UI_TOUCH_MIN, "5 分", UI_DS_BTN_SECONDARY, idle_cb);
        s_idle_lbl = lv_obj_get_child(s_idle_btn, 0);

        row = box_new(body, LV_PCT(100), SET_FORM_H); /* 免息屏：点按切换 */
        lbl = label_new(row, "免息屏", UI_COL_TEXT_MID);
        lv_obj_set_pos(lbl, 0, 14);
        lv_obj_set_width(lbl, SET_FLBL_W);
        s_exempt_btn = btn_new(row, 96, 4, 132, UI_TOUCH_MIN, "开", UI_DS_BTN_SECONDARY,
                               exempt_cb);
        s_exempt_lbl = lv_obj_get_child(s_exempt_btn, 0);
    }

    /* ---- 关于子页：版本 / 存储空间 / 内存（均只读） ---- */
    {
        lv_obj_t *body = s_sub_body[SET_SUB_ABOUT];

        row = box_new(body, LV_PCT(100), SET_FORM_H); /* 版本 */
        lbl = label_new(row, "版本", UI_COL_TEXT_MID);
        lv_obj_set_pos(lbl, 0, 16);
        lv_obj_set_width(lbl, SET_FLBL_W);
        s_about_ver_lbl = label_new(row, SET_VERSION_STR, UI_COL_TEXT_HI);
        lv_obj_set_pos(s_about_ver_lbl, SET_FLBL_W + UI_GAP, 16);
        lv_obj_set_width(s_about_ver_lbl, SET_CARD_W - SET_FLBL_W - UI_GAP);
        lv_label_set_long_mode(s_about_ver_lbl, LV_LABEL_LONG_DOT);

        row = box_new(body, LV_PCT(100), SET_FORM_H); /* 存储空间：总量/可用 */
        lbl = label_new(row, "存储空间", UI_COL_TEXT_MID);
        lv_obj_set_pos(lbl, 0, 16);
        lv_obj_set_width(lbl, SET_FLBL_W);
        s_about_fs_lbl = label_new(row, "-", UI_COL_TEXT_HI);
        lv_obj_set_pos(s_about_fs_lbl, SET_FLBL_W + UI_GAP, 16);
        lv_obj_set_width(s_about_fs_lbl, SET_CARD_W - SET_FLBL_W - UI_GAP);
        lv_label_set_long_mode(s_about_fs_lbl, LV_LABEL_LONG_DOT);
        if (0 == fs_app_space(&fs_total, &fs_free)) {
            /* r3b D7：可用在前（原总量在前，已用>总量时误导） */
            snprintf(buf, sizeof(buf), "%uM 可用 / %uM", (unsigned)(fs_free >> 20),
                     (unsigned)(fs_total >> 20));
            lv_label_set_text(s_about_fs_lbl, buf);
        }

        /* r3b D7：内存改"左标签 + 值"（原整行暗灰小字） */
        row = box_new(body, LV_PCT(100), SET_FORM_H); /* 内存：500ms 随状态刷新 */
        lbl = label_new(row, "内存", UI_COL_TEXT_MID);
        lv_obj_set_pos(lbl, 0, 16);
        lv_obj_set_width(lbl, SET_FLBL_W);
        s_mem_lbl = label_new(row, "-", UI_COL_TEXT_HI);
        lv_obj_set_pos(s_mem_lbl, SET_FLBL_W + UI_GAP, 16);
        lv_obj_set_width(s_mem_lbl, SET_CARD_W - SET_FLBL_W - UI_GAP);
        lv_label_set_long_mode(s_mem_lbl, LV_LABEL_LONG_DOT);
    }

    /* ---- r13 备份与恢复子页：两行状态 + 提示 + 备份/恢复两钮 ----
     * 页面本身没有输入框（口令在 prompt 弹窗里输，弹窗自带键盘避让），
     * 所以不登记 s_kbd_anchor/s_kbd_hide。 */
    {
        lv_obj_t *body = s_sub_body[SET_SUB_BACKUP];

        s_bk_card_lbl = line_new(body, "正在检查 TF 卡…", UI_COL_TEXT_HI);
        s_bk_file_lbl = line_new(body, "正在读取备份信息…", UI_COL_TEXT_MID);
        line_new(body, "备份文件加密保存，忘记口令无法恢复", UI_COL_TEXT_LO);

        row = btn_row_new(body);
        s_bk_backup_btn = ui_ds_btn_at(row, 0, 0, 144, "备份到 TF 卡", UI_DS_BTN_PRIMARY,
                                       bk_backup_clicked);
        s_bk_restore_btn = ui_ds_btn_at(row, 152, 0, 144, "从 TF 卡恢复", UI_DS_BTN_DANGER,
                                        bk_restore_clicked);
        bk_buttons_refresh(); /* 初始两钮禁用，等查询结果 */
    }

    /* ---- r4a2 AI 配置子页：密钥/服务地址/模型 + 指纹行 + 清空对话/保存 ---- */
    {
        lv_obj_t *body = s_sub_body[SET_SUB_AI_CFG];
        char key[LLM_KEY_MAX + 1] = {0};
        char host[LLM_HOST_MAX + 1] = {0};
        char model[LLM_MODEL_MAX + 1] = {0};

        form_row(body, "API 密钥", &s_ai_key_ta, true);
        lv_textarea_set_placeholder_text(s_ai_key_ta,
                                         llm_has_key() ? "已配置，留空则不修改" : "尚未配置");
        form_row(body, "服务地址", &s_ai_host_ta, false);
        form_row(body, "模型", &s_ai_model_ta, false);
        /* 回填与创建顺序严格对齐：key 属凭据按掩码铁律一律不回填（留空=保持
         * 原值），host/model 是普通配置回填真值（同旧配置面板口径，防串位） */
        (void)llm_load_cfg(key, sizeof(key), host, sizeof(host), model, sizeof(model));
        lv_textarea_set_text(s_ai_host_ta, host);
        lv_textarea_set_text(s_ai_model_ta, model);

        /* 指纹行：左标签(88) + 值标签(104, MID) + 重置钮(72x40, 危险红, x=224)。
         * 整行登记为 R1 键盘期隐藏行：弹键盘时收起、给按钮行让出升入键盘上
         * 方的行程（kbd_pad_apply 统一藏/还原，收键盘后回显） */
        row = box_new(body, LV_PCT(100), SET_FORM_H);
        lbl = label_new(row, "证书指纹", UI_COL_TEXT_MID);
        lv_obj_set_pos(lbl, 0, 16);
        lv_obj_set_width(lbl, SET_FLBL_W);
        s_ai_pin_lbl = label_new(row, ('\0' != llm_pin_text()[0]) ? "已固定" : "未设置",
                                 UI_COL_TEXT_MID);
        lv_obj_set_pos(s_ai_pin_lbl, SET_FLBL_W + UI_GAP, 16);
        lv_obj_set_width(s_ai_pin_lbl, 104);
        lv_label_set_long_mode(s_ai_pin_lbl, LV_LABEL_LONG_DOT);
        btn_new(row, 224, 4, 72, UI_TOUCH_MIN, "重置", UI_DS_BTN_DANGER, ai_pin_reset_cb);
        s_kbd_hide[SET_SUB_AI_CFG] = row;

        row = btn_row_new(body);
        s_kbd_anchor[SET_SUB_AI_CFG] = row; /* C1：锚点 = 末组按钮行 */
        btn_new(row, 0, 0, 144, UI_TOUCH_MIN, "清空对话", UI_DS_BTN_DANGER, ai_clear_cb);
        btn_new(row, 152, 0, 144, UI_TOUCH_MIN, "保存", UI_DS_BTN_PRIMARY, ai_save_cb);
    }

    load_wifi_cfg();
    load_gw_cfg();
    power_labels_refresh();
    status_refresh();
    hub_refresh();
    lv_timer_create(status_timer_cb, 500, NULL);
    lv_timer_create(kbd_hide_timer_cb, 100, NULL); /* C4：键盘收起回弹检测 */
    bk_init(); /* r13：备份工作线程（常驻，UI 用 200ms 定时器取结果） */
    lv_timer_create(bk_poll_timer_cb, 200, NULL);

    PR_NOTICE("SET page ready: hub + %d sub pages", SET_SUB_N);

    return page;
}
void ui_settings_on_show(void)
{
    status_refresh();
    /* r4a1：切回本标签页时若停在扫描子页，恢复扫描定时器（与 on_hide 对称） */
    if (SET_SUB_WIFI_SCAN == s_sub_cur) {
        ui_wifi_on_show();
    }
    /* r4a2：切回本标签页时若停在对话子页，恢复定时器/状态（与 on_hide 对称） */
    if (SET_SUB_CHAT == s_sub_cur) {
        ui_chat_on_show();
    }
    /* r4a3：切回本标签页时若停在蓝牙子页，恢复 400ms 定时器（与 on_hide 对称） */
    if (SET_SUB_BT == s_sub_cur) {
        ui_bt_on_show();
    }
}

void ui_settings_on_hide(void)
{
    /* r4a1：切到别的标签页时必须停掉扫描页 500ms 定时器（页面隐藏后
     * 定时器还在刷不可见的列表） */
    if (SET_SUB_WIFI_SCAN == s_sub_cur) {
        ui_wifi_on_hide();
    }
    /* r4a2：对话页定时器同理（生成中则取消，同旧 chat_close 口径） */
    if (SET_SUB_CHAT == s_sub_cur) {
        ui_chat_on_hide();
    }
    /* r4a3：蓝牙页 400ms 定时器同理（页面隐藏后不能刷不可见的列表） */
    if (SET_SUB_BT == s_sub_cur) {
        ui_bt_on_hide();
    }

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
