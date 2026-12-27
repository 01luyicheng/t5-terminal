/**
 * @file ui_term.c
 * @brief P4 TERM 页（r11 主机列表改造）：SSH 数据喂给 VT 缓冲，脏行渲染进 canvas，
 *        双形态（未连接=主机列表 / 连接=沉浸终端）+ 底部九个特殊键
 *
 * 线程约定：SSH 收包回调只调 vt_feed()（不碰 LVGL）；
 * 渲染和控件操作只在 LVGL 定时器（100 ms）里做。
 *
 * r11 主机列表改造（连接目标改由终端页自管，不再读设置页输入框）：
 * - 未连接形态（s_cfg_ok=false）：页壳普通形态（页头只有标题"SSH 终端"和返回键，
 *   不放主操作），body 320x332 无内边距（页边距 12）：提示行 (12,0,296)
 *   "点一台主机即可连接" / 主机列表 ui_ds_list (12,24,296,248)（行文字=name，
 *   空则 user@host；右侧值=host，端口非 22 时 host:port；点行=连接；行内"编辑"
 *   钮走 ui_ds_list 的 on_edit 回调，打开编辑面板；空态"还没有主机"）/ 底部
 *   按钮行 y=284："新建主机"(12,284,144) 主色、"公钥"(164,284,144) 次色。
 *   页壳状态行：列表空="还没有主机，点「新建主机」添加"（WARN），否则"就绪"
 *   （INFO）；"已断开/已保存/已删除"等提示有 3 s 保持期不被常规状态覆盖。
 * - 数据源：session_store（与 VNC 共表）只列 proto==SSH 条目。页创建时一次性
 *   迁移：SSH 条目为 0 且全局 "ssh_cfg" 主机非空 → 加一条（name=user@host，
 *   口令留空=继续回落全局密码，明文不搬家），旧设备上的连接信息直接进列表。
 * - 连接：点行 → 按快照四元组找回 store 下标 → session_store_touch →
 *   session_store_cred_for 取口令/认证方式 → 组 SSH_CFG_T（port 0→22）→
 *   term_open（逻辑同旧 term_connect_session，去掉回填设置页那句）；用户名
 *   为空不发起（保留 r3a 保护）。
 * - "新建/编辑主机"面板：320x412 覆盖层挂页根（深色底盖整页，pad 8，参照
 *   VNC 配置面板；输入框全在键盘顶之上，键盘弹出不需要面板让位）。三行字段
 *   （左标签宽 80，输入框 (88,y,208x40)，y=44/96/148，密码行掩码）；按钮行
 *   y=204：新建=取消(0,204,140)+保存(156,204,140)；编辑=删除(0,204,88)+
 *   取消(96,204,88)+保存(192,204,88)；说明行 (0,252)、校验提示 (0,276)（都在
 *   键盘顶之下，弹出键盘时被盖住，收起后可见，可接受）。主机[:端口] 解析：
 *   最后一个冒号后全数字才算端口，否则整串当主机、端口 0（=默认 22）。保存：
 *   主机/用户非空；新建=session_store_add；编辑=按四元组找回下标后 remove+add
 *   （口令框留空则保留原口令）。删除走 danger 弹窗二次确认。
 * - "公钥"面板：320x412 覆盖层挂页根（无输入框，不需要键盘）：标题"SSH 公钥"
 *   / 公钥全文（key_app_pubkey_line，可换行，只读；未就绪显示"公钥未就绪"）/
 *   说明行（按公钥全文实际高度动态排位，lv_obj_update_layout 后取实际高）/
 *   认证方式切换（改全局 "ssh_cfg" 第 5 字段后立即落盘）/ 重置密钥
 *   （danger 二次确认；r12 起设置页 SSH 子页删除，本页是唯一入口）/ 关闭。
 *   r11b：两面板容器清 CLICKABLE（lv_obj 默认可点，满层面板会挡住页头返回键），
 *   返回键 = back_gate 关面板不放行。
 * - 连接形态（s_cfg_ok=true）：ui_ds_page_workspace(true) 沉浸（页头/状态行隐、
 *   body 铺满 412），全部控件收进透明容器 s_conn_box（挂 body (0,0) 320x412）：
 *   信息条 (0,0) 320x32 = 状态字 (4,0,212) + "断开"(228,0,92x32)；canvas
 *   (0,34) 320x336；键条 9 键 y=378。键盘让位（键盘顶页内 y=196，弹出时容器
 *   移 y=-216）、终端渲染、断开清屏逻辑与 r3a 一致。信息条不跟着容器滚出
 *   屏幕：键盘弹出时在容器内反向补 +216，页内坐标仍回到 0，并提到 canvas
 *   之上（canvas 上移后顶部与它重叠，被信息条盖住是预期），这样弹着键盘也
 *   能看到连接状态、点得到"断开"。连接期间没有列表入口，要换主机先"断开"。
 * - 主机指纹与失败处理：连接失败按 ssh_client 的类别（SSH_ERR_KIND_E）给文案；
 *   连接阶段（握手/指纹/认证）的失败不自动重试，直接回未连接形态。指纹不符
 *   弹 danger 确认框（取消=留在列表；信任新指纹=删掉该主机指纹后只重连一次）；
 *   认证失败只给状态行"登录被拒绝：…"。只有进过 shell 之后断开才自动重连
 *   （3 s 退避、上限 5 次）。首次记录指纹时信息条提示 3 s。编辑面板对存过指纹
 *   的主机多一个"忘记已保存的密钥"入口。
 * - r11 起终端页不再挂 ui_sessions 会话覆盖层（VNC 页照旧用自己那份）；全局
 *   "ssh_cfg" 的读写由本页直接经 cfg_store 完成（拆行/拼行自实现，不经设置页
 *   函数；r12 设置页 SSH 子页删除后，设置页侧的 apply_cfg/set_target 一并撤销）。
 */

#include "ui_term.h"
#include "ui_text.h"
#include "ui_kbd.h"
#include "session_store.h"
#include "cfg_store.h"
#include "key_app.h"
#include "ui_ds.h" /* 按钮/状态行/列表/弹窗组件（含 ui_theme 令牌） */
#include "vt.h"
#include "ssh_client.h"
#include "tal_api.h"

#include <stdio.h>
#include <stdlib.h>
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
/* 键盘让位：页面容器顶在屏幕 y=68。中文输入激活时软键盘顶 232（含 32 候选栏）
 * → 页内 164；关闭时仍是 264 → 196。运行时统一取 ui_kbd_top_y()-TERM_PAGE_TOP。 */
#define TERM_PAGE_TOP    68
#define TERM_KBD_TOP     164 /* 中文输入激活时页内键盘顶（232-68）；关闭时动态 196 */
#define TERM_KBD_SHIFT_Y (TERM_KBD_TOP - TERM_PAGE_H) /* 激活时让位 -248（关闭时 -216） */

#define TERM_KEY_NUM  9

/* ---- 未连接形态（body 320x332 无内边距，页边距 12）---- */
#define TERM_LIST_X   12
#define TERM_LIST_Y   24
#define TERM_LIST_W   296
#define TERM_LIST_H   248
#define TERM_BTN_Y    284
#define TERM_BTN_W    144

/* ---- 新建/编辑主机面板（覆盖层挂页根，pad 8 → 内容坐标相对 (8,8)）---- */
#define TERM_NP_LBL_W 80
#define TERM_NP_TA_X  88
#define TERM_NP_TA_W  208
#define TERM_NP_BTN_Y 204
#define TERM_NP_FORGET_Y 300 /* "忘记已保存的密钥"钮 y（说明/提示行下方，底 340 < 396） */
#define TERM_SSH_CFG_KV "ssh_cfg" /* 全局 SSH 凭据 KV（格式见 ssh_cfg_load） */

/* 断线自动重连次数上限：只对"连接建立过（进过 shell）之后断开"生效；
 * 到顶回未连接形态，避免网络长期不通时一直打服务器 */
#define TERM_RETRY_MAX 5

/* ---- 公钥面板（覆盖层挂页根，pad 8 → 内容坐标相对 (8,8)，内容高 396）---- */
#define TERM_PK_BODY_Y 28  /* 公钥全文 y（高度自适应，说明行按实际高动态排） */
#define TERM_PK_NOTE_MAX_Y 220 /* 说明行 y 钳制（极长公钥兜底） */
#define TERM_PK_BTN_MAX_Y 252  /* 首钮 y 钳制：底钮底 ≤388，保 8px 底边距 */

