/**
 * @file ui_kbd.c
 * @brief 自绘软键盘：5 行，数字行常驻，字母/大写/符号三种布局
 */

#include "ui_kbd.h"
#include "ui_ime.h"
#include "ui_font.h"
#include "ui_theme.h" /* 波 2b：按下态令牌（键帽按下高亮）；M3.4 总审：键域
                       * 三色收编 UI_COL_KBD_BG/KEY/KEY_FN（键盘独立视觉
                       * 体系，色值口径见 ui_theme.h 键域宏注释） */
#include "gateway_client.h"
#include "ime_logic.h" /* 退避/排版/ctx/音节判定（纯逻辑，主机可测） */
#include "ui_notify.h"
#include "tal_api.h"

#include <string.h>

#define KBD_H 216 /* r10：196→216（键帽 36→40：216 = 5*40 + 4*2 行距 + 上下 pad 8） */
#define KEY_H 40  /* r10：36→40（达到 UI_TOUCH_MIN 触控标准，不再是豁免项，见 ui_theme.h 注释） */
/* 候选栏高 32px 叠在键帽区上方（不计入 KBD_H）：IME 激活时键盘总高 248，
 * 键帽区整体下移 32 使绝对位置不变（“收起”仍在 [252,436 315,475]）；
 * IME 未激活时总高仍 216、顶仍 264，各页让位与改造前一致。 */
#define KBD_H_IME    (KBD_H + UI_IME_BAR_H) /* 248 */
#define KBD_KEYS_H   KBD_H

/* 惊艳包 B：滑入/滑出动画的绝对 y 口径（480 屏）。
 * 无候选栏：顶 264=480-216；有候选栏：顶 232=480-248。
 * create 起 s_kbd 改绝对定位（弃 BOTTOM_MID align），set_y 全程绝对值 */
#define KBD_TOP_Y     (480 - KBD_H)
#define KBD_TOP_Y_IME (480 - KBD_H_IME)

static lv_obj_t *s_kbd = NULL;
static lv_obj_t *s_keys = NULL; /* 键帽区容器 320x216（候选栏在其上方，不在其中） */
static lv_obj_t *s_ta = NULL;
static UI_KBD_RAW_CB s_raw_cb = NULL; /* 非 NULL 表示原始回调模式（TERM 页用） */
static lv_obj_t *s_raw_owner = NULL;  /* raw 回调归属页面容器（按需应用销毁判定用） */
static int s_mode = 0; /* 0=小写 1=大写 2=符号 */

/* ---------- G3 云输入法（IME）拼音流状态机 ----------
 * 由键盘层统一管理：ui_kbd_show()/200ms 轮询按“中文输入开关(KV ime_cn) +
 * gw_available() + 当前目标非密码框”决定是否激活；页面无需各自调用。
 * 仅在小写字母态（s_mode==0）生效；密码框/大写/符号按原行为直通。
 * 失败分两类（ime_logic.c）：429/超时/网络 → 1s 起翻倍退避（上限 8s），期间
 * 字母直通英文，到点自动恢复；401/404 等明确不可用 → 英文直通 + 状态行提示一次。
 * 线程：全部在 LVGL 线程。500ms 静默自动触发 + 200ms 轮询均为 lv_timer，禁止阻塞。 */
#define IME_PY_MAX GW_IME_PY_MAX           /* 40 */
#define IME_PARTIAL_MAX UI_IME_PARTIAL_MAX /* 64 */
#define IME_CAND_WORD_MAX GW_IME_WORD_MAX  /* 64 */
#define IME_CAND_MAX GW_IME_CAND_MAX       /* 9 */

static bool s_ime_enabled = false;   /* IME 模式是否激活（键盘层判定结果） */
static bool s_ime_fatal_notified = false; /* fatal 提示是否已发过（只提示一次） */
static char s_ime_py[IME_PY_MAX + 1]; /* 拼音缓冲（≤40 字符，a-z） */
static uint32_t s_ime_gen = 0;        /* 最近一次 IME 请求代数（gw_ime_page 回填） */
static int s_ime_req_page = 0;        /* 最近一次请求的页码 */
static int s_ime_cur_page = 0;        /* 当前候选页页码（“下页”=cur+1） */
static char s_ime_req_py[IME_PY_MAX + 1]; /* 最近一次请求的拼音（响应过期判定） */
static bool s_ime_space_pending = false; /* 空格按下时请求未回：回来后上屏首选 */
static lv_timer_t *s_ime_timer = NULL;      /* 500ms 静默自动触发定时器 */
static lv_timer_t *s_ime_poll_timer = NULL; /* 200ms 轮询/激活态同步定时器（键盘隐藏暂停） */
static ime_backoff_t s_ime_backoff;   /* 失败退避状态机（ime_logic） */
static ime_ctx_ring_t s_ime_ctx;      /* ctx 联想环形缓冲（ime_logic） */
static uint32_t s_ime_last_req_ms = 0; /* 上次提交请求时刻（≥200ms 节流） */

/* 前向声明（定义在键盘重建/IME 段） */
static void kbd_layout_apply(void);
static void ime_mode_sync(bool snap);
static void ime_poll_once(void);
static void ime_handle_error(int err_code);
static int ime_submit(int page);
static void ime_bar_clear(const char *prompt);
static bool ime_target_ok(void);
static bool ime_handle_key(UI_KBD_KEY_T key, const char *ch);
static void ime_reset_buf(void);
static int kbd_target_top(void);

