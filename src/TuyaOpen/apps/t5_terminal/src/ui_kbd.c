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
#include "ui_notify.h"
#include "tal_api.h"

#include <string.h>

#define KBD_H 216 /* r10：196→216（键帽 36→40：216 = 5*40 + 4*2 行距 + 上下 pad 8） */
#define KEY_H 40  /* r10：36→40（达到 UI_TOUCH_MIN 触控标准，不再是豁免项，见 ui_theme.h 注释） */

/* 惊艳包 B：滑入/滑出动画的绝对 y 口径（480 屏，键盘顶 264=480-216）。
 * create 起 s_kbd 改绝对定位（弃 BOTTOM_MID align），set_y 全程绝对值 */
#define KBD_TOP_Y (480 - KBD_H)

static lv_obj_t *s_kbd = NULL;
static lv_obj_t *s_ta = NULL;
static UI_KBD_RAW_CB s_raw_cb = NULL; /* 非 NULL 表示原始回调模式（TERM 页用） */
static lv_obj_t *s_raw_owner = NULL;  /* raw 回调归属页面容器（按需应用销毁判定用） */
static int s_mode = 0; /* 0=小写 1=大写 2=符号 */

/* ---------- G3 云输入法（IME）拼音流状态机 ----------
 * 默认关闭，页面显式开启（ui_kbd_ime_enable）。仅在小写字母态（s_mode==0）生效。
 * 降级：IME 失败 1 次 → s_ime_degraded=true，后续字母直接上屏，不再触发查询；
 * 恢复：gw_available() 重新可用 或 用户重新开启 IME（ui_kbd_ime_enable 清 degraded）。
 * 线程：全部在 LVGL 线程。500ms 静默定时器为 lv_timer，禁止阻塞。 */
#define IME_PY_MAX GW_IME_PY_MAX   /* 40 */
#define IME_PARTIAL_MAX 64         /* partial 提示串上限（GW_IME_WORD_MAX 的 4 倍） */
#define IME_CAND_WORD_MAX GW_IME_WORD_MAX  /* 16 */
#define IME_CAND_MAX GW_IME_CAND_MAX       /* 9 */
#define IME_CTX_MAX GW_IME_CTX_MAX         /* 8 */
#define IME_AUTO_TRIGGER_MS 500            /* 500ms 静默自动触发 */

static bool s_ime_enabled = false;   /* IME 模式开关（默认关闭） */
static bool s_ime_degraded = false;  /* 降级标志：失败 1 次后置 true，直通英文 */
static char s_ime_py[IME_PY_MAX + 1]; /* 拼音缓冲（≤40 字符，a-z） */
static uint32_t s_ime_gen = 0;        /* 当前 IME 任务代数（gw_ime 提交时自增） */
static lv_timer_t *s_ime_timer = NULL; /* 500ms 静默自动触发定时器 */

/* ctx 联想：最近 8 个上屏词（静态数组，环形覆盖） */
static char s_ime_ctx[IME_CTX_MAX][IME_CAND_WORD_MAX];
static int s_ime_ctx_n = 0;

/* 记录上屏目标（textarea 或 raw 回调），候选点击时使用 */
static bool s_ime_raw_target = false; /* true=raw 回调模式，false=textarea */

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
    lv_obj_t *r = lv_obj_create(s_kbd);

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

    /* 候选栏重建：本函数是唯一创建点，保证每次重建后 s_bar 有效 */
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
}

static void request_rebuild(void)
{
    lv_async_call(rebuild_async, NULL);
}

/* ---------- G3 云输入法（IME）拼音流状态机 ---------- */

/* 重置 IME 缓冲（不触发上屏，仅清拼音串） */
static void ime_reset_buf(void)
{
    s_ime_py[0] = '\0';
}

/* 重置 500ms 定时器（新按键重置计时） */
static void ime_timer_reset(void)
{
    if (NULL != s_ime_timer) {
        lv_timer_reset(s_ime_timer);
    }
}

/* 停止 500ms 定时器 */
static void ime_timer_stop(void)
{
    if (NULL != s_ime_timer) {
        lv_timer_pause(s_ime_timer);
    }
}