static lv_obj_t *s_page = NULL;
static ui_ds_page_t *s_pg = NULL;   /* 页壳（r3a） */
static lv_obj_t *s_conn_box = NULL; /* 连接形态容器（挂 body (0,0) 320x412） */
static lv_obj_t *s_info_bar = NULL; /* 顶部信息条（状态字 + "断开"），键盘弹出时反向补偿 */
static lv_obj_t *s_canvas = NULL;
static lv_obj_t *s_info_lbl = NULL;

/* 未连接形态控件：提示行 / 列表宿主容器 / 列表本体 / 底部两钮 */
static lv_obj_t *s_hint = NULL;
static lv_obj_t *s_list_host = NULL;
static ui_ds_list_t *s_list = NULL;
static int s_list_cnt = 0; /* 列表当前 SSH 条目数（状态行口径） */
static lv_obj_t *s_btn_new = NULL;
static lv_obj_t *s_btn_pub = NULL;

/* 列表行存储：set_items 引用应用侧缓冲，行快照供回调按四元组找回下标（G2） */
static SESSION_T s_rows[SESSION_MAX];
static char s_row_text[SESSION_MAX][96];
static char s_row_right[SESSION_MAX][80];

/* 新建/编辑主机面板（320x412 覆盖层挂页根，建一次反复显隐） */
static lv_obj_t *s_np = NULL;
static lv_obj_t *s_np_title = NULL;
static lv_obj_t *s_np_ta_host = NULL;
static lv_obj_t *s_np_ta_user = NULL;
static lv_obj_t *s_np_ta_pass = NULL;
static lv_obj_t *s_np_msg = NULL;
static lv_obj_t *s_np_btn_del = NULL;
static lv_obj_t *s_np_btn_forget = NULL; /* "忘记已保存的密钥"（仅编辑存过指纹的主机） */
static lv_obj_t *s_np_btn_cancel = NULL;
static lv_obj_t *s_np_btn_save = NULL;
static bool s_np_new = true;      /* true=新建 false=编辑 */
static SESSION_T s_np_snap;       /* 打开编辑时的条目快照（删除/保存按快照找回） */

/* 公钥面板（320x412 覆盖层挂页根，建一次反复显隐） */
static lv_obj_t *s_pk = NULL;
static lv_obj_t *s_pk_body = NULL;
static lv_obj_t *s_pk_note = NULL;
static lv_obj_t *s_pk_auth = NULL;
static lv_obj_t *s_pk_reset = NULL;
static lv_obj_t *s_pk_close = NULL;

/* 二次确认弹窗正文/次行缓冲（静态存储，弹窗 cfg 引用语义）：
 * 160 是因为指纹不符弹窗要放三行（两行说明 + 指纹末位），96 不够 */
static char s_dlg_msg[160];

static uint16_t *s_buf = NULL;

static bool s_visible = false;
static bool s_shell_resized = false;
static char s_conn_text[80] = "-";
static bool s_conn_form = false;  /* 当前形态：false=未连接 true=连接（沉浸） */
static bool s_kbd_shift = false;  /* 键盘弹出、s_conn_box 已让位 */
static int s_kbd_shift_top = 0;   /* 上次让位时的键盘顶（IME 候选栏显隐会变） */

/* 页壳状态行缓存：文案+语义色都没变就不重复 set */
static char s_pstat[96];
static ui_ds_st_t s_pstat_st = UI_DS_ST_INFO;
static bool s_pstat_valid = false;

/* "已断开/已保存/已删除"提示保持期：期间未连接态的常规状态行不覆盖它 */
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
/* 本轮（用户发起的）连接是否进过 shell：只有"连接建立过之后断开"才自动重连；
 * 连接阶段（握手/指纹/认证）的失败重试也不会成功，直接回未连接形态 */
static bool s_connected_once = false;
/* 指纹不符弹窗本轮只弹一次（取消后不反复弹；补救入口在编辑面板"忘记密钥"） */
static bool s_hk_prompted = false;

/* 底部特殊键：^C ^D ESC TAB 方向键 KBD。
 * 波 2b 字表结论：lv_font_cjk_16 的 --symbols 不含 U+2190~2193（←↑↓→），
 * LV_SYMBOL_* 属 FontAwesome 也不在本字表——保留 ASCII 代符 "< ^ v >"。 */
static const char *s_key_labels[TERM_KEY_NUM] = {"^C", "^D", "ESC", "TAB", "<", "^", "v", ">", "KBD"};
static const char *s_key_bytes[TERM_KEY_NUM] = {"\x03", "\x04", "\x1b", "\t",
                                                "\x1b[D", "\x1b[A", "\x1b[B", "\x1b[C", NULL};

/* ---------- 前置声明（面板/列表互调） ---------- */

static void term_open(const SSH_CFG_T *cfg, const char *name);
static void host_panel_open(const SESSION_T *s);
static void host_panel_close(void);
static void host_list_refresh(void);
static void idle_status_refresh(void);
static void kbd_shift_apply(bool kbd);
static void pubkey_open(void);
static void pubkey_close(void);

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

/* 动作结果提示：3 s 保持期内不被未连接态常规状态覆盖 */
static void page_status_flash(const char *text, ui_ds_st_t st)
{
    s_status_hold_until = (uint32_t)tal_system_get_millisecond() + 3000;
    page_status_set(text, st);
}

/* 失败类别 → 文案。类别码由 ssh_client 在设置错误处归类，界面不匹配英文错误串。
 * 宽度按页壳状态行 304px（≈19 个 16px 汉字）控制，超长由 DOT 截断。 */
static const char *term_err_text(SSH_ERR_KIND_E kind)
{
    switch (kind) {
    case SSH_ERR_NETWORK:
        return "无法连接服务器：检查网络和地址";
    case SSH_ERR_HOSTKEY:
        return "这台主机的密钥变了";
    case SSH_ERR_AUTH:
        return "登录被拒绝：检查用户名、密码或公钥";
    case SSH_ERR_REFUSED:
        return "服务器拒绝或限流，稍后再试";
    case SSH_ERR_PROTO:
        return "协议出错，连接失败";
    case SSH_ERR_NONE:
        /* 本次还没归类就失败了（open 提前返回等）：给通用文案 */
        return "连接失败";
    case SSH_ERR_UNKNOWN:
    default:
        /* 未归类（内部错误等）：退回原有的错误串翻译，兜底不空 */
        return ui_text_err(ssh_client_last_error());
    }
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
        /* 出错时按类别给文案（超时/指纹/认证/被拒…），不再靠错误串里的英文 */
        snprintf(buf, sizeof(buf), "SSH: 出错  %s", term_err_text(ssh_client_err_kind()));
    } else {
        snprintf(buf, sizeof(buf), "SSH: %s %s", ui_text_ssh_state(st_text), s_conn_text);
    }
    ui_ds_status_line_set(s_info_lbl, buf, state_st(ssh_client_state()));
}

/* ---------- 小工具 ---------- */

/* 面板内标签（照 ui_settings label_new 口径：ui_ds 组件 + 语义令牌覆色） */
static lv_obj_t *term_label(lv_obj_t *parent, int x, int y, int w, const char *text,
                            uint32_t color)
{
    lv_obj_t *lbl = ui_ds_status_line(parent, x, y, w, text, UI_DS_ST_INFO);

    if (NULL != lbl) {
        lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
    }
    return lbl;
}

/* ---------- 全局 "ssh_cfg" 凭据（host\nport\nuser\npass\nuse_key）---------- */