static const char *s_row_digits[10] = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"};
static const char *s_row_l1[10] = {"q", "w", "e", "r", "t", "y", "u", "i", "o", "p"};
static const char *s_row_l2[9] = {"a", "s", "d", "f", "g", "h", "j", "k", "l"};
static const char *s_row_l3[7] = {"z", "x", "c", "v", "b", "n", "m"};
static const char *s_row_s1[10] = {"!", "@", "#", "$", "%", "^", "&", "*", "(", ")"};
static const char *s_row_s2[9] = {"-", "_", "=", "+", "[", "]", "{", "}", ";"};
static const char *s_row_s3[9] = {"/", "\\", "|", ":", "'", "\"", "<", ">", "?"};

/* ---------- 工具 ---------- */

static lv_obj_t *row_new(void)
{
    lv_obj_t *r = lv_obj_create(s_keys);

    lv_obj_remove_style_all(r);
    lv_obj_set_width(r, lv_pct(100));
    lv_obj_set_height(r, KEY_H);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(r, 0, 0);
    lv_obj_set_style_pad_column(r, 2, 0);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);

    return r;
}

static lv_obj_t *key_base(lv_obj_t *row, const char *text, uint32_t bg)
{
    lv_obj_t *btn = lv_button_create(row);

    lv_obj_set_height(btn, KEY_H);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_text_color(btn, lv_color_hex(UI_COL_TEXT_HI), 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);

    lv_obj_t *lbl = lv_label_create(btn);

    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_center(lbl);

    return btn;
}

static lv_obj_t *key_fixed(lv_obj_t *row, const char *text, int w, uint32_t bg, lv_event_cb_t cb)
{
    lv_obj_t *btn = key_base(row, text, bg);

    lv_obj_set_width(btn, w);
    lv_obj_set_flex_grow(btn, 0);
    if (cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }

    return btn;
}

/* ---------- 回调 ---------- */

static void char_cb(lv_event_t *e)
{
    lv_obj_t *btn = (lv_obj_t *)lv_event_get_target(e);
    const char *ch = (const char *)lv_obj_get_user_data(btn);

    ui_kbd_action(UI_KBD_KEY_CHAR, ch);
}

static void shift_cb(lv_event_t *e)
{
    (void)e;
    ui_kbd_action(UI_KBD_KEY_SHIFT, NULL);
}

static void symbols_cb(lv_event_t *e)
{
    (void)e;
    ui_kbd_action(s_mode == 2 ? UI_KBD_KEY_LETTERS : UI_KBD_KEY_SYMBOLS, NULL);
}

/* 波 2b：DEL 长按 250ms 连删。不用 CLICKED（长按后松手还会补一次 CLICKED
 * 造成双删），改为 PRESSED 立即删一个 + 250ms lv_timer 连删，
 * RELEASED/PRESS_LOST/布局重建时停表。 */
static lv_timer_t *s_del_timer = NULL;

static void del_timer_cb(lv_timer_t *t)
{
    (void)t;
    ui_kbd_action(UI_KBD_KEY_DEL, NULL);
}

static void del_timer_stop(void)
{
    if (NULL != s_del_timer) {
        lv_timer_del(s_del_timer);
        s_del_timer = NULL;
    }
}

static void del_press_cb(lv_event_t *e)
{
    (void)e;
    del_timer_stop();
    ui_kbd_action(UI_KBD_KEY_DEL, NULL); /* 按下即删一个 */
    s_del_timer = lv_timer_create(del_timer_cb, 250, NULL); /* 之后每 250ms 连删 */
}

static void del_release_cb(lv_event_t *e)
{
    (void)e;
    del_timer_stop();
}

static void space_cb(lv_event_t *e)
{
    (void)e;
    ui_kbd_action(UI_KBD_KEY_SPACE, NULL);
}

static void enter_cb(lv_event_t *e)
{
    (void)e;
    ui_kbd_action(UI_KBD_KEY_ENTER, NULL);
}

static void hide_cb(lv_event_t *e)
{
    (void)e;
    ui_kbd_action(UI_KBD_KEY_HIDE, NULL);
}

