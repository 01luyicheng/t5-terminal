/**
 * @file ui_kbd.c
 * @brief 自绘软键盘：5 行，数字行常驻，字母/大写/符号三种布局
 */

#include "ui_kbd.h"
#include "ui_font.h"
#include "ui_theme.h" /* 波 2b：按下态令牌（键帽按下高亮）；M3.4 总审：键域
                       * 三色收编 UI_COL_KBD_BG/KEY/KEY_FN（键盘独立视觉
                       * 体系，色值口径见 ui_theme.h 键域宏注释） */
#include "tal_api.h"

#include <string.h>

#define KBD_H 196 /* 波 2b：188→196（键帽 34→36：5*36 + 4*2 行距 + 上下 pad 8） */
#define KEY_H 36  /* 波 2b：34→36（触控豁免密度带内取上限，见 ui_theme.h 注释） */

/* 惊艳包 B：滑入/滑出动画的绝对 y 口径（480 屏，键盘顶 284=480-196）。
 * create 起 s_kbd 改绝对定位（弃 BOTTOM_MID align），set_y 全程绝对值 */
#define KBD_TOP_Y (480 - KBD_H)

static lv_obj_t *s_kbd = NULL;
static lv_obj_t *s_ta = NULL;
static UI_KBD_RAW_CB s_raw_cb = NULL; /* 非 NULL 表示原始回调模式（TERM 页用） */
static lv_obj_t *s_raw_owner = NULL;  /* raw 回调归属页面容器（按需应用销毁判定用） */
static int s_mode = 0; /* 0=小写 1=大写 2=符号 */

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

    del_timer_stop(); /* 键帽重建会让按住的 DEL 悬空，先停连删表 */
    lv_obj_clean(s_kbd);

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

/* ---------- 对外接口 ---------- */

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
    /* 滑入 180ms ease_out；滑出中途再唤起（y>284）从当前 y 起步接续 */
    lv_anim_del(s_kbd, kbd_y_anim_cb);
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_kbd);
    lv_anim_set_exec_cb(&a, kbd_y_anim_cb);
    lv_anim_set_values(&a, y0, KBD_TOP_Y);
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