/* 恢复 500ms 定时器 */
static void ime_timer_resume(void)
{
    if (NULL != s_ime_timer) {
        lv_timer_resume(s_ime_timer);
    }
}

/* ctx 联想：记录上屏词（环形覆盖，最多 8 个） */
static void ime_ctx_push(const char *word)
{
    if (NULL == word || '\0' == word[0]) {
        return;
    }
    if (s_ime_ctx_n < IME_CTX_MAX) {
        snprintf(s_ime_ctx[s_ime_ctx_n], IME_CAND_WORD_MAX, "%s", word);
        s_ime_ctx_n++;
    } else {
        /* 环形覆盖：左移一位，新词放末尾 */
        for (int i = 0; i < IME_CTX_MAX - 1; i++) {
            memcpy(s_ime_ctx[i], s_ime_ctx[i + 1], IME_CAND_WORD_MAX);
        }
        snprintf(s_ime_ctx[IME_CTX_MAX - 1], IME_CAND_WORD_MAX, "%s", word);
    }
}

/* 上屏：把文本写入当前目标（textarea 或 raw 回调），清缓冲/翻页复位 */
static void ime_commit_text(const char *text)
{
    if (NULL == text || '\0' == text[0]) {
        return;
    }
    ime_ctx_push(text); /* 记录到 ctx 联想 */

    if (s_ime_raw_target && NULL != s_raw_cb) {
        /* raw 回调模式：逐字节回调（TERM 等场景） */
        for (const char *p = text; *p; p++) {
            s_raw_cb((uint8_t)*p);
        }
    } else if (NULL != s_ta) {
        /* textarea 模式：直接写入 */
        lv_textarea_add_text(s_ta, text);
    }
    ime_reset_buf();
    ui_ime_reset();
    ime_timer_stop();
}

/* 提交 gw_ime：s_ime_ctx 是 char[8][16] 二维数组，不能强转成 const char*[]；
 * 必须先构造指针数组（否则 gw_ime 把拼音字节当前 4 字节指针 → HardFault，
 * 17_复核 §4.1 额外阻断）。ctx 由 gw_ime 拷贝，返回后本数组即可失效。 */
static int ime_gw_submit(void)
{
    const char *ptrs[IME_CTX_MAX];
    int i = 0;

    for (i = 0; i < s_ime_ctx_n && i < IME_CTX_MAX; i++) {
        ptrs[i] = s_ime_ctx[i];
    }
    return gw_ime(s_ime_py, ptrs, s_ime_ctx_n);
}

/* 500ms 静默自动触发：提交 gw_ime 查询 */
static void ime_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_ime_enabled || s_ime_degraded) {
        return;
    }
    if (s_ime_py[0] == '\0') {
        return; /* 空缓冲不查询 */
    }
    /* 提交 gw_ime（非阻塞，立即返回） */
    int rt = ime_gw_submit();
    if (0 == rt) {
        s_ime_gen++; /* 新任务代数，快照过滤用 */
    }
    /* -1=忙（上一次查询还在跑，忽略本次）
     * -2=未配置 host（降级处理） */
    if (-2 == rt) {
        s_ime_degraded = true;
        ui_ime_reset();
        ime_timer_stop();
        ui_notify_post(UI_NOTIFY_GW_ERROR, "云输入不可用", -1);
    }
}