static void rebuild_async(void *arg)
{
    (void)arg;

    if (s_kbd == NULL) {
        return;
    }

    /* P0 键盘 UAF 修复：候选栏的创建/销毁与 s_kbd 子件清理严格对齐。
     * 旧实现先 ui_ime_create 再 lv_obj_clean，s_bar 被释放但 ui_ime 内指针
     * 未清 → ui_kbd_hide() 无条件 ui_ime_hide() 写已释放对象（无需启用 IME
     * 即触发）。现在统一走 ui_ime_destroy() 把候选栏删掉并置 NULL，再清键帽区，
     * 最后重建候选栏并把可见态还原——任何时刻 ui_ime 的指针要么有效要么 NULL。 */
    bool ime_was_visible = ui_ime_is_visible();

    del_timer_stop(); /* 键帽重建会让按住的 DEL 悬空，先停连删表 */
    ui_ime_destroy();
    lv_obj_clean(s_kbd);
    s_keys = NULL;

    /* 键帽区容器（320x216，绝对定位在候选栏下方）：行全挂这里，flex 只排
     * 5 行键帽；候选栏 s_bar 是 s_kbd 的兄弟覆盖层，不占键帽区空间 */
    s_keys = lv_obj_create(s_kbd);
    lv_obj_remove_style_all(s_keys);
    lv_obj_set_size(s_keys, 320, KBD_KEYS_H);
    lv_obj_set_pos(s_keys, 0, 0);
    lv_obj_set_style_bg_opa(s_keys, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(s_keys, 4, 0);
    lv_obj_set_style_pad_row(s_keys, 2, 0);
    lv_obj_set_flex_flow(s_keys, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(s_keys, LV_OBJ_FLAG_SCROLLABLE);

    /* 候选栏重建：本函数是唯一创建点，保证每次重建后 s_bar 有效。
     * 先建键帽区再建候选栏，保证候选栏 z-order 在上、不被键帽盖住 */
    ui_ime_create(s_kbd);
    if (s_ime_enabled && ime_was_visible) {
        ui_ime_show();
    }

    /* 行 0：数字（始终存在） */
    lv_obj_t *r0 = row_new();

    for (int i = 0; i < 10; i++) {
        lv_obj_t *btn = key_base(r0, s_row_digits[i], UI_COL_CARD);

        lv_obj_set_width(btn, 0);
        lv_obj_set_flex_grow(btn, 1);
        lv_obj_set_user_data(btn, (void *)s_row_digits[i]);
        lv_obj_add_event_cb(btn, char_cb, LV_EVENT_CLICKED, NULL);
    }

    /* 行 1 */
    lv_obj_t *r1 = row_new();
    const char **row1 = (s_mode == 2) ? s_row_s1 : s_row_l1;

    for (int i = 0; i < 10; i++) {
        lv_obj_t *btn = key_base(r1, row1[i], UI_COL_KBD_KEY);

        lv_obj_set_width(btn, 0);
        lv_obj_set_flex_grow(btn, 1);
        lv_obj_set_user_data(btn, (void *)row1[i]);
        lv_obj_add_event_cb(btn, char_cb, LV_EVENT_CLICKED, NULL);
    }

    /* 行 2 */
    lv_obj_t *r2 = row_new();
    const char **row2 = (s_mode == 2) ? s_row_s2 : s_row_l2;

    for (int i = 0; i < 9; i++) {
        lv_obj_t *btn = key_base(r2, row2[i], UI_COL_KBD_KEY);

        lv_obj_set_width(btn, 0);
        lv_obj_set_flex_grow(btn, 1);
        lv_obj_set_user_data(btn, (void *)row2[i]);
        lv_obj_add_event_cb(btn, char_cb, LV_EVENT_CLICKED, NULL);
    }
    {
        /* DEL：不走 CLICKED，按下即删 + 长按 250ms 连删（见 del_press_cb） */
        lv_obj_t *del = key_fixed(r2, "DEL", 44, UI_COL_KBD_KEY_FN, NULL);

        lv_obj_add_event_cb(del, del_press_cb, LV_EVENT_PRESSED, NULL);
        lv_obj_add_event_cb(del, del_release_cb, LV_EVENT_RELEASED, NULL);
        lv_obj_add_event_cb(del, del_release_cb, LV_EVENT_PRESS_LOST, NULL);
        lv_obj_add_event_cb(del, del_release_cb, LV_EVENT_CANCEL, NULL);
    }

    /* 行 3 */
    lv_obj_t *r3 = row_new();

    if (s_mode == 2) {
        for (int i = 0; i < 9; i++) {
            lv_obj_t *btn = key_base(r3, s_row_s3[i], UI_COL_KBD_KEY);

            lv_obj_set_width(btn, 0);
            lv_obj_set_flex_grow(btn, 1);
            lv_obj_set_user_data(btn, (void *)s_row_s3[i]);
            lv_obj_add_event_cb(btn, char_cb, LV_EVENT_CLICKED, NULL);
        }
        key_fixed(r3, "回车", 44, UI_COL_PRIMARY, enter_cb);
    } else {
        key_fixed(r3, "SHIFT", 44, (s_mode == 1) ? UI_COL_PRIMARY : UI_COL_KBD_KEY_FN, shift_cb);
        for (int i = 0; i < 7; i++) {
            const char *ch = s_row_l3[i];
            char up[2] = {(char)(ch[0] - 32), 0};
            lv_obj_t *btn = key_base(r3, (s_mode == 1) ? up : ch, UI_COL_KBD_KEY);

            lv_obj_set_width(btn, 0);
            lv_obj_set_flex_grow(btn, 1);
            lv_obj_set_user_data(btn, (void *)ch);
            lv_obj_add_event_cb(btn, char_cb, LV_EVENT_CLICKED, NULL);
        }
        lv_obj_t *dot = key_base(r3, ".", UI_COL_KBD_KEY);

        lv_obj_set_width(dot, 0);
        lv_obj_set_flex_grow(dot, 1);
        lv_obj_set_user_data(dot, (void *)".");
        lv_obj_add_event_cb(dot, char_cb, LV_EVENT_CLICKED, NULL);
        key_fixed(r3, "回车", 44, UI_COL_PRIMARY, enter_cb);
    }

    /* 行 4：布局切换 / 空格 / 隐藏（波 2b：英文键帽 → 中文，字表已核对：
     * 空格/回车/收起 逐字在 lv_font_cjk_16 --symbols 中） */
    lv_obj_t *r4 = row_new();

    key_fixed(r4, (s_mode == 2) ? "ABC" : "123", 64, UI_COL_KBD_KEY_FN, symbols_cb);
    lv_obj_t *sp = key_base(r4, "空格", UI_COL_KBD_KEY);

    lv_obj_set_width(sp, 0);
    lv_obj_set_flex_grow(sp, 1);
    lv_obj_add_event_cb(sp, space_cb, LV_EVENT_CLICKED, NULL);
    key_fixed(r4, "收起", 64, UI_COL_KBD_KEY_FN, hide_cb);

    /* 重建后按当前 IME 态复位几何（候选栏 offset/键盘高/顶） */
    kbd_layout_apply();
}

static void request_rebuild(void)
{
    lv_async_call(rebuild_async, NULL);
}

/* ---------- G3 云输入法（IME）拼音流状态机 ---------- */

static uint32_t ime_now_ms(void)
{
    return (uint32_t)tal_system_get_millisecond();
}

static int kbd_target_top(void)
{
    return s_ime_enabled ? KBD_TOP_Y_IME : KBD_TOP_Y;
}

/* 键盘几何：候选栏激活时总高 248、键帽区下移 32，键帽绝对位置不变 */
static void kbd_layout_apply(void)
{
    int bar_h = s_ime_enabled ? UI_IME_BAR_H : 0;

    if (NULL == s_kbd) {
        return;
    }
    lv_obj_set_size(s_kbd, 320, KBD_H + bar_h);
    if (NULL != s_keys) {
        lv_obj_set_pos(s_keys, 0, bar_h);
    }
    if (s_ime_enabled) {
        ui_ime_show();
    } else {
        ui_ime_hide();
    }
}

/* 页面让位查询：当前键盘顶/总高（IME 激活与否动态返回 232/264、248/216） */
int ui_kbd_top_y(void)
{
    return kbd_target_top();
}

int ui_kbd_height(void)
{
    return KBD_H + (s_ime_enabled ? UI_IME_BAR_H : 0);
}

bool ui_kbd_ime_bar_active(void)
{
    return s_ime_enabled;
}

/* 密码框判定：lv_textarea 的 pwd_mode 位（ui_ds_textfield/设置页/弹窗均走它） */
static bool ime_ta_is_password(lv_obj_t *ta)
{
    if (NULL == ta) {
        return false;
    }
    if (!lv_obj_check_type(ta, &lv_textarea_class)) {
        return false;
    }
    return 0 != ((lv_textarea_t *)ta)->pwd_mode;
}

/* 当前上屏目标能否用拼音：raw 回调模式（终端/VNC）可用；textarea 非密码可用 */
static bool ime_target_ok(void)
{
    if (NULL != s_raw_cb) {
        return true;
    }
    if (NULL == s_ta) {
        return false;
    }
    return !ime_ta_is_password(s_ta);
}

/* 重置 IME 缓冲（不触发上屏，仅清拼音串/待上屏态） */
static void ime_reset_buf(void)
{
    s_ime_py[0] = '\0';
    s_ime_space_pending = false;
    s_ime_cur_page = 0;
}

static void ime_timer_reset(void)
{
    if (NULL != s_ime_timer) {
        lv_timer_reset(s_ime_timer);
    }
}

static void ime_timer_stop(void)
{
    if (NULL != s_ime_timer) {
        lv_timer_pause(s_ime_timer);
    }
}

static void ime_timer_resume(void)
{
    if (NULL != s_ime_timer) {
        lv_timer_resume(s_ime_timer);
    }
}

/* 清候选并按需显示提示（保留候选栏可见：IME 激活时它是键盘的一部分） */
static void ime_bar_clear(const char *prompt)
{
    ui_ime_set_cands(NULL, 0);
    ui_ime_set_more(false);
    ui_ime_set_partial(prompt);
    if (s_ime_enabled) {
        ui_ime_show();
    }
}

/* 上屏：把文本写入当前目标（textarea 或 raw 回调），清缓冲/翻页复位。
 * record_ctx=true 时把上屏词压入 ctx 环形缓冲（候选/首选）；回车原文上屏不压 */
static void ime_commit_text(const char *text, bool record_ctx)
{
    if (NULL == text || '\0' == text[0]) {
        return;
    }
    if (record_ctx) {
        ime_ctx_push(&s_ime_ctx, text);
    }
    if (NULL != s_raw_cb) {
        /* raw 回调模式：逐字节回调（TERM/VNC 等场景） */
        for (const char *p = text; *p; p++) {
            s_raw_cb((uint8_t)*p);
        }
    } else if (NULL != s_ta) {
        lv_textarea_add_text(s_ta, text);
    }
    ime_reset_buf();
    ime_timer_stop();
    ime_bar_clear("");
}

/* 提交 gw_ime_page：ctx 从环形缓冲按旧→新拷成指针数组（gw_ime_page 内拷贝） */
static int ime_submit(int page)
{
    const char *ptrs[IME_CTX_MAX];
    int n = 0;
    uint32_t gen = 0;
    int rt = 0;

    if (!s_ime_enabled || s_ime_py[0] == '\0') {
        return -1;
    }
    if (!ime_backoff_allowed(&s_ime_backoff, ime_now_ms())) {
        return -1;
    }
    n = ime_ctx_snapshot(&s_ime_ctx, ptrs, IME_CTX_MAX);
    rt = gw_ime_page(s_ime_py, ptrs, n, page, &gen);
    if (0 == rt) {
        s_ime_gen = gen;
        s_ime_req_page = page;
        snprintf(s_ime_req_py, sizeof(s_ime_req_py), "%s", s_ime_py);
        s_ime_last_req_ms = ime_now_ms();
    }
    return rt;
}

/* 失败处理：区分可退避与 fatal；fatal 时状态行提示一次并把文案留在候选栏 */
static void ime_handle_error(int err_code)
{
    (void)ime_backoff_on_error(&s_ime_backoff, err_code, ime_now_ms());
    ime_reset_buf();
    s_ime_req_py[0] = '\0';
    if (ime_backoff_fatal(&s_ime_backoff)) {
        if (!s_ime_fatal_notified) {
            s_ime_fatal_notified = true;
            ui_notify_post(UI_NOTIFY_GW_ERROR, "云端输入法不可用，请检查服务网关", -1);
        }
        ime_bar_clear("云端输入法不可用，请检查服务网关");
    } else {
        /* 退避期间字母直通英文：候选栏留空（几何不变，避免键盘跳动） */
        ime_bar_clear("");
    }
}

/* 500ms 静默自动触发：退避中每 500ms 重试，fatal 停表 */
static void ime_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_ime_enabled || s_ime_py[0] == '\0') {
        ime_timer_stop();
        return;
    }
    if (!ime_backoff_allowed(&s_ime_backoff, ime_now_ms())) {
        if (ime_backoff_fatal(&s_ime_backoff)) {
            ime_timer_stop();
        }
        return; /* 退避未到：保持正在运行，到点自动重查 */
    }
    {
        int rt = ime_submit(0);

        if (0 == rt) {
            ime_timer_stop();
        } else if (-2 == rt) {
            ime_handle_error(-2);
            ime_timer_stop();
        }
        /* -1 忙：保持定时器运行，500ms 后重试 */
    }
}