/* 读全局 SSH 凭据并拆行，缺字段补空串；只拆行，绝不打印明文 */
static bool ssh_cfg_load(char *host, size_t hcap, char *port, size_t pcap, char *user,
                         size_t ucap, char *pass, size_t pcap2, bool *use_key)
{
    char buf[257];
    size_t n = 0;
    char *p = NULL;
    char *nl = NULL;

    host[0] = port[0] = user[0] = pass[0] = '\0';
    *use_key = false;
    if (CFG_STORE_OK != cfg_store_get_cred(TERM_SSH_CFG_KV, buf, sizeof(buf), &n) || 0 == n) {
        return false;
    }

    p = buf;
    nl = strchr(p, '\n'); /* host */
    if (NULL == nl) {
        snprintf(host, hcap, "%s", p);
        return true;
    }
    *nl = '\0';
    snprintf(host, hcap, "%s", p);
    p = nl + 1;

    nl = strchr(p, '\n'); /* port */
    if (NULL == nl) {
        snprintf(port, pcap, "%s", p);
        return true;
    }
    *nl = '\0';
    snprintf(port, pcap, "%s", p);
    p = nl + 1;

    nl = strchr(p, '\n'); /* user */
    if (NULL == nl) {
        snprintf(user, ucap, "%s", p);
        return true;
    }
    *nl = '\0';
    snprintf(user, ucap, "%s", p);
    p = nl + 1;

    nl = strchr(p, '\n'); /* pass（明文，不打印） */
    if (NULL == nl) {
        snprintf(pass, pcap2, "%s", p);
        return true;
    }
    *nl = '\0';
    snprintf(pass, pcap2, "%s", p);
    p = nl + 1;

    *use_key = (0 != atoi(p)); /* use_key */
    return true;
}

static bool ssh_cfg_get_use_key(void)
{
    char host[64];
    char port[16];
    char user[48];
    char pass[80];
    bool use_key = false;

    (void)ssh_cfg_load(host, sizeof(host), port, sizeof(port), user, sizeof(user), pass,
                       sizeof(pass), &use_key);
    return use_key;
}

/* 认证方式落盘：读全局 "ssh_cfg"，只替换第 5 个字段后写回（if_changed 空写免落） */
static void ssh_cfg_save_use_key(bool use_key)
{
    char host[64];
    char port[16];
    char user[48];
    char pass[80];
    bool old_use_key = false;
    char kv[260];

    (void)ssh_cfg_load(host, sizeof(host), port, sizeof(port), user, sizeof(user), pass,
                       sizeof(pass), &old_use_key);
    snprintf(kv, sizeof(kv), "%s\n%s\n%s\n%s\n%d", host, port, user, pass, use_key ? 1 : 0);
    if (0 != cfg_store_set_cred_if_changed(TERM_SSH_CFG_KV, kv, strlen(kv))) {
        page_status_flash("认证方式保存失败", UI_DS_ST_ERR);
        PR_ERR("TERM pubkey: save use_key failed");
    }
}

/* ---------- 一次性迁移 ---------- */

/* 终端页创建时执行：SSH 条目为 0 且全局 "ssh_cfg" 主机非空 → 导入一条
 * （name=user@host，口令留空=继续回落全局密码）；列表里已有 SSH 条目就不动 */
static void host_migrate_once(void)
{
    char host[64];
    char port_s[16];
    char user[48];
    char pass[80];
    bool use_key = false;
    SESSION_T s;
    int cnt = session_store_count();
    int i;

    for (i = 0; i < cnt; i++) {
        if (0 == session_store_get(i, &s) && SESSION_PROTO_SSH == s.proto) {
            return; /* 已有 SSH 条目：不迁移 */
        }
    }
    if (!ssh_cfg_load(host, sizeof(host), port_s, sizeof(port_s), user, sizeof(user), pass,
                      sizeof(pass), &use_key) ||
        '\0' == host[0]) {
        return; /* 全局配置里也没填主机 */
    }
    memset(&s, 0, sizeof(s));
    s.proto = SESSION_PROTO_SSH;
    snprintf(s.host, sizeof(s.host), "%s", host);
    s.port = (uint16_t)atoi(port_s); /* 0 = 默认端口 */
    snprintf(s.user, sizeof(s.user), "%s", user);
    if ('\0' != s.user[0]) {
        snprintf(s.name, sizeof(s.name), "%s@%s", s.user, s.host);
    } else {
        snprintf(s.name, sizeof(s.name), "%s", s.host);
    }
    /* 口令刻意不搬：条目 pass 留空，连接时经 session_store_cred_for 回落全局 */
    if (0 == session_store_add(&s)) {
        PR_NOTICE("TERM migrate: imported 1 ssh host from global cfg");
    }
}

/* ---------- 主机列表 ---------- */

/* 重建列表行（只在迁移/on_show/保存/删除/回空闲时调，不进 100 ms 轮询） */
static void host_list_refresh(void)
{
    ui_ds_list_item_t items[SESSION_MAX];
    int cnt = session_store_count();
    int m = 0;
    int i;

    for (i = 0; i < cnt && m < SESSION_MAX; i++) {
        SESSION_T *s = &s_rows[m];

        if (0 != session_store_get(i, s) || SESSION_PROTO_SSH != s->proto) {
            continue; /* 只列 SSH 条目（VNC 共表） */
        }
        /* 行文字：name（空则 user@host，user 也空则 host） */
        if ('\0' != s->name[0]) {
            snprintf(s_row_text[m], sizeof(s_row_text[m]), "%s", s->name);
        } else if ('\0' != s->user[0]) {
            snprintf(s_row_text[m], sizeof(s_row_text[m]), "%s@%s", s->user, s->host);
        } else {
            snprintf(s_row_text[m], sizeof(s_row_text[m]), "%s", s->host);
        }
        /* 右侧值：host（端口非 22 且非 0 时 host:port） */
        if (0 != s->port && 22 != s->port) {
            snprintf(s_row_right[m], sizeof(s_row_right[m]), "%s:%u", s->host, (unsigned)s->port);
        } else {
            snprintf(s_row_right[m], sizeof(s_row_right[m]), "%s", s->host);
        }
        items[m].text = s_row_text[m];
        items[m].right = s_row_right[m];
        items[m].danger_del = false; /* 删除在编辑面板里做（二次确认） */
        items[m].ud = s;             /* 行快照，回调按四元组找回 store 下标 */
        m++;
    }
    s_list_cnt = m;
    ui_ds_list_set_items(s_list, items, m);
}

/* 按快照四元组（协议+主机+端口+用户）找回 store 下标；-1 = 已不存在 */
static int host_find_idx(const SESSION_T *s)
{
    int cnt = session_store_count();
    int i;

    for (i = 0; i < cnt; i++) {
        SESSION_T t;

        if (0 == session_store_get(i, &t) && t.proto == s->proto && t.port == s->port &&
            0 == strcmp(t.host, s->host) && 0 == strcmp(t.user, s->user)) {
            return i;
        }
    }
    return -1;
}

/* 未连接态页壳状态行（100 ms 轮询只做这件事，set 内部去重） */
static void idle_status_refresh(void)
{
    uint32_t now = (uint32_t)tal_system_get_millisecond();

    /* 动作提示保持期内不覆盖 */
    if ((int32_t)(s_status_hold_until - now) > 0) {
        return;
    }
    if (s_list_cnt <= 0) {
        page_status_set("还没有主机，点「新建主机」添加", UI_DS_ST_WARN);
    } else {
        page_status_set("就绪", UI_DS_ST_INFO);
    }
}

/* 点行=连接：touch → 取口令/认证方式 → 组配置 → 发起（用户名为空不发起） */
static void host_row_click_cb(const ui_ds_list_item_t *it)
{
    const SESSION_T *s = (const SESSION_T *)it->ud;
    SESSION_T snap;
    SSH_CFG_T cfg;
    char pass[80] = "";
    bool use_key = false;
    int idx;

    if (NULL == s) {
        return;
    }
    snap = *s; /* 快照后再查 store，不持有跨重建指针（G2 教训） */
    idx = host_find_idx(&snap);
    if (idx < 0) {
        host_list_refresh();
        page_status_flash("这台主机已不存在", UI_DS_ST_WARN);
        return;
    }
    (void)session_store_touch(idx); /* 提到最前（最近使用），并落盘 */
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.host, sizeof(cfg.host), "%s", snap.host);
    cfg.port = (snap.port > 0) ? snap.port : 22;
    snprintf(cfg.user, sizeof(cfg.user), "%s", snap.user);
    /* 口令优先用该条目自己的，没存过回落全局 ssh_cfg（store 内实现） */
    if (0 == session_store_cred_for(&snap, pass, sizeof(pass), &use_key)) {
        snprintf(cfg.password, sizeof(cfg.password), "%s", pass);
        cfg.use_key = use_key;
    }
    /* 用户名为空不发起连接（否则 open 报错但 s_cfg_ok 已真，每 3 s 永久重试） */
    if ('\0' == cfg.user[0]) {
        page_status_flash("用户名为空：点「编辑」补上再连", UI_DS_ST_WARN);
        return;
    }
    term_open(&cfg, ('\0' != snap.name[0]) ? snap.name : snap.host);
}