/* IME 轮询：由 ui_kbd_action 或外部 timer 调用，检查 gw_status 快照 */
static void ime_poll(void)
{
    if (!s_ime_enabled) {
        return;
    }
    gw_status_t st;

    gw_status(&st);
    if (GW_IDLE == st.state) {
        return; /* 无任务 */
    }
    if (GW_BUSY == st.state) {
        return; /* 任务在跑 */
    }
    /* GW_DONE 或 GW_ERROR */
    if (GW_ERROR == st.state) {
        /* 降级：失败 1 次直通英文 */
        s_ime_degraded = true;
        ui_ime_reset();
        ime_timer_stop();
        ui_notify_post(UI_NOTIFY_GW_ERROR, "云输入不可用", -1);
        gw_ack();
        return;
    }
    /* GW_DONE：检查是否是 IME 任务 */
    if (GW_RES_IME != st.result || GW_TASK_IME != st.type) {
        gw_ack(); /* 非 IME 任务，忽略 */
        return;
    }
    /* 取候选（gen 过滤：仅当与提交时一致才返回） */
    static char cands[IME_CAND_MAX][IME_CAND_WORD_MAX];
    static char partial[IME_PARTIAL_MAX];

    if (gw_ime_cands(cands, IME_CAND_MAX, partial, sizeof(partial), s_ime_gen)) {
        /* 成功：写入候选栏 */
        ui_ime_set_cands(cands, IME_CAND_MAX);
        ui_ime_set_partial(partial);
        ui_ime_show();
    } else {
        /* 取候选失败（理论不会到这，gw_ack 前已确认 DONE） */
        ui_ime_reset();
    }
    gw_ack();
}

/* ---------- 对外接口（IME） ---------- */

void ui_kbd_ime_enable(void)
{
    s_ime_enabled = true;
    s_ime_degraded = false; /* 重新开启时清除降级 */
    ime_reset_buf();
    ui_ime_reset();
    /* 创建 500ms 定时器（初始暂停，有拼音时才启动） */
    if (NULL == s_ime_timer) {
        s_ime_timer = lv_timer_create(ime_timer_cb, IME_AUTO_TRIGGER_MS, NULL);
        lv_timer_pause(s_ime_timer);
    }
}

void ui_kbd_ime_disable(void)
{
    s_ime_enabled = false;
    ime_reset_buf();
    ui_ime_reset();
    ime_timer_stop();
    /* ctx 保留（下次开启 IME 时仍可联想） */
}

bool ui_kbd_ime_is_enabled(void)
{
    return s_ime_enabled;
}

void ui_ime_cand_pick(int idx)
{
    /* 由 ui_ime 候选按钮触发，idx 为候选序号 0..8 */
    if (!s_ime_enabled || idx < 0 || idx >= IME_CAND_MAX) {
        return;
    }
    /* 从候选栏取候选词（这里简化：重新查询 gw_ime_cands 取最新候选） */
    static char cands[IME_CAND_MAX][IME_CAND_WORD_MAX];
    static char partial[IME_PARTIAL_MAX];

    if (gw_ime_cands(cands, IME_CAND_MAX, partial, sizeof(partial), s_ime_gen)) {
        if (idx < IME_CAND_MAX && '\0' != cands[idx][0]) {
            ime_commit_text(cands[idx]);
        }
    }
}