/* 检查 gw_status 快照并消费 IME 结果（只处理 type==IME，不抢其它页任务） */
static void ime_poll_once(void)
{
    gw_status_t st;
    static char cands[IME_CAND_MAX][IME_CAND_WORD_MAX];
    static char partial[IME_PARTIAL_MAX];
    bool more = false;
    bool got = false;
    int count = 0;

    if (!s_ime_enabled) {
        return;
    }
    gw_status(&st);
    if (GW_IDLE == st.state || GW_BUSY == st.state) {
        return;
    }
    if (GW_TASK_IME != st.type) {
        return; /* 非 IME 任务：留给设置/备忘录等所属页面 gw_ack，绝不误消费 */
    }
    if (GW_ERROR == st.state) {
        int code = st.err_code;

        gw_ack();
        ime_handle_error(code);
        return;
    }
    if (GW_RES_IME != st.result) {
        gw_ack();
        return;
    }
    got = gw_ime_cands(cands, IME_CAND_MAX, partial, sizeof(partial), &more, s_ime_gen);
    gw_ack();
    if (!got) {
        return;
    }
    if (0 != strcmp(s_ime_req_py, s_ime_py)) {
        /* 响应过期（用户又改了拼音）：丢弃，500ms 自动定时器会重查 */
        return;
    }
    ime_backoff_on_ok(&s_ime_backoff);
    s_ime_fatal_notified = false;
    s_ime_cur_page = s_ime_req_page;
    while (count < IME_CAND_MAX && '\0' != cands[count][0]) {
        count++;
    }
    if (s_ime_space_pending) {
        s_ime_space_pending = false;
        if (count > 0) {
            ime_commit_text(cands[0], true);
        } else {
            ime_commit_text(s_ime_py, false);
        }
        return;
    }
    ui_ime_set_cands(cands, count);
    ui_ime_set_more(more);
    ui_ime_set_partial(('\0' != partial[0]) ? partial : s_ime_py);
    ui_ime_show();
}