/* ---------- 主机[:端口] 解析 ---------- */

/* 最后一个冒号后面全是数字才算端口（"host:0" 也算，0=默认 22）；
 * 否则整串当主机、端口 0 */
static void host_port_split(const char *in, char *host, size_t cap, uint16_t *port)
{
    const char *colon = strrchr(in, ':');

    *port = 0;
    if (NULL != colon && '\0' != colon[1]) {
        const char *q = colon + 1;
        bool digits = true;

        for (; '\0' != *q; q++) {
            if (*q < '0' || *q > '9') {
                digits = false;
                break;
            }
        }
        if (digits) {
            long v = atol(colon + 1);

            if (v > 0 && v <= 65535) {
                *port = (uint16_t)v;
            }
            snprintf(host, cap, "%.*s", (int)(colon - in), in);
            return;
        }
    }
    snprintf(host, cap, "%s", in);
}

/* ---------- 新建/编辑主机面板 ---------- */

static void host_panel_refill(void)
{
    if (NULL == s_np) {
        return;
    }
    if (s_np_new) {
        lv_label_set_text(s_np_title, "新建主机");
        lv_textarea_set_text(s_np_ta_host, "");
        lv_textarea_set_text(s_np_ta_user, "");
        lv_textarea_set_text(s_np_ta_pass, "");
        lv_textarea_set_placeholder_text(s_np_ta_pass, "留空则用公钥");
    } else {
        char prefill[80];

        /* 主机框回填 host[:port]（端口 22/0 只写主机）；口令框不回填（防偷窥） */
        if (0 != s_np_snap.port && 22 != s_np_snap.port) {
            snprintf(prefill, sizeof(prefill), "%s:%u", s_np_snap.host, (unsigned)s_np_snap.port);
        } else {
            snprintf(prefill, sizeof(prefill), "%s", s_np_snap.host);
        }
        lv_label_set_text(s_np_title, "编辑主机");
        lv_textarea_set_text(s_np_ta_host, prefill);
        lv_textarea_set_text(s_np_ta_user, s_np_snap.user);
        lv_textarea_set_text(s_np_ta_pass, "");
        lv_textarea_set_placeholder_text(s_np_ta_pass, ('\0' != s_np_snap.pass[0])
                                                            ? "已设置，留空则不修改"
                                                            : "未设置");
    }
    ui_ds_status_line_set(s_np_msg, "", UI_DS_ST_INFO);

    /* 按钮排布随模式：新建=取消(0,140)+保存(156,140)；编辑=删除(0,88)+
     * 取消(96,88)+保存(192,88)，均在 y=204 */
    if (s_np_new) {
        lv_obj_add_flag(s_np_btn_del, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_np_btn_cancel, 0, TERM_NP_BTN_Y);
        lv_obj_set_width(s_np_btn_cancel, 140);
        lv_obj_set_pos(s_np_btn_save, 156, TERM_NP_BTN_Y);
        lv_obj_set_width(s_np_btn_save, 140);
    } else {
        lv_obj_remove_flag(s_np_btn_del, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_np_btn_cancel, 96, TERM_NP_BTN_Y);
        lv_obj_set_width(s_np_btn_cancel, 88);
        lv_obj_set_pos(s_np_btn_save, 192, TERM_NP_BTN_Y);
        lv_obj_set_width(s_np_btn_save, 88);
    }

    /* "忘记已保存的密钥"只对存过指纹的主机显示（新建/没存过都没什么可忘的）。
     * 放在说明/提示行下方：键盘弹出时被盖住、收起后可见（与那两行同口径）；
     * 指纹不符又错过了弹窗时，这里是唯一补救入口 */
    if (NULL != s_np_btn_forget) {
        if (!s_np_new && ssh_client_has_hostkey(s_np_snap.host)) {
            lv_obj_remove_flag(s_np_btn_forget, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_np_btn_forget, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void host_panel_open(const SESSION_T *s)
{
    if (NULL == s_np) {
        return;
    }
    s_np_new = (NULL == s);
    if (!s_np_new) {
        s_np_snap = *s; /* 打开即快照，保存/删除按四元组找回（store 不会中途变） */
    }
    ui_kbd_hide();
    host_panel_refill();
    lv_obj_remove_flag(s_np, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_np);
}

static void host_panel_close(void)
{
    if (NULL != s_np) {
        lv_obj_add_flag(s_np, LV_OBJ_FLAG_HIDDEN);
    }
    ui_kbd_hide();
}

static void host_cancel_cb(void *ud)
{
    (void)ud;
    host_panel_close(); /* 取消：不保存 */
}

static void host_save_cb(void *ud)
{
    char host_in[96];
    char user_in[64];
    char pass_in[80];
    char host[SESSION_HOST_LEN];
    uint16_t port = 0;
    SESSION_T s;

    (void)ud;
    if (NULL == s_np) {
        return;
    }
    ui_ds_textfield_text(s_np_ta_host, host_in, sizeof(host_in));
    ui_ds_textfield_text(s_np_ta_user, user_in, sizeof(user_in));
    ui_ds_textfield_text(s_np_ta_pass, pass_in, sizeof(pass_in));
    if ('\0' == host_in[0] || '\0' == user_in[0]) {
        ui_ds_status_line_set(s_np_msg, "主机和用户不能为空", UI_DS_ST_WARN);
        return;
    }
    host_port_split(host_in, host, sizeof(host), &port);
    if ('\0' == host[0]) {
        /* 如 ":2222" 这种只有端口段的输入：解析后主机为空，按校验失败处理 */
        ui_ds_status_line_set(s_np_msg, "主机和用户不能为空", UI_DS_ST_WARN);
        return;
    }

    memset(&s, 0, sizeof(s));
    s.proto = SESSION_PROTO_SSH;
    snprintf(s.host, sizeof(s.host), "%s", host);
    s.port = port;
    snprintf(s.user, sizeof(s.user), "%s", user_in);
    /* 行显示口径与迁移一致：name=user@host */
    if ('\0' != s.user[0]) {
        snprintf(s.name, sizeof(s.name), "%s@%s", s.user, s.host);
    } else {
        snprintf(s.name, sizeof(s.name), "%s", s.host);
    }

    if (!s_np_new) {
        int idx = host_find_idx(&s_np_snap);
        SESSION_T old;

        if (idx < 0 || 0 != session_store_get(idx, &old)) {
            ui_ds_status_line_set(s_np_msg, "这台主机已不存在", UI_DS_ST_WARN);
            host_list_refresh();
            return;
        }
        /* 防偷窥：口令框留空 = 保留该条目原口令，不清空 */
        if ('\0' == pass_in[0]) {
            snprintf(s.pass, sizeof(s.pass), "%s", old.pass);
        } else {
            snprintf(s.pass, sizeof(s.pass), "%s", pass_in);
        }
        /* 更新 = 先摘旧条目再落库（session_store 无原地更新 API；add 按
         * 协议+端口+主机+用户 查重，改后与另一条重合时自动合并提升） */
        (void)session_store_remove(idx);
    } else {
        /* 新建：口令可留空 = 回落全局密码（session_store_add 同口径） */
        snprintf(s.pass, sizeof(s.pass), "%s", pass_in);
    }
    (void)session_store_add(&s);

    host_panel_close();
    host_list_refresh();
    page_status_flash("已保存", UI_DS_ST_OK);
}

/* 删除执行体：danger 弹窗确认后走到这里（按打开面板时的快照找回下标） */
static void host_del_apply(void *ud)
{
    int idx;

    (void)ud;
    if (s_np_new) {
        return;
    }
    idx = host_find_idx(&s_np_snap);
    if (idx >= 0) {
        (void)session_store_remove(idx);
    }
    host_panel_close();
    host_list_refresh();
    page_status_flash("已删除", UI_DS_ST_OK);
}

static void host_del_btn_cb(void *ud)
{
    ui_ds_modal_cfg_t dlg = {0};

    (void)ud;
    if (s_np_new) {
        return;
    }
    /* 弹窗次行按名快照（G2：引用语义须静态存储；s_dlg_msg 为文件级缓冲） */
    snprintf(s_dlg_msg, sizeof(s_dlg_msg), "%s",
             ('\0' != s_np_snap.name[0]) ? s_np_snap.name : s_np_snap.host);
    dlg.title = "删除这台主机？";
    dlg.msg = s_dlg_msg;
    dlg.ok_text = "删除";
    dlg.danger = true;
    dlg.on_ok = host_del_apply;
    ui_ds_modal_open(s_pg, &dlg); /* 防重入组件内建（先关旧弹窗） */
}

/* 忘记执行体：danger 弹窗确认后走到这里（主机按打开面板时的快照） */
static void host_forget_apply(void *ud)
{
    (void)ud;
    (void)ssh_client_forget_hostkey(s_np_snap.host);
    if (NULL != s_np_btn_forget) {
        lv_obj_add_flag(s_np_btn_forget, LV_OBJ_FLAG_HIDDEN);
    }
    ui_ds_status_line_set(s_np_msg, "已忘记，下次连接会重新记录", UI_DS_ST_OK);
    PR_NOTICE("TERM hostkey: forgot %s from edit panel", s_np_snap.host);
}

static void host_forget_btn_cb(void *ud)
{
    ui_ds_modal_cfg_t dlg = {0};

    (void)ud;
    if (s_np_new) {
        return;
    }
    /* 次行两行（ui_ds modal 按 '\n' 分行）：第一行主机名，第二行后果说明。
     * 名字限 24 字节 ≈ 192px，保证第一行不折行（折行会压到按钮） */
    snprintf(s_dlg_msg, sizeof(s_dlg_msg), "%.24s\n下次连接会重新信任新指纹",
             ('\0' != s_np_snap.name[0]) ? s_np_snap.name : s_np_snap.host);
    dlg.title = "忘掉这台主机的密钥？";
    dlg.msg = s_dlg_msg;
    dlg.ok_text = "忘记";
    dlg.danger = true;
    dlg.on_ok = host_forget_apply;
    ui_ds_modal_open(s_pg, &dlg);
}

static void host_row_edit_cb(const ui_ds_list_item_t *it)
{
    host_panel_open((const SESSION_T *)it->ud);
}

static void new_host_cb(void *ud)
{
    (void)ud;
    host_panel_open(NULL);
}

static void host_panel_build(lv_obj_t *root)
{
    /* 覆盖层：320x412 深色底盖整页、挂顶部，pad 8（参照 VNC 配置面板）；
     * 输入框全在键盘顶（页内 y=196）之上，键盘弹出不需要让位 */
    s_np = lv_obj_create(root);
    lv_obj_remove_style_all(s_np);
    lv_obj_set_pos(s_np, 0, 0);
    lv_obj_set_size(s_np, TERM_W, TERM_PAGE_H);
    lv_obj_set_style_bg_color(s_np, lv_color_hex(UI_COL_BG), 0);
    lv_obj_set_style_bg_opa(s_np, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_np, lv_color_hex(UI_COL_PRIMARY), 0);
    lv_obj_set_style_border_width(s_np, 1, 0);
    lv_obj_set_style_pad_all(s_np, 8, 0);
    lv_obj_remove_flag(s_np, LV_OBJ_FLAG_SCROLLABLE);
    /* r11b：清 CLICKABLE——满层面板默认可点（lv_obj 默认 flag）会挡住页头
     * 返回键，back_gate 无法触发；清掉后返回键穿透到页壳 */
    lv_obj_remove_flag(s_np, LV_OBJ_FLAG_CLICKABLE);

    s_np_title = term_label(s_np, 0, 0, 200, "新建主机", UI_COL_ACCENT);

    /* 三行字段：左标签宽 80，输入框 (88,y,208x40)，y=44/96/148 */
    term_label(s_np, 0, 54, TERM_NP_LBL_W, "主机", UI_COL_TEXT_MID);
    term_label(s_np, 0, 106, TERM_NP_LBL_W, "用户", UI_COL_TEXT_MID);
    term_label(s_np, 0, 158, TERM_NP_LBL_W, "密码", UI_COL_TEXT_MID);
    s_np_ta_host = ui_ds_textfield(s_pg, s_np, TERM_NP_TA_X, 44, TERM_NP_TA_W, 40,
                                   "主机[:端口]，如 192.0.2.1 或 192.0.2.1:2222", 72, false);
    s_np_ta_user =
        ui_ds_textfield(s_pg, s_np, TERM_NP_TA_X, 96, TERM_NP_TA_W, 40, "用户名", 64, false);
    s_np_ta_pass =
        ui_ds_textfield(s_pg, s_np, TERM_NP_TA_X, 148, TERM_NP_TA_W, 40, "留空则用公钥", 80, true);

    /* 按钮行 y=204（编辑态三键等宽 88/间隙 8，新建态两键 140，见 host_panel_refill） */
    s_np_btn_del = ui_ds_btn_at(s_np, 0, TERM_NP_BTN_Y, 88, "删除", UI_DS_BTN_DANGER, host_del_btn_cb);
    s_np_btn_cancel =
        ui_ds_btn_at(s_np, 96, TERM_NP_BTN_Y, 88, "取消", UI_DS_BTN_SECONDARY, host_cancel_cb);
    s_np_btn_save =
        ui_ds_btn_at(s_np, 192, TERM_NP_BTN_Y, 88, "保存", UI_DS_BTN_PRIMARY, host_save_cb);

    /* 说明行 (0,252)、校验提示 (0,276)、忘记密钥钮 (0,300)：都在键盘顶之下，
     * 键盘弹出时被盖住，收起后可见。文案须单行放得下（304 宽 ≈19 个中文字），
     * 否则与提示行重叠 */
    term_label(s_np, 0, 252, 304, "密码留空：只能用公钥登录", UI_COL_TEXT_LO);
    s_np_msg = ui_ds_status_line(s_np, 0, 276, 304, "", UI_DS_ST_INFO);
    /* 忘记已保存的主机密钥（次要入口）：只在编辑存过指纹的主机时显示，
     * 见 host_panel_refill；点击走 danger 确认 */
    s_np_btn_forget = ui_ds_btn_at(s_np, 0, TERM_NP_FORGET_Y, 304, "忘记已保存的密钥",
                                   UI_DS_BTN_SECONDARY, host_forget_btn_cb);
    lv_obj_add_flag(s_np_btn_forget, LV_OBJ_FLAG_HIDDEN);

    lv_obj_add_flag(s_np, LV_OBJ_FLAG_HIDDEN);
}

/* ---------- 公钥面板 ---------- */

static void pubkey_auth_sync(void)
{
    bool use_key = ssh_cfg_get_use_key();

    ui_ds_btn_set_text(s_pk_auth, use_key ? "认证方式：公钥优先" : "认证方式：仅密码");
    ui_ds_btn_set_style(s_pk_auth, use_key ? UI_DS_BTN_PRIMARY : UI_DS_BTN_SECONDARY);
}

static void pubkey_auth_cb(void *ud)
{
    (void)ud;
    ssh_cfg_save_use_key(!ssh_cfg_get_use_key()); /* 改完立即落盘 */
    pubkey_auth_sync();
    page_status_flash(ssh_cfg_get_use_key() ? "认证方式：公钥" : "认证方式：密码", UI_DS_ST_INFO);
}

/* 重置密钥执行体（r12 起设置页同名逻辑已删，此处为唯一实现）：私钥存 KV
 * "ssh_key_ec"，删除后重启由 key_app_init 重新生成并打印新公钥
 * （key_app.h 未暴露运行时 reset） */
static void pubkey_reset_apply(void *ud)
{
    (void)ud;
    if (0 != key_app_init()) {
        page_status_flash("密钥初始化失败，未重置", UI_DS_ST_ERR);
        PR_ERR("TERM key init failed, cannot reset");
        return;
    }
    if (CFG_STORE_OK != cfg_store_set_cred("ssh_key_ec", NULL, 0)) { /* len=0 → 删凭据 */
        page_status_flash("密钥重置失败", UI_DS_ST_ERR);
        PR_ERR("TERM key reset failed");
    } else {
        page_status_flash("密钥已删除，重启后请重新添加公钥", UI_DS_ST_WARN);
        PR_NOTICE("TERM key deleted from kv, reboot to regenerate the pubkey");
    }
}

static void pubkey_reset_btn_cb(void *ud)
{
    ui_ds_modal_cfg_t dlg = {0};

    (void)ud;
    dlg.title = "重置密钥";
    dlg.msg = "确认重置密钥？删除后需重新添加公钥，重启生效。";
    dlg.ok_text = "确认重置";
    dlg.danger = true;
    dlg.on_ok = pubkey_reset_apply;
    ui_ds_modal_open(s_pg, &dlg);
}

static void pubkey_close_cb(void *ud)
{
    (void)ud;
    pubkey_close();
}

/* 公钥面板动态排版：说明行压在公钥全文实际高度之下（公钥行数 open 时才
 * 确定），三钮再依次往下，保证 412 高内全可见、互不重叠、底边距 ≥8 */
static void pubkey_layout_apply(void)
{
    lv_area_t a;
    int body_h = 0;
    int note_y = 0;
    int note_h = 0;
    int y_auth = 0;

    if (NULL == s_pk_body || NULL == s_pk_note || NULL == s_pk_auth || NULL == s_pk_reset ||
        NULL == s_pk_close) {
        return;
    }
    lv_obj_update_layout(s_pk_body); /* 先强制布局，coords 才反映换行后的实际高 */
    lv_obj_get_coords(s_pk_body, &a);
    body_h = (int)a.y2 - (int)a.y1 + 1;
    note_y = TERM_PK_BODY_Y + body_h + 8;
    if (note_y > 220) {
        note_y = 220; /* 极长公钥兜底：给三钮保底空间 */
    }
    lv_obj_set_pos(s_pk_note, 0, note_y);
    lv_obj_update_layout(s_pk_note);
    lv_obj_get_coords(s_pk_note, &a);
    note_h = (int)a.y2 - (int)a.y1 + 1;
    y_auth = note_y + note_h + 8;
    if (y_auth > 252) {
        y_auth = 252; /* 底钮底 = y_auth+96+40 ≤ 388（面板内容高 396，留 8px 底边距） */
    }
    lv_obj_set_pos(s_pk_auth, 0, y_auth);
    lv_obj_set_pos(s_pk_reset, 0, y_auth + 48);
    lv_obj_set_pos(s_pk_close, 0, y_auth + 96);
}

static void pubkey_open(void)
{
    const char *pub = key_app_pubkey_line();

    if (NULL == s_pk) {
        return;
    }
    ui_kbd_hide();
    if (!key_app_ready() || NULL == pub || '\0' == pub[0]) {
        lv_label_set_text(s_pk_body, "公钥未就绪");
    } else {
        lv_label_set_text(s_pk_body, pub);
    }
    pubkey_auth_sync();
    lv_obj_remove_flag(s_pk, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_pk);
    pubkey_layout_apply(); /* 面板已在树上：此刻取实际高度排说明行与三钮 */
}

static void pubkey_close(void)
{
    if (NULL != s_pk) {
        lv_obj_add_flag(s_pk, LV_OBJ_FLAG_HIDDEN);
    }
}

static void pubkey_btn_cb(void *ud)
{
    (void)ud;
    pubkey_open();
}

static void pubkey_panel_build(lv_obj_t *root)
{
    s_pk = lv_obj_create(root);
    lv_obj_remove_style_all(s_pk);
    lv_obj_set_pos(s_pk, 0, 0);
    lv_obj_set_size(s_pk, TERM_W, TERM_PAGE_H);
    lv_obj_set_style_bg_color(s_pk, lv_color_hex(UI_COL_BG), 0);
    lv_obj_set_style_bg_opa(s_pk, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_pk, lv_color_hex(UI_COL_PRIMARY), 0);
    lv_obj_set_style_border_width(s_pk, 1, 0);
    lv_obj_set_style_pad_all(s_pk, 8, 0);
    lv_obj_remove_flag(s_pk, LV_OBJ_FLAG_SCROLLABLE);
    /* r11b：lv_obj 默认 CLICKABLE（liblvgl v9 lv_obj.c），满层面板会挡住页头
     * 返回键——清掉，让返回键穿透到页壳（back_gate 负责关面板） */
    lv_obj_remove_flag(s_pk, LV_OBJ_FLAG_CLICKABLE);

    term_label(s_pk, 0, 0, 200, "SSH 公钥", UI_COL_ACCENT);

    /* 公钥全文：正文标签高度自适应，宽度 = 内容宽 304，允许换行（只读）。
     * 行数 open 时才确定：说明行/三钮的 y 在 pubkey_layout_apply 动态排 */
    s_pk_body = ui_ds_status_line(s_pk, 0, TERM_PK_BODY_Y, 304, "", UI_DS_ST_INFO);
    lv_label_set_long_mode(s_pk_body, LV_LABEL_LONG_WRAP);

    /* 说明行/三钮初始按本机 EC 公钥约 6 行的稳态摆位，open 时动态校正 */
    s_pk_note = term_label(s_pk, 0, 156, 304, "把上面这一行加到服务器的 authorized_keys",
                           UI_COL_TEXT_LO);

    /* 认证方式切换（改全局 ssh_cfg 第 5 字段并落盘） */
    s_pk_auth = ui_ds_btn_at(s_pk, 0, 184, 304, "认证方式：公钥优先", UI_DS_BTN_PRIMARY,
                             pubkey_auth_cb);
    /* 重置密钥：danger 二次确认 */
    s_pk_reset = ui_ds_btn_at(s_pk, 0, 232, 304, "重置密钥", UI_DS_BTN_DANGER, pubkey_reset_btn_cb);
    s_pk_close = ui_ds_btn_at(s_pk, 0, 280, 304, "关闭", UI_DS_BTN_SECONDARY, pubkey_close_cb);

    lv_obj_add_flag(s_pk, LV_OBJ_FLAG_HIDDEN);
}

/* ---------- 形态切换 ---------- */

/* s_cfg_ok 翻转时调用（100 ms 定时器/on_show）：未连接=页壳普通形态+主机列表；
 * 连接=页壳沉浸（header/status 隐、body 铺满 412）+s_conn_box 上屏 */
static void form_apply(void)
{
    bool conn = s_cfg_ok;

    if (conn == s_conn_form || NULL == s_conn_box || NULL == s_pg) {
        return;
    }
    s_conn_form = conn;
    if (conn) {
        /* 未连接控件先隐，页壳进沉浸，连接容器上屏（键盘已弹则带着让位） */
        lv_obj_add_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_list_host, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_new, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_pub, LV_OBJ_FLAG_HIDDEN);
        ui_ds_page_workspace(s_pg, true);
        kbd_shift_apply(ui_kbd_is_visible());
        lv_obj_remove_flag(s_conn_box, LV_OBJ_FLAG_HIDDEN);
        PR_NOTICE("TERM form -> connect");
    } else {
        /* 连接容器下屏，页壳回普通形态，列表上屏；键盘一并收起 */
        lv_obj_add_flag(s_conn_box, LV_OBJ_FLAG_HIDDEN);
        kbd_shift_apply(false); /* 容器与信息条都复位，下次连接从头算 */
        if (ui_kbd_is_visible()) {
            ui_kbd_hide();
        }
        ui_ds_page_workspace(s_pg, false);
        lv_obj_remove_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_list_host, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_new, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_pub, LV_OBJ_FLAG_HIDDEN);
        host_list_refresh(); /* touch 后顺序可能变了：回空闲先重建 */
        idle_status_refresh();
        PR_NOTICE("TERM form -> idle");
    }
}

/* 键盘让位同步：容器 s_conn_box 上移让键条贴键盘上沿；信息条反向补偿 +
 * 提到 canvas 之上，页内坐标仍回到 (0,0)。信息条是容器的子对象，若跟着
 * 一起上移会被顶出屏幕，用户看不到连接状态也点不到"断开"（真机验收问题），
 * 所以单独补回。form_apply 首次进连接形态、定时器轮询、on_show 三处共用 */
static void kbd_shift_apply(bool kbd)
{
    int top = 0;
    int shift = 0;

    if (NULL == s_conn_box) {
        return;
    }
    top = kbd ? ui_kbd_top_y() : 0;
    shift = kbd ? (top - TERM_PAGE_TOP - TERM_PAGE_H) : 0;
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

/* ---------- 返回键拦截 ---------- */

/* 任一面板开着 → 先关面板收键盘，不放行导航（再按一次返回才离开页面） */
static bool term_back_gate(void)
{
    if (NULL != s_np && !lv_obj_has_flag(s_np, LV_OBJ_FLAG_HIDDEN)) {
        host_panel_close();
        return false;
    }
    if (NULL != s_pk && !lv_obj_has_flag(s_pk, LV_OBJ_FLAG_HIDDEN)) {
        pubkey_close();
        return false;
    }
    return true;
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
    s_connected_once = false; /* 新一轮连接：还没进过 shell */
    s_hk_prompted = false;    /* 指纹不符弹窗按轮次重置 */
    if (0 != ssh_client_open(cfg)) {
        PR_ERR("TERM CONN: ssh_client_open(%s) failed", cfg->host);
    } else {
        PR_NOTICE("TERM CONN: opening %s:%u", cfg->host, (unsigned)cfg->port);
    }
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
    s_connected_once = false;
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

/* ---------- 连接失败 / 主机指纹 ---------- */

/* 清终端缓冲并清屏重画（切目标/回未连接/重连前统一走这里） */
static void term_clear_canvas(void)
{
    vt_reset();
    if (NULL != s_buf) {
        vt_render(s_buf, TERM_STRIDE);
        vt_take_update();
        lv_obj_invalidate(s_canvas);
    }
}

/* 取指纹末 8 位（"SHA256:xxxx" 的尾部 base64 区分度最高）：只显示这一截 */
static void fp_tail8(const char *fp, char *out, size_t cap)
{
    size_t n = (NULL != fp) ? strlen(fp) : 0;
    size_t k = (n > 8) ? 8 : n;

    snprintf(out, cap, "%s", (0 != k) ? (fp + n - k) : "");
}

/* 回未连接形态（连接阶段失败/放弃自动重连共用）：清掉重连状态与活动目标，
 * 清屏，状态行给失败文案。文案保持 8 s（比动作提示 3 s 长，够看清原因） */
static void term_idle_restore(const char *text, ui_ds_st_t st)
{
    s_cfg_ok = false;
    s_retry_at = 0;
    s_retry_cnt = 0;
    s_connected_once = false;
    s_active_host[0] = '\0';
    s_active_port = 0;
    ui_term_set_conn_text("-");
    term_clear_canvas();
    s_status_hold_until = (uint32_t)tal_system_get_millisecond() + 8000;
    page_status_set(text, st);
}

/* 指纹不符弹窗：danger 二次确认。"取消"=留在未连接形态（已在此处）；
 * "信任新指纹"=清掉这台主机已存的指纹并立即重连一次 */
static void hostkey_trust_apply(void *ud)
{
    SSH_CFG_T cfg = s_cfg; /* 弹窗期间 s_cfg 不会被改，取快照防回调里自赋值 */
    char host[64];

    (void)ud;
    snprintf(host, sizeof(host), "%s", cfg.host);
    /* 走到这里说明刚才确实比对到了已存指纹，删除数为 0 只能是删失败
     * （KV 读/写异常），直接重连只会再报一次指纹不符 */
    if (0 == ssh_client_forget_hostkey(host)) {
        page_status_set("清除旧指纹失败，仍连不上", UI_DS_ST_ERR);
        PR_ERR("TERM hostkey: forget %s failed", host);
        return;
    }
    PR_NOTICE("TERM hostkey: trusted new key of %s, reconnect once", host);
    /* 先等失败的线程退净（ERROR 状态是线程在收尾前设的，可能还在退出路上），
     * 否则 ssh_client_open 会以 "previous ssh session still alive" 失败，
     * 又把刚才的指纹不符弹窗弹回来 */
    ssh_client_close();
    term_open(&cfg, host); /* 只重连这一次，失败不再自动重试 */
}

static void hostkey_prompt_open(void)
{
    ui_ds_modal_cfg_t dlg = {0};
    ui_ds_modal_t *m = NULL;
    lv_obj_t *c = NULL;
    char tail[9];

    if (s_hk_prompted) {
        return;
    }
    s_hk_prompted = true;
    fp_tail8(ssh_client_hostkey_fp(), tail, sizeof(tail));
    dlg.title = "这台主机的密钥变了";
    /* 正文两行 + 指纹一行（每行 ≤17 汉字 ≈272px），字高 20 → 60px。
     * 默认确认型面板高 150、正文区只有 y46..102（56px）放不下三行，
     * 所以用 content 型：面板高 content_h+92=156，按钮 y=108 */
    dlg.content_h = 64;
    dlg.ok_text = "信任新指纹";
    dlg.ok_w = 96; /* 5 个汉字 80px，默认 72 放不下 */
    dlg.danger = true;
    dlg.on_ok = hostkey_trust_apply;
    m = ui_ds_modal_open(s_pg, &dlg);
    c = ui_ds_modal_content(m);
    if (NULL == c) {
        return;
    }
    ui_ds_status_line(c, 0, 0, 280, "可能是服务器重装，也可能是", UI_DS_ST_ERR);
    ui_ds_status_line(c, 0, 20, 280, "有人在冒充它。确认无误后再信任。", UI_DS_ST_ERR);
    snprintf(s_dlg_msg, sizeof(s_dlg_msg), "新指纹 …%s", tail);
    ui_ds_status_line(c, 0, 40, 280, s_dlg_msg, UI_DS_ST_DIM);
}

/* 重试也不可能成功的类别（指纹不符/认证失败/协议错误）：自动重连到一半撞上
 * 它们时立即停下，别把 5 次退避白白打出去 */
static bool err_no_retry(SSH_ERR_KIND_E kind)
{
    return (SSH_ERR_HOSTKEY == kind) || (SSH_ERR_AUTH == kind) || (SSH_ERR_PROTO == kind);
}

/* 连接阶段失败（含握手/指纹/认证）：不自动重试——这些错误重试也不会成功，
 * 每 3 s 重来只会把服务器 sshd 的未认证连接数占满（真机上就被限流成
 * "Not allowed at this time"）。按类别给文案后直接回未连接形态 */
static void term_conn_failed(void)
{
    SSH_ERR_KIND_E kind = ssh_client_err_kind();

    PR_ERR("TERM conn failed (kind %d): %s", (int)kind, ssh_client_last_error());
    term_idle_restore(term_err_text(kind),
                      (SSH_ERR_AUTH == kind || SSH_ERR_PROTO == kind) ? UI_DS_ST_ERR
                                                                     : UI_DS_ST_WARN);
    if (SSH_ERR_HOSTKEY == kind) {
        hostkey_prompt_open();
    }
}

/* 自动重连次数用尽：停下回未连接形态（继续重试只会一直打服务器） */
static void term_retry_giveup(void)
{
    PR_ERR("TERM reconnect gave up after %d attempts", s_retry_cnt);
    term_idle_restore("重连多次失败，请稍后再试", UI_DS_ST_ERR);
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
        if (!s_connected_once) {
            char tail[9];

            s_connected_once = true; /* 只有"进过 shell 之后断开"才自动重连 */
            /* 首次连接记下了这台主机的密钥：走信息条 3 s 提示，不弹窗 */
            if (ssh_client_hostkey_new()) {
                fp_tail8(ssh_client_hostkey_fp(), tail, sizeof(tail));
                snprintf(s_note, sizeof(s_note), "已记住主机密钥（%s）", tail);
                s_note_until = now + 3000;
                PR_NOTICE("TERM hostkey: remembered new key of %s (...%s)", s_cfg.host, tail);
            }
        }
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
        if (s_cfg_ok && (SSH_ST_ERROR == st || SSH_ST_IDLE == st)) {
            if (!s_connected_once) {
                /* 连接阶段（含握手/指纹/认证）失败：不自动重试，回未连接形态 */
                term_conn_failed();
            } else if (0 == s_retry_at) {
                SSH_ERR_KIND_E kind = ssh_client_err_kind();

                if (err_no_retry(kind)) {
                    /* 已建立过连接，但重连时撞上指纹/认证/协议错误：重试也不会
                     * 成功（服务器重装、口令改了…），停下并给对应文案 */
                    term_conn_failed();
                } else if (s_retry_cnt >= TERM_RETRY_MAX) {
                    term_retry_giveup();
                } else {
                    /* 连接建立过之后断开：3 s 退避自动重连 */
                    s_retry_at = now + 3000;
                    snprintf(s_note, sizeof(s_note), "连接断开，3 秒后重连");
                    s_note_until = now + 3000;
                }
            } else if (now >= s_retry_at) {
                if (s_retry_cnt >= TERM_RETRY_MAX) {
                    /* 已重连满 5 次仍未回到 shell：停下，别再打服务器 */
                    term_retry_giveup();
                } else {
                    s_retry_at = now + 3000;
                    s_retry_cnt++;
                    PR_NOTICE("TERM RECONNECT #%d -> %s:%u (%s)", s_retry_cnt, s_cfg.host,
                              (unsigned)s_cfg.port, ssh_client_last_error());
                    (void)ssh_client_open(&s_cfg);
                }
            }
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

    /* 未连接形态：页壳状态行按列表空/非空刷新（动作提示有 3 s 保持期） */
    if (!s_conn_form) {
        idle_status_refresh();
    }
}

/* ---------- 对外接口 ---------- */

lv_obj_t *ui_term_create(lv_obj_t *page)
{
    ui_ds_page_cfg_t page_cfg = {0};
    ui_ds_list_cfg_t lcfg = {0};
    lv_obj_t *body = NULL;
    lv_obj_t *bar = NULL;
    lv_obj_t *root = NULL;

    if (NULL != s_pg) {
        return s_page; /* 已建（常驻页只建一次） */
    }

    s_page = page;
    lv_obj_remove_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);

    /* 页壳：标题"SSH 终端"/返回键（BACK_LAUNCHER，常驻页回启动器、连接不断）/
     * 内容区/底部状态行全部组件拥有；r11 起页头不放主操作，状态行由页面按
     * 列表空/非空与动作提示写 */
    page_cfg.title = "SSH 终端";
    page_cfg.back = UI_DS_BACK_LAUNCHER;
    page_cfg.back_gate = term_back_gate;
    page_cfg.status0 = "";
    s_pg = ui_ds_page_shell(page, &page_cfg);
    body = ui_ds_page_body(s_pg);
    root = ui_ds_page_root(s_pg);

    /* 连接形态容器：先临时进沉浸形态（body 铺满 412）再建，避免组件越界自检
     * 把 412 高容器当越界误报；建完退回普通形态并整体隐藏，进入连接形态
     * （form_apply）时再上屏。容器内几何与 r3a 逐像素一致 */
    ui_ds_page_workspace(s_pg, true);

    s_conn_box = lv_obj_create(body);
    lv_obj_remove_style_all(s_conn_box);
    lv_obj_set_pos(s_conn_box, 0, 0);
    lv_obj_set_size(s_conn_box, TERM_W, TERM_PAGE_H);
    lv_obj_remove_flag(s_conn_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_conn_box, LV_OBJ_FLAG_CLICKABLE); /* 透明容器自身不可点 */

    /* 顶部信息条：ssh 状态 + "断开"（键盘弹出时反向补偿，见 kbd_shift_apply） */
    bar = lv_obj_create(s_conn_box);
    lv_obj_remove_style_all(bar);
    lv_obj_set_pos(bar, 0, TERM_INFO_Y);
    lv_obj_set_size(bar, TERM_W, TERM_INFO_H);
    lv_obj_set_style_bg_color(bar, lv_color_hex(UI_COL_PANEL), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    s_info_bar = bar;

    /* 状态行：语义色五态 + DOT 截断（组件内建）；状态字加宽 150→184→212（右让
     * "断开"；212 恰好放下"已记住主机密钥（xxxxxxxx）"（7 汉字+括号+8 位=208px） */
    s_info_lbl = ui_ds_status_line(bar, 4, 0, 212, "SSH: 空闲 -", UI_DS_ST_INFO);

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
    {
        int bar_w = TERM_KEY_NUM * TERM_KEY_W + (TERM_KEY_NUM - 1) * TERM_KEY_GAP;
        int start_x = (TERM_W - bar_w) / 2;

        for (int i = 0; i < TERM_KEY_NUM; i++) {
            int x = start_x + i * (TERM_KEY_W + TERM_KEY_GAP);
            lv_obj_t *btn =
                ui_ds_btn_bar_at(s_conn_box, x, TERM_KEYS_Y + 2, TERM_KEY_W, TERM_KEYS_H - 4,
                                 s_key_labels[i],
                                 (TERM_KEY_NUM - 1 == i) ? UI_DS_BTN_TEAL : UI_DS_BTN_CARD,
                                 key_bar_cb);

            if (btn != NULL) {
                lv_obj_set_user_data(btn, (void *)(intptr_t)i);
            }
        }
    }

    /* 建完退回普通形态，连接容器整体隐藏待命 */
    ui_ds_page_workspace(s_pg, false);
    lv_obj_add_flag(s_conn_box, LV_OBJ_FLAG_HIDDEN);

    /* ---- 未连接形态（body 普通形态 320x332，无内边距，页边距 12）---- */

    /* 提示行 (12,0,296)：三级字色 */
    s_hint = ui_ds_status_line(body, 12, 0, 296, "点一台主机即可连接", UI_DS_ST_DIM);

    /* 主机列表 (12,24,296,248)：包一层无样式容器便于整组显隐（连接形态时藏） */
    s_list_host = lv_obj_create(body);
    lv_obj_remove_style_all(s_list_host);
    lv_obj_set_pos(s_list_host, TERM_LIST_X, TERM_LIST_Y);
    lv_obj_set_size(s_list_host, TERM_LIST_W, TERM_LIST_H);
    lv_obj_remove_flag(s_list_host, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_list_host, LV_OBJ_FLAG_CLICKABLE);

    lcfg.empty_text = "还没有主机";
    lcfg.on_click = host_row_click_cb; /* 点行=连接 */
    lcfg.on_edit = host_row_edit_cb;   /* 行内"编辑"钮 → 编辑面板 */
    s_list = ui_ds_list(s_pg, s_list_host, 0, 0, TERM_LIST_W, TERM_LIST_H, &lcfg);

    /* 底部按钮行 y=284："新建主机"主色 + "公钥"次色 */
    s_btn_new = ui_ds_btn_at(body, 12, TERM_BTN_Y, TERM_BTN_W, "新建主机", UI_DS_BTN_PRIMARY,
                             new_host_cb);
    s_btn_pub =
        ui_ds_btn_at(body, 164, TERM_BTN_Y, TERM_BTN_W, "公钥", UI_DS_BTN_SECONDARY, pubkey_btn_cb);

    /* 页根覆盖层：新建/编辑主机面板 + 公钥面板（建一次反复显隐） */
    host_panel_build(root);
    pubkey_panel_build(root);

    /* 一次性迁移：SSH 条目为 0 且全局配置有主机 → 导入一条进列表 */
    host_migrate_once();
    host_list_refresh();

    info_refresh();
    lv_timer_create(term_timer_cb, 100, NULL);

    PR_NOTICE("TERM page: shell+host list ready, canvas %dx%d, %dx%d cells", TERM_W, TERM_H,
              VT_COLS, VT_ROWS);

    return s_page;
}

void ui_term_on_show(void)
{
    s_visible = true;
    s_frames = 0;
    s_fps_t0 = (uint32_t)tal_system_get_millisecond();

    ssh_client_set_data_cb(__on_ssh_data);
    ui_kbd_set_raw_cb(__on_kbd_raw);

    /* 页壳生命周期：状态行复位后按当前形态立即同步一次（离开页面连接不断，
     * 回来还是连接形态）；键盘让位一并刷 */
    ui_ds_page_on_show(s_pg);
    s_status_hold_until = 0;
    page_status_reset();
    form_apply();
    kbd_shift_sync();
    if (!s_conn_form) {
        host_list_refresh(); /* 离开期间 store 可能有变：回页面重建一次 */
        idle_status_refresh();
    }
    info_refresh();
}

void ui_term_on_hide(void)
{
    s_visible = false;

    host_panel_close(); /* 面板关 + 收键盘 */
    pubkey_close();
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