void ui_kbd_ime_poll(void)
{
    ime_poll();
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
    lv_obj_set_style_pad_all(s_kbd, 4, 0);
    lv_obj_set_style_pad_row(s_kbd, 2, 0);
    lv_obj_set_flex_flow(s_kbd, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(s_kbd, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_kbd, LV_OBJ_FLAG_HIDDEN);

    /* 键帽 + 候选栏统一由 rebuild_async 建（候选栏必须先于键帽行创建，
     * 才能在 flex_column 下排在最上方；旧实现先建候选栏再被 clean 删掉，
     * 是 P0 键盘 UAF 的起点） */
    rebuild_async(NULL);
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
}

void ui_kbd_show(void)
{
    lv_anim_t a;
    int32_t y0;

    if (s_kbd == NULL) {
        return;
    }
    lv_obj_remove_flag(s_kbd, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_kbd);
    y0 = lv_obj_get_y(s_kbd);
    if (y0 <= KBD_TOP_Y) {
        return; /* 已在屏内终点：不重播（同页 bind 第二个输入框不闪） */
    }
    /* 滑入 180ms ease_out；滑出中途再唤起（y>264）从当前 y 起步接续 */
    lv_anim_del(s_kbd, kbd_y_anim_cb);
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_kbd);
    lv_anim_set_exec_cb(&a, kbd_y_anim_cb);
    lv_anim_set_values(&a, y0, KBD_TOP_Y);
    lv_anim_set_time(&a, 180);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);

    /* G3：键盘滑入时同步显示候选栏（如果 IME 模式开启且有候选） */
    if (s_ime_enabled && ui_ime_is_visible()) {
        ui_ime_show();
    }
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
    /* G3：键盘滑出时同步隐藏候选栏。候选栏生命周期由 rebuild_async 的
     * ui_ime_destroy/ui_ime_create 统一管理：s_bar 要么是有效对象、要么 NULL，
     * ui_ime_hide() 内部只做 NULL 判（不会再写已释放对象） */
    ui_ime_hide();
    /* 滑出 150ms ease_in，到底再挂 HIDDEN（ready_cb 只在自然完成时跑；
     * 中途 show 会 lv_anim_del 掉滑出动画，HIDDEN 不会被误加） */
    lv_anim_del(s_kbd, kbd_y_anim_cb);
    y0 = lv_obj_get_y(s_kbd);
    if (y0 >= 480) {
        lv_obj_add_flag(s_kbd, LV_OBJ_FLAG_HIDDEN);
        return; /* 已在屏外（边界防御）：直接藏 */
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
    s_raw_cb = cb;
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

    /* G3：IME 拼音流模式（仅在小写字母态 s_mode==0 生效，大写/符号态按原行为） */
    if (s_ime_enabled && !s_ime_degraded && s_mode == 0) {
        switch (key) {
        case UI_KBD_KEY_CHAR: {
            if (s_ta == NULL || ch == NULL || ch[0] == '\0') {
                return;
            }
            char c = ch[0];

            /* 仅小写字母 a-z 进拼音缓冲 */
            if (c >= 'a' && c <= 'z') {
                size_t len = strlen(s_ime_py);

                if (len < IME_PY_MAX) {
                    s_ime_py[len] = c;
                    s_ime_py[len + 1] = '\0';
                    /* 重置 500ms 定时器（新按键重置计时） */
                    ime_timer_reset();
                    ime_timer_resume();
                }
                /* 缓冲满（40 字符）后不再接受新字母 */
                return;
            }
            /* 非字母（数字/符号）直通上屏 */
            break;
        }
        case UI_KBD_KEY_DEL: {
            /* DEL 退格缓冲 */
            size_t len = strlen(s_ime_py);

            if (len > 0) {
                s_ime_py[len - 1] = '\0';
                if (len == 1) {
                    ime_timer_stop(); /* 缓冲空，停表 */
                } else {
                    ime_timer_reset();
                }
            } else {
                /* 缓冲空时 DEL 走原逻辑（删除 textarea 字符） */
                if (s_ta) {
                    lv_textarea_delete_char(s_ta);
                }
            }
            return;
        }
        case UI_KBD_KEY_SPACE: {
            /* 空格：立即触发查询并上屏首选（设计取舍：空格=确认上屏） */
            if (s_ime_py[0] != '\0') {
                ime_timer_stop();
                ime_poll(); /* 先取已有候选（如果有） */
                /* 如果还没有候选，提交查询 */
                static char cands[IME_CAND_MAX][IME_CAND_WORD_MAX];
                static char partial[IME_PARTIAL_MAX];

                if (!gw_ime_cands(cands, IME_CAND_MAX, partial, sizeof(partial), s_ime_gen)) {
                    /* 没有现成候选，提交新查询 */
                    int rt = ime_gw_submit();

                    if (0 == rt) {
                        s_ime_gen++;
                        /* 等待 gw_status 轮询（ime_poll 在 timer 里调） */
                        return;
                    }
                } else {
                    /* 有现成候选，上屏第一个 */
                    if (cands[0][0] != '\0') {
                        ime_commit_text(cands[0]);
                    }
                    return;
                }
            }
            /* 缓冲空时空格直通 */
            break;
        }
        case UI_KBD_KEY_ENTER: {
            /* 回车：取消候选，原文拼音上屏（设计取舍：回车=原文上屏） */
            if (s_ime_py[0] != '\0') {
                ime_commit_text(s_ime_py);
                return;
            }
            /* 缓冲空时回车走原逻辑 */
            break;
        }
        default:
            break;
        }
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