/* 键盘层激活态同步：开关(KV) + gw_available + 目标非密码/有绑定 */
static void ime_mode_sync(bool snap)
{
    bool visible = false;
    bool desired = false;
    bool was = s_ime_enabled;

    if (NULL == s_kbd) {
        return;
    }
    visible = !lv_obj_has_flag(s_kbd, LV_OBJ_FLAG_HIDDEN);
    desired = visible && gw_ime_enabled() && gw_available() && ime_target_ok();
    if (desired && !s_ime_enabled) {
        ui_kbd_ime_enable();
    } else if (!desired && s_ime_enabled) {
        s_ime_enabled = false;
        ime_reset_buf();
        s_ime_req_py[0] = '\0';
        ime_timer_stop();
        ui_ime_reset();
    }
    /* 每次同步都应用几何（hide 后 s_kbd 可能还留着 248 高/键帽偏移，show 时
     * 即使未激活 IME 也要复位成 216/偏移 0） */
    kbd_layout_apply();
    if (was != s_ime_enabled && snap && visible) {
        lv_obj_set_y(s_kbd, kbd_target_top());
    }
}

/* 200ms 轮询定时器：同步激活态 + 检查网关结果 */
void ui_kbd_ime_poll(void)
{
    if (NULL == s_kbd) {
        return;
    }
    ime_mode_sync(true);
    ime_poll_once();
}

static void ime_poll_timer_cb(lv_timer_t *t)
{
    (void)t;
    ui_kbd_ime_poll();
}

/* 按键入口：IME 消费返回 true；否则返回 false 走原英文/符号路径 */
static bool ime_handle_key(UI_KBD_KEY_T key, const char *ch)
{
    if (!s_ime_enabled || s_mode != 0) {
        return false;
    }
    if (!ime_target_ok()) {
        return false;
    }
    if (!ime_backoff_allowed(&s_ime_backoff, ime_now_ms())) {
        return false; /* 退避/fatal 期间：字母直通英文 */
    }
    switch (key) {
    case UI_KBD_KEY_CHAR: {
        char c = '\0';
        size_t len = 0;

        if (NULL == ch || '\0' == ch[0]) {
            return false;
        }
        c = ch[0];
        if (c < 'a' || c > 'z') {
            return false; /* 数字/符号直通 */
        }
        len = strlen(s_ime_py);
        if (len >= IME_PY_MAX) {
            return true; /* 缓冲满：吞掉多余字母，不写坏缓冲 */
        }
        s_ime_py[len] = c;
        s_ime_py[len + 1] = '\0';
        s_ime_cur_page = 0;
        s_ime_space_pending = false;
        /* 新字母进来先清旧候选，候选栏显示已输入拼音 */
        ui_ime_set_cands(NULL, 0);
        ui_ime_set_more(false);
        ui_ime_set_partial(s_ime_py);
        ui_ime_show();
        ime_timer_reset();
        ime_timer_resume();
        /* 合法音节结尾：≥200ms 节流提前出候选（避免每字母都发请求） */
        if (ime_py_ends_with_syllable(s_ime_py)) {
            uint32_t now = ime_now_ms();

            if ((int32_t)(now - s_ime_last_req_ms) >= (int32_t)IME_MANUAL_MIN_MS) {
                int rt = ime_submit(0);

                if (0 == rt) {
                    ime_timer_stop();
                } else if (-2 == rt) {
                    ime_handle_error(-2);
                    ime_timer_stop();
                }
            }
        }
        return true;
    }
    case UI_KBD_KEY_DEL: {
        size_t len = strlen(s_ime_py);

        if (0 == len) {
            return false; /* 缓冲空：走原删字符逻辑 */
        }
        s_ime_py[len - 1] = '\0';
        s_ime_cur_page = 0;
        s_ime_space_pending = false;
        ui_ime_set_cands(NULL, 0);
        ui_ime_set_more(false);
        ui_ime_set_partial(s_ime_py);
        if ('\0' != s_ime_py[0]) {
            ime_timer_reset();
            ime_timer_resume();
        } else {
            ime_timer_stop();
        }
        return true;
    }
    case UI_KBD_KEY_SPACE: {
        static char cands[IME_CAND_MAX][IME_CAND_WORD_MAX];
        static char partial[IME_PARTIAL_MAX];
        bool more = false;
        int rt = 0;

        if ('\0' == s_ime_py[0]) {
            return false; /* 缓冲空：正常空格 */
        }
        /* 已有当前拼音的候选 → 直接上屏首选 */
        if (0 == strcmp(s_ime_req_py, s_ime_py) &&
            gw_ime_cands(cands, IME_CAND_MAX, partial, sizeof(partial), &more,
                         s_ime_gen) &&
            '\0' != cands[0][0]) {
            ime_commit_text(cands[0], true);
            return true;
        }
        /* 还没候选：提交请求并记住待上屏（响应回来自动上屏首选） */
        rt = ime_submit(0);
        if (0 == rt) {
            s_ime_space_pending = true;
            ime_timer_stop();
        } else if (-2 == rt) {
            ime_handle_error(-2);
        } else {
            /* 忙：等当前请求返回；自动定时器保证新拼音最后仍会被查询 */
            s_ime_space_pending = true;
            ime_timer_reset();
            ime_timer_resume();
        }
        return true;
    }
    case UI_KBD_KEY_ENTER: {
        if ('\0' == s_ime_py[0]) {
            return false; /* 缓冲空：正常回车/换行 */
        }
        /* 回车 = 取消候选、原始拼音上屏（不压 ctx） */
        ime_commit_text(s_ime_py, false);
        return true;
    }
    default:
        return false;
    }
}

/* ---------- 对外接口（IME） ---------- */

void ui_kbd_ime_enable(void)
{
    if (!s_ime_enabled) {
        ime_backoff_reset(&s_ime_backoff);
        s_ime_fatal_notified = false;
    }
    s_ime_enabled = true;
    ime_reset_buf();
    s_ime_req_py[0] = '\0';
    ui_ime_reset();
    if (NULL == s_ime_timer) {
        s_ime_timer = lv_timer_create(ime_timer_cb, IME_AUTO_TRIGGER_MS, NULL);
        if (NULL != s_ime_timer) {
            lv_timer_pause(s_ime_timer);
        }
    }
    kbd_layout_apply();
}

void ui_kbd_ime_disable(void)
{
    s_ime_enabled = false;
    ime_reset_buf();
    s_ime_req_py[0] = '\0';
    ime_timer_stop();
    ui_ime_reset();
    kbd_layout_apply();
}

bool ui_kbd_ime_is_enabled(void)
{
    return s_ime_enabled;
}

void ui_ime_cand_pick(int idx)
{
    static char cands[IME_CAND_MAX][IME_CAND_WORD_MAX];
    static char partial[IME_PARTIAL_MAX];
    bool more = false;

    if (!s_ime_enabled || idx < 0 || idx >= IME_CAND_MAX) {
        return;
    }
    if (!ime_backoff_allowed(&s_ime_backoff, ime_now_ms())) {
        return;
    }
    if (gw_ime_cands(cands, IME_CAND_MAX, partial, sizeof(partial), &more, s_ime_gen)) {
        if ('\0' != cands[idx][0]) {
            ime_commit_text(cands[idx], true);
        }
    }
}

void ui_kbd_ime_next_page(void)
{
    int rt = 0;

    if (!s_ime_enabled || '\0' == s_ime_py[0]) {
        return;
    }
    if (!ime_backoff_allowed(&s_ime_backoff, ime_now_ms())) {
        return;
    }
    s_ime_space_pending = false;
    rt = ime_submit(s_ime_cur_page + 1);
    if (0 == rt) {
        ime_timer_stop();
    } else if (-2 == rt) {
        ime_handle_error(-2);
        ime_timer_stop();
    }
}

/* ---------- 对外接口（键盘） ---------- */

void ui_kbd_create(void)
{
    s_kbd = lv_obj_create(lv_screen_active());

    lv_obj_remove_style_all(s_kbd);
    lv_obj_set_size(s_kbd, 320, KBD_H);
    /* 绝对定位待命在屏底外（滑入起点；弃 BOTTOM_MID align——align 与
     * 动画 set_y 混用会把 y_ofs 叠加到 align 基准上，统一绝对 y 口径） */
    lv_obj_set_pos(s_kbd, 0, 480);
    lv_obj_set_style_bg_color(s_kbd, lv_color_hex(UI_COL_KBD_BG), 0);
    lv_obj_set_style_bg_opa(s_kbd, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_kbd, 0, 0);
    lv_obj_remove_flag(s_kbd, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_kbd, LV_OBJ_FLAG_HIDDEN);

    ime_ctx_init(&s_ime_ctx);
    ime_backoff_reset(&s_ime_backoff);

    /* 键帽区 + 候选栏统一由 rebuild_async 建（旧实现先建候选栏再被 clean 删掉，
     * 是 P0 键盘 UAF 的起点；现在 s_keys 容器 + 绝对定位候选栏，互不占布局） */
    rebuild_async(NULL);

    /* 200ms IME 轮询/激活态同步：键盘显示时恢复，隐藏时暂停（见 show/hide） */
    if (NULL == s_ime_poll_timer) {
        s_ime_poll_timer = lv_timer_create(ime_poll_timer_cb, 200, NULL);
        if (NULL != s_ime_poll_timer) {
            lv_timer_pause(s_ime_poll_timer);
        }
    }
}

/* 键盘 y 动画（惊艳包 B）：320x196 全键盘重绘，180ms@30fps≈5 帧可扛；
 * 实测掉帧把两处 180/150 降 120/100 */
static void kbd_y_anim_cb(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, v);
}

static void kbd_hide_ready_cb(lv_anim_t *a)
{
    (void)a;
    if (NULL != s_kbd) {
        lv_obj_add_flag(s_kbd, LV_OBJ_FLAG_HIDDEN);
    }
    /* 滑出完成后再退出 IME 激活态：隐藏期间保持 top_y=232/264 不变，
     * 避免各页让位在键盘尚未完全滑出时抖动 */
    s_ime_enabled = false;
}

void ui_kbd_show(void)
{
    lv_anim_t a;
    int32_t y0;
    int32_t target = KBD_TOP_Y;

    if (s_kbd == NULL) {
        return;
    }
    lv_obj_remove_flag(s_kbd, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_kbd);
    /* 键盘层统一判定 IME 激活：开关(KV ime_cn)+gw_available+目标非密码；
     * 页面无需各自调用 ui_kbd_ime_enable（密码框自动英文直通） */
    ime_mode_sync(false);
    target = kbd_target_top();
    if (NULL != s_ime_poll_timer) {
        lv_timer_resume(s_ime_poll_timer);
    }
    y0 = lv_obj_get_y(s_kbd);
    if (y0 <= KBD_TOP_Y) {
        /* 已在屏内（或正在屏内切换布局）：直接落位，不重播动画（同页 bind
         * 第二个输入框不闪；IME 开/关切换也避免键帽滑动） */
        lv_obj_set_y(s_kbd, target);
        return;
    }
    /* 滑入 180ms ease_out；滑出中途再唤起从当前 y 起步接续 */
    lv_anim_del(s_kbd, kbd_y_anim_cb);
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_kbd);
    lv_anim_set_exec_cb(&a, kbd_y_anim_cb);
    lv_anim_set_values(&a, y0, target);
    lv_anim_set_time(&a, 180);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

void ui_kbd_hide(void)
{
    lv_anim_t a;
    int32_t y0;

    if (s_kbd == NULL) {
        return;
    }
    if (lv_obj_has_flag(s_kbd, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    /* 收键盘：停 IME 轮询/自动触发、清拼音与候选、隐藏候选栏（不立刻改几何，
     * 滑出过程沿用当前尺寸；下次 show 会按激活态复位） */
    if (NULL != s_ime_poll_timer) {
        lv_timer_pause(s_ime_poll_timer);
    }
    ime_reset_buf();
    s_ime_req_py[0] = '\0';
    ime_timer_stop();
    ui_ime_reset();
    /* 滑出 150ms ease_in，到底再挂 HIDDEN（ready_cb 只在自然完成时跑；
     * 中途 show 会 lv_anim_del 掉滑出动画，HIDDEN 不会被误加） */
    lv_anim_del(s_kbd, kbd_y_anim_cb);
    y0 = lv_obj_get_y(s_kbd);
    if (y0 >= 480) {
        lv_obj_add_flag(s_kbd, LV_OBJ_FLAG_HIDDEN);
        s_ime_enabled = false; /* 已在屏外：无滑出动画，直接退出 IME 激活态 */
        return; /* 边界防御：直接藏 */
    }
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_kbd);
    lv_anim_set_exec_cb(&a, kbd_y_anim_cb);
    lv_anim_set_values(&a, y0, 480);
    lv_anim_set_time(&a, 150);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_ready_cb(&a, kbd_hide_ready_cb);
    lv_anim_start(&a);
}

bool ui_kbd_is_visible(void)
{
    if (s_kbd == NULL) {
        return false;
    }
    return !lv_obj_has_flag(s_kbd, LV_OBJ_FLAG_HIDDEN);
}

void ui_kbd_bind(lv_obj_t *ta)
{
    /* M2：HOME 输入框已删（时钟页换壳），NULL 不再有回退目标——按解绑处理。
     * ui_kbd_action 的 NULL 静默回退同样已随 M1 删除。 */
    if (ta == NULL) {
        ui_kbd_unbind();
        return;
    }
    /* 绑定文本框即回到 textarea 模式，避免 TERM 的原始回调串到别的页面 */
    s_raw_cb = NULL;
    s_ta = ta;
    /* 换目标：清掉上一条输入的拼音/候选，避免候选从上个输入框串过来 */
    ime_reset_buf();
    ui_ime_set_cands(NULL, 0);
    ui_ime_set_more(false);
    ui_ime_set_partial("");
    lv_obj_add_state(s_ta, LV_STATE_FOCUSED);
    ui_kbd_show();
}

void ui_kbd_unbind(void)
{
    /* 解绑即断开两种按键模式：textarea 绑定与 raw 回调一并清掉，再隐藏键盘。
     * M1 无调用点（页面切换的键盘显隐逻辑保持原样）；M2 按需页退出时调用，
     * 防止按需页的输入框/回调悬垂到已销毁对象。 */
    del_timer_stop(); /* 波 2b：切页时若手指仍按住 DEL，停掉连删表 */
    s_ta = NULL;
    s_raw_cb = NULL;
    s_raw_owner = NULL;
    ui_kbd_hide();
}

lv_obj_t *ui_kbd_active_ta(void)
{
    return s_ta;
}

void ui_kbd_set_raw_cb(UI_KBD_RAW_CB cb)
{
    /* 切换按键目标（textarea ↔ raw）：清掉上一条输入的拼音/候选，避免串台 */
    s_raw_cb = cb;
    ime_reset_buf();
    ui_ime_set_cands(NULL, 0);
    ui_ime_set_more(false);
    ui_ime_set_partial("");
}

void ui_kbd_raw_cb_set_owner(lv_obj_t *page)
{
    /* 记录 raw 回调的归属页面容器：按需应用在 on_show 里注册 raw_cb 后调用，
     * on_hide 里传 NULL 清除；RESIDENT 页（TERM/VNC）不必调用——它们不销毁 */
    s_raw_owner = page;
}

bool ui_kbd_raw_owner_in(const lv_obj_t *page)
{
    return s_raw_owner != NULL && page != NULL && s_raw_owner == page;
}

/* 原始模式下把按键映射成一个字节；返回 false 表示该键不产生字符 */
static bool raw_key_byte(UI_KBD_KEY_T key, const char *ch, uint8_t *out)
{
    switch (key) {
    case UI_KBD_KEY_CHAR: {
        char c = '\0';

        if (ch == NULL || ch[0] == '\0') {
            return false;
        }
        c = ch[0];
        if (s_mode == 1 && c >= 'a' && c <= 'z') {
            c = (char)(c - 32);
        }
        *out = (uint8_t)c;
        return true;
    }
    case UI_KBD_KEY_DEL:
        *out = 0x7F;
        return true;
    case UI_KBD_KEY_SPACE:
        *out = ' ';
        return true;
    case UI_KBD_KEY_ENTER:
        *out = '\r';
        return true;
    default:
        return false;
    }
}

void ui_kbd_action(UI_KBD_KEY_T key, const char *ch)
{
    /* 原始回调模式：不碰 textarea，直接回调已映射的字节 */
    if (s_raw_cb != NULL) {
        uint8_t b = 0;
        bool hit = raw_key_byte(key, ch, &b);

        /* 中文输入激活时先走拼音流（字母/DEL/空格/回车），其余键直通 raw */
        if (ime_handle_key(key, ch)) {
            return;
        }
        switch (key) {
        case UI_KBD_KEY_SHIFT:
            s_mode = (s_mode == 1) ? 0 : 1;
            request_rebuild();
            break;
        case UI_KBD_KEY_SYMBOLS:
            s_mode = 2;
            request_rebuild();
            break;
        case UI_KBD_KEY_LETTERS:
            s_mode = 0;
            request_rebuild();
            break;
        case UI_KBD_KEY_HIDE:
            ui_kbd_hide();
            break;
        default:
            break;
        }

        /* SHIFT 单发：打完一个大写字母自动回小写 */
        if (hit && UI_KBD_KEY_CHAR == key && s_mode == 1) {
            s_mode = 0;
            request_rebuild();
        }
        if (hit) {
            s_raw_cb(b);
        }
        return;
    }

    /* 无绑定（s_ta==NULL）时不再静默回退到 HOME 输入框：CHAR 分支下方的
     * NULL 防御直接 return，DEL/SPACE/ENTER 有 if (s_ta) 跳过。
     * 旧回退会把字符写进别的页面绑定过的输入框，属隐患，M1 移除；
     * raw_cb 模式不受影响（上方分支先行处理）。可发生此场景的输入路径
     * 均先经过 ui_kbd_bind（s_ta 必非 NULL），设备实际行为零变化。 */

    /* 中文输入激活时先走拼音流（字母/DEL/空格/回车），其余键按原逻辑 */
    if (ime_handle_key(key, ch)) {
        return;
    }

    /* 原逻辑（非 IME 模式或 IME 不处理的键） */
    switch (key) {
    case UI_KBD_KEY_CHAR: {
        if (s_ta == NULL || ch == NULL || ch[0] == '\0') {
            return;
        }
        char c = ch[0];

        if (s_mode == 1 && c >= 'a' && c <= 'z') {
            c = (char)(c - 32);
        }
        char buf[2] = {c, 0};

        lv_textarea_add_text(s_ta, buf);

        if (s_mode == 1) {
            s_mode = 0;
            request_rebuild();
        }
        break;
    }
    case UI_KBD_KEY_SHIFT:
        s_mode = (s_mode == 1) ? 0 : 1;
        request_rebuild();
        break;
    case UI_KBD_KEY_SYMBOLS:
        s_mode = 2;
        request_rebuild();
        break;
    case UI_KBD_KEY_LETTERS:
        s_mode = 0;
        request_rebuild();
        break;
    case UI_KBD_KEY_DEL:
        if (s_ta) {
            lv_textarea_delete_char(s_ta);
        }
        break;
    case UI_KBD_KEY_SPACE:
        if (s_ta) {
            lv_textarea_add_text(s_ta, " ");
        }
        break;
    case UI_KBD_KEY_ENTER:
        if (s_ta) {
            lv_textarea_add_text(s_ta, "\n");
        }
        break;
    case UI_KBD_KEY_HIDE:
        ui_kbd_hide();
        break;
    default:
        break;
    }
}
