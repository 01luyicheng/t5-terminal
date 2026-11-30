/**
 * @file ui_kitchen.c
 * @brief 厨房计时器页面实现：3 列并行计时 UI
 *
 * 布局（shell body 320x332，每列 102px）：命名钮 / 7 段管 MM:SS（17x34 数字）/
 * 状态行 / 快捷时长 2x2（常用时长优先）/ ±5 分 / 主钮（开始-取消-知道了三态）。
 * 计时数据在 kitchen.c（模块级 1s timer），本页 250ms timer 只拉快照刷新；
 * 页面切走/销毁计时照走。
 *
 * M3.2 设计系统迁移（docs/design_system_v2.md §4.1 仪表型模板）：
 * - 骨架：ui_ds_page_shell(BACK_LAUNCHER)——标题/返回键组件拥有；
 * - 仪表主体：3 路 7 段管保留手写，色值全为 ui_theme 令牌（RING 闪烁对色
 *   0xef4444/0x7f1d1d 收编 UI_COL_RING_FLASH/UI_COL_RING_DIM 成对宏）；
 * - 按钮：全部 ui_ds_btn_at（名字钮/快捷时长/±5/主钮三态），btn_new 工厂删除；
 * - 取消确认弹窗迁 ui_ds_modal（danger 型，遮罩/面板/按钮几何组件内定）；
 * - 命名弹窗迁 prompt 型 modal（快捷词行 prompt_quick 组件内定，键盘避让
 *   几何写死键盘顶 256 之下——§14.4 手写避让几何由此归零，ui_kbd_bind/
 *   unbind 义务随弹窗销毁由组件承担）；
 * - 上下文提示迁 ui_ds_status_line（§4.1 仪表型 status 位）。
 *
 * 保留的既有成果（一条不丢）：
 * - 误触保护：计时中"取消"弹二次确认（做饭手湿误触代价高）；"知道了"直达
 *   不确认（到点停止是高频操作，不该有摩擦）；
 * - ±5 分步进（做饭场景减少连点；细调交给快捷时长直达）；
 * - 快捷时长槽位（常用时长优先，默认 1/3/5/10 补足）与设定值联动；
 * - ui_notify 到点全局事件在 kitchen.c 数据层（波 1），本页不碰；
 * - 跨页豁免条款：destroy 时 !kitchen_busy() 才回收模块 timer/铃缓冲。
 */

#include "ui_kitchen.h"
#include "ui_font.h"
#include "ui_app.h"
#include "ui_theme.h" /* 设计令牌 */
#include "ui_ds.h"    /* M3.2：设计系统组件库 */

#include "kitchen.h"

#include "tal_api.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

/* ---------- 7 段管（ui_sleep.c 同款千分比几何，缩小到 17x34） ---------- */

static const int16_t SEG_FRAC[7][4] = {
    {150, 0, 825, 137},   /* a */
    {700, 75, 975, 412},  /* b */
    {700, 575, 975, 912}, /* c */
    {150, 850, 825, 987}, /* d */
    {0, 575, 275, 912},   /* e */
    {0, 75, 275, 412},    /* f */
    {150, 425, 825, 562}, /* g */
};

static const uint8_t SEG_MAP[10] = {
    0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F,
};

typedef struct {
    lv_obj_t *digit[4][7];
    lv_obj_t *colon[2];
    uint32_t cur_color; /* 上次 applied 颜色（同值短路，见 seg_clock_color） */
} SEG_CLOCK_T;

static int seg_px(int permille, int base)
{
    return (permille * base + 500) / 1000;
}

static void seg_rect_new(lv_obj_t *parent, lv_obj_t *out[7], int dw, int dh, uint32_t color)
{
    for (int i = 0; i < 7; i++) {
        lv_obj_t *r = lv_obj_create(parent);

        lv_obj_remove_style_all(r);
        lv_obj_set_size(r, seg_px(SEG_FRAC[i][2], dw) - seg_px(SEG_FRAC[i][0], dw),
                        seg_px(SEG_FRAC[i][3], dh) - seg_px(SEG_FRAC[i][1], dh));
        lv_obj_set_pos(r, seg_px(SEG_FRAC[i][0], dw), seg_px(SEG_FRAC[i][1], dh));
        lv_obj_set_style_bg_color(r, lv_color_hex(color), 0);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(r, 2, 0);
        lv_obj_clear_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
        out[i] = r;
    }
}

static void seg_clock_new(lv_obj_t *parent, SEG_CLOCK_T *clk, int x, int y, int dw, int dh,
                          int gap, int colon_w, uint32_t color)
{
    int colon_x = x + 2 * (dw + gap) + (colon_w - dw) / 2;

    for (int d = 0; d < 4; d++) {
        lv_obj_t *cell = lv_obj_create(parent);

        lv_obj_remove_style_all(cell);
        lv_obj_clear_flag(cell, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(cell, x + d * (dw + gap) + (d >= 2 ? colon_w : 0), y);
        lv_obj_set_size(cell, dw, dh);
        seg_rect_new(cell, clk->digit[d], dw, dh, color);
    }
    for (int i = 0; i < 2; i++) {
        lv_obj_t *dot = lv_obj_create(parent);

        lv_obj_remove_style_all(dot);
        lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(dot, colon_w, colon_w);
        lv_obj_set_pos(dot, colon_x, y + (0 == i ? dh * 3 / 10 : dh * 6 / 10));
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(color), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
        clk->colon[i] = dot;
    }
}

static void seg_set_digit(lv_obj_t *segs[7], int digit)
{
    uint8_t map = (digit < 0) ? 0 : SEG_MAP[digit];

    for (int i = 0; i < 7; i++) {
        if (map & (1u << i)) {
            lv_obj_remove_flag(segs[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(segs[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void seg_clock_show(SEG_CLOCK_T *clk, int m, int s, bool colon_on)
{
    if (m > 99) {
        m = 99;
    }
    if (s > 59) {
        s = 59;
    }
    seg_set_digit(clk->digit[0], m / 10);
    seg_set_digit(clk->digit[1], m % 10);
    seg_set_digit(clk->digit[2], s / 10);
    seg_set_digit(clk->digit[3], s % 10);
    for (int i = 0; i < 2; i++) {
        if (colon_on) {
            lv_obj_remove_flag(clk->colon[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(clk->colon[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void seg_clock_color(SEG_CLOCK_T *clk, uint32_t color)
{
    if (clk->cur_color == color) {
        return; /* 同值短路（审查建议）：250ms 刷新里颜色多数不变，
                 * 省 30 个对象的样式失效/重绘 */
    }
    clk->cur_color = color;
    for (int d = 0; d < 4; d++) {
        for (int i = 0; i < 7; i++) {
            lv_obj_set_style_bg_color(clk->digit[d][i], lv_color_hex(color), 0);
        }
    }
    for (int i = 0; i < 2; i++) {
        lv_obj_set_style_bg_color(clk->colon[i], lv_color_hex(color), 0);
    }
}

/* ---------- 页面状态 ---------- */

#define KUI_COL_W   102
#define KUI_SEG_DW  17
#define KUI_SEG_DH  34
#define KUI_SEG_GAP 2
#define KUI_COLON_W 6

/* body 内纵轴（shell body 320x332，M3.2 重排） */
#define KUI_NAME_Y  0
#define KUI_SEG_Y   44
#define KUI_ST_Y    82
#define KUI_QUICK_Y 102 /* 快捷 2x2 首行（次行 +44） */
#define KUI_STEP_Y  190 /* ±5 分 */
#define KUI_MAIN_Y  234 /* 主钮 */
#define KUI_HINT_Y  306 /* 上下文提示行 */

static const int COL_X[KTC_TIMER_MAX] = {2, 108, 214};

static ui_ds_page_t *s_pg = NULL;
static lv_obj_t *s_lbl_hint = NULL; /* 底部上下文提示行（status_line） */

typedef struct {
    lv_obj_t *btn_name;                  /* 名字钮（无名字显示"命名"） */
    SEG_CLOCK_T clk;
    lv_obj_t *lbl_st;                    /* 状态行（status_line） */
    lv_obj_t *btn_quick[4];              /* 快捷时长 2x2 */
    lv_obj_t *btn_dec;                   /* -5 分 */
    lv_obj_t *btn_inc;                   /* +5 分 */
    lv_obj_t *btn_main;                  /* 开始/取消/知道了 三态钮 */
    uint32_t set_min;                    /* 自定义设定值（±5 分步进编辑） */
    char edit_name[16];                  /* UI 侧编辑名（启动时传数据层） */
} KUI_COL_T;

static KUI_COL_T s_col[KTC_TIMER_MAX];

/* 弹窗共享缓冲（ui_ds_modal_cfg_t 字符串引用语义：须静态存储） */
static char s_cancel_msg[64]; /* 取消确认弹窗次行 */
static char s_name_title[32]; /* 命名弹窗标题 */
static int s_cancel_col = -1; /* 取消确认目标列快照（弹窗打开时刻） */

static lv_timer_t *s_timer = NULL;
static bool s_visible = false;
static uint32_t s_tick = 0;

/* ---------- UTF-8 安全截断（kitchen.c __utf8_fit 同款，独立交付各自带一份） ---------- */

static size_t __utf8_fit(const char *s, size_t cap)
{
    size_t used = 0;
    size_t i = 0;

    while (s[i]) {
        uint8_t c = (uint8_t)s[i];
        size_t len = (c < 0x80)       ? 1
                     : ((c & 0xE0) == 0xC0) ? 2
                     : ((c & 0xF0) == 0xE0) ? 3
                     : ((c & 0xF8) == 0xF0) ? 4
                                            : 1;

        if (used + len > cap) {
            break;
        }
        used += len;
        i += len;
    }

    return used;
}

/* 名字钮文字：编辑名优先，其次数据层保留名，再否则"命名" */
static void refresh_name_btn(int i, const KTC_TIMER_T *lanes)
{
    const char *text;

    if ('\0' != s_col[i].edit_name[0]) {
        text = s_col[i].edit_name;
    } else if ('\0' != lanes[i].name[0]) {
        text = lanes[i].name;
    } else {
        text = "命名";
    }
    ui_ds_btn_set_text(s_col[i].btn_name, text); /* 组件内自动 re-center */
}

/* ---------- 快捷时长槽位（常用时长优先，默认 1/3/5/10 补足） ---------- */

static void quick_slots(int i, uint32_t out[4], int *out_n)
{
    uint32_t rec[KTC_RECENT_N];
    int n = 0;
    int rec_n = 0;

    (void)kitchen_recent(i, rec, &rec_n);
    for (int k = 0; k < rec_n && n < 4; k++) {
        out[n++] = rec[k];
    }
    {
        static const uint32_t DEF[4] = {1, 3, 5, 10};

        for (int k = 0; k < 4 && n < 4; k++) {
            bool dup = false;

            for (int j = 0; j < n; j++) {
                if (out[j] == DEF[k]) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                out[n++] = DEF[k];
            }
        }
    }
    *out_n = n;
}

static void refresh_quick_btns(int i)
{
    uint32_t slots[4];
    int n = 0;
    char buf[12];

    quick_slots(i, slots, &n);
    for (int k = 0; k < 4; k++) {
        if (k < n) {
            snprintf(buf, sizeof(buf), "%u分", (unsigned)slots[k]);
            ui_ds_btn_set_text(s_col[i].btn_quick[k], buf);
            lv_obj_remove_flag(s_col[i].btn_quick[k], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_col[i].btn_quick[k], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ---------- 取消二次确认（danger 型 modal，M3.2 迁移） ----------
 * 误触保护：做饭手湿误触"取消"代价高，先确认；"知道了"（到点停止）直达。 */

static void dlg_cancel_ok_cb(void *ud)
{
    (void)ud;

    /* 弹窗已由组件先关（on_ok 先关弹窗再执行业务）。s_cancel_col 是打开
     * 弹窗那一刻的目标列快照 */
    if (s_cancel_col >= 0 && s_cancel_col < KTC_TIMER_MAX) {
        kitchen_cancel(s_cancel_col); /* UI 已确认，数据层直接执行 */
    }
    s_cancel_col = -1;
}

static void dlg_build_cancel(int i, const KTC_TIMER_T *lanes)
{
    static const ui_ds_modal_cfg_t k_dlg = {
        .title = "取消计时",
        .msg = s_cancel_msg, /* 打开前先格式化（见下），弹窗读同一缓冲 */
        .ok_text = "取消计时",
        .danger = true, /* 危险动作红色识别（§6.2-B3） */
        .on_ok = dlg_cancel_ok_cb,
        .on_cancel = NULL, /* 点遮罩/取消=只关弹窗（不取消计时） */
        .ud = NULL,
    };

    if ('\0' != s_col[i].edit_name[0]) {
        snprintf(s_cancel_msg, sizeof(s_cancel_msg), "确认取消「%s」的计时？",
                 s_col[i].edit_name);
    } else if ('\0' != lanes[i].name[0]) {
        snprintf(s_cancel_msg, sizeof(s_cancel_msg), "确认取消「%s」的计时？",
                 lanes[i].name);
    } else {
        snprintf(s_cancel_msg, sizeof(s_cancel_msg), "确认取消第 %d 路计时？", i + 1);
    }
    s_cancel_col = i;
    ui_ds_modal_open(s_pg, &k_dlg); /* 组件防重入：先关旧弹窗 */
}

/* ---------- 命名弹窗（prompt 型 modal + 快捷词行，M3.2 迁移） ----------
 * 键盘避让几何组件内定（面板挂顶部、底 < 键盘顶 256，不依赖键盘 show
 * 时序——原 wave3b 手写避让几何由此归零）；输入框 bind/弹窗销毁 unbind
 * 均由组件承担（shell on_hide 兜底）。快捷词（汤/饭/排骨/蛋/面/无）由
 * prompt_quick 承载：点=整词填入（"无"=清空）。 */

static const char *const KUI_QUICK[6] = {"汤", "饭", "排骨", "蛋", "面", ""};

static void dlg_name_ok_text_cb(const char *text, void *ud)
{
    int i = (int)(intptr_t)ud;

    if (i < 0 || i >= KTC_TIMER_MAX) {
        return;
    }
    /* 安全截断（不切半汉字）；空串 = 清除名字 */
    {
        size_t n = __utf8_fit(text, sizeof(s_col[i].edit_name) - 1);

        memset(s_col[i].edit_name, 0, sizeof(s_col[i].edit_name));
        memcpy(s_col[i].edit_name, text, n);
    }

    {
        KTC_TIMER_T lanes[KTC_TIMER_MAX];

        (void)kitchen_status(lanes);
        refresh_name_btn(i, lanes);
    }
}

static void dlg_build_name(int i)
{
    ui_ds_modal_cfg_t cfg = {0};

    snprintf(s_name_title, sizeof(s_name_title), "第 %d 路名称（可留空）", i + 1);
    cfg.title = s_name_title;
    cfg.prompt_max = 15; /* 最多 5 汉字（UI 显示层，字节上限） */
    cfg.prompt_prefill = ('\0' != s_col[i].edit_name[0]) ? s_col[i].edit_name : NULL;
    cfg.prompt_quick = KUI_QUICK; /* 空串词由组件显示为"无"=清空输入 */
    cfg.prompt_quick_n = 6;
    cfg.on_ok_text = dlg_name_ok_text_cb;
    cfg.ud = (void *)(intptr_t)i;
    ui_ds_modal_open(s_pg, &cfg); /* 组件防重入：先关旧弹窗 */
}

/* ---------- 事件（组件回调签名 void(*)(void*)，user_data 编码 列/槽） ---------- */

static void name_btn_cb(void *user_data)
{
    dlg_build_name((int)(intptr_t)user_data);
}

static void quick_cb(void *user_data)
{
    int i = (int)(intptr_t)user_data / 4;
    int slot = (int)(intptr_t)user_data % 4;
    uint32_t slots[4];
    int n = 0;

    if (i < 0 || i >= KTC_TIMER_MAX) {
        return;
    }
    quick_slots(i, slots, &n);
    if (slot >= n) {
        return;
    }

    s_col[i].set_min = slots[slot]; /* 快捷时长同时成为该列设定值 */
    kitchen_start(i, slots[slot], ('\0' != s_col[i].edit_name[0]) ? s_col[i].edit_name : NULL);
    refresh_quick_btns(i); /* 常用时长刚记了一笔，槽位顺序可能变化 */
}

static void dec_inc_cb(void *user_data)
{
    int i = (int)(intptr_t)user_data / 2;
    bool inc = (0 != ((int)(intptr_t)user_data & 1));
    KTC_TIMER_T lanes[KTC_TIMER_MAX];

    if (i < 0 || i >= KTC_TIMER_MAX) {
        return;
    }
    if (!kitchen_status(lanes)) {
        return;
    }
    /* RING 态复用 ±5 按钮位（惊艳包 B 场景闭环，手湿免"回列表重设"）：
     * "+5分" = 从现在再计时 5 分钟；"再煮" = 按原 lane 参数重启。lane 的
     * name/set_ms 在 ack 前已拷进快照，kitchen_start 要求 IDLE，先 ack 止铃
     * 出队（队列摘除 + st 归 IDLE）再按快照重启 */
    if (KTC_ST_RING == lanes[i].st) {
        const char *name = (lanes[i].name[0] ? lanes[i].name : NULL);

        kitchen_ack(i);
        if (inc) {
            kitchen_start(i, 5, name);
        } else {
            kitchen_start(i, (lanes[i].set_s / 60u) ? (lanes[i].set_s / 60u) : 1u, name);
        }
        return;
    }
    if (KTC_ST_IDLE != lanes[i].st) {
        return; /* 仅未计时态可编辑设定值 */
    }
    /* 波 2b：±1 分 → ±5 分步进（做饭场景减少连点；细调交给快捷时长直达） */
    if (inc) {
        s_col[i].set_min = (s_col[i].set_min + 5 > KTC_MAX_MIN) ? KTC_MAX_MIN
                                                                : s_col[i].set_min + 5;
    } else {
        s_col[i].set_min = (s_col[i].set_min <= 5) ? 1 : s_col[i].set_min - 5;
    }
}

static void main_btn_cb(void *user_data)
{
    int i = (int)(intptr_t)user_data;
    KTC_TIMER_T lanes[KTC_TIMER_MAX];

    if (i < 0 || i >= KTC_TIMER_MAX || !kitchen_status(lanes)) {
        return;
    }
    if (KTC_ST_IDLE == lanes[i].st) {
        s_col[i].set_min = (0 == s_col[i].set_min) ? 1 : s_col[i].set_min;
        kitchen_start(i, s_col[i].set_min,
                      ('\0' != s_col[i].edit_name[0]) ? s_col[i].edit_name : NULL);
        refresh_quick_btns(i);
    } else if (KTC_ST_RUN == lanes[i].st) {
        dlg_build_cancel(i, lanes); /* 误触保护：二次确认 */
    } else if (KTC_ST_RING == lanes[i].st) {
        kitchen_ack(i); /* 到点停止高频操作，不设确认 */
    }
}

/* ---------- 刷新 ---------- */

static void refresh(void)
{
    KTC_TIMER_T lanes[KTC_TIMER_MAX];
    bool blink = (0 != (s_tick & 0x1));
    char buf[48];
    int rings = kitchen_ring_count();

    if (!kitchen_status(lanes)) {
        return;
    }

    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        KUI_COL_T *c = &s_col[i];
        const KTC_TIMER_T *ln = &lanes[i];

        /* 7 段管：IDLE 显设定值（灰）/ RUN 显剩余三档紧迫色（惊艳包 B：>60s
         * ACCENT / ≤60s WARN / ≤10s RING_FLASH 亮红 + 冒号快闪——快闪即 250ms
         * 拍全速翻转，仅 ≤10s 启用；>10s 冒号 500ms 慢闪保秒针感）/ RING
         * 00:00 闪红（到点警示闪烁对色 UI_COL_RING_FLASH/DIM，非错误文本色）。
         * 段码色走 seg_clock_color 的同值短路，紧迫档切换只在翻转沿产生刷新 */
        if (KTC_ST_RUN == ln->st) {
            uint32_t col;

            if (ln->remain_s <= 10u) {
                col = UI_COL_RING_FLASH;
            } else if (ln->remain_s <= 60u) {
                col = UI_COL_WARN;
            } else {
                col = UI_COL_ACCENT;
            }
            seg_clock_show(&c->clk, (int)(ln->remain_s / 60u), (int)(ln->remain_s % 60u),
                           (ln->remain_s <= 10u) ? blink : (0 != (s_tick & 0x3)));
            seg_clock_color(&c->clk, col);
        } else if (KTC_ST_RING == ln->st) {
            seg_clock_show(&c->clk, 0, 0, blink);
            seg_clock_color(&c->clk, blink ? UI_COL_RING_FLASH : UI_COL_RING_DIM);
        } else {
            seg_clock_show(&c->clk, (int)c->set_min, 0, false);
            seg_clock_color(&c->clk, UI_COL_DISABLED);
        }

        /* 状态行（§4.1 状态语义色：计时中=ACCENT、到点=ERR、待机=DIM） */
        if (KTC_ST_RUN == ln->st) {
            ui_ds_status_line_set(c->lbl_st, "计时中", UI_DS_ST_ACCENT);
        } else if (KTC_ST_RING == ln->st) {
            ui_ds_status_line_set(c->lbl_st, "到点！", UI_DS_ST_ERR);
        } else {
            ui_ds_status_line_set(c->lbl_st, "未计时", UI_DS_ST_DIM);
        }

        /* 主钮三态（§4.1：开始=PRIMARY / 运行取消=WARN 忙碌警示 /
         * 到点知道了=SUCCESS 止铃确认） */
        if (KTC_ST_IDLE == ln->st) {
            ui_ds_btn_set_text(c->btn_main, "开始");
            ui_ds_btn_set_style(c->btn_main, UI_DS_BTN_PRIMARY);
        } else if (KTC_ST_RUN == ln->st) {
            ui_ds_btn_set_text(c->btn_main, "取消");
            ui_ds_btn_set_style(c->btn_main, UI_DS_BTN_WARN);
        } else {
            ui_ds_btn_set_text(c->btn_main, "知道了");
            ui_ds_btn_set_style(c->btn_main, UI_DS_BTN_SUCCESS);
        }

        /* ±5 按钮位随状态换语义（惊艳包 B 场景闭环）：RING 态 dec 位变"再煮"
         * （按原参数重启）、inc 位仍是"+5分"（从现在再计 5 分钟）；其余态恢复 */
        ui_ds_btn_set_text(c->btn_dec, (KTC_ST_RING == ln->st) ? "再煮" : "-5分");

        refresh_name_btn(i, lanes);
    }

    /* 底部上下文提示行（波 2b：说明书式静态文案 → 上下文提示） */
    if (rings > 0) {
        snprintf(buf, sizeof(buf), "到点 %d 路，按知道了停止（多路按先后响）", rings);
        ui_ds_status_line_set(s_lbl_hint, buf, UI_DS_ST_ERR);
    } else if (kitchen_busy()) {
        ui_ds_status_line_set(s_lbl_hint, "到点自动响铃，可在任意页面听到", UI_DS_ST_INFO);
    } else {
        ui_ds_status_line_set(s_lbl_hint, "点快捷时长直达；加减调自定义时长", UI_DS_ST_DIM);
    }
}

static void timer_cb(lv_timer_t *t)
{
    (void)t;

    if (NULL == s_pg) {
        return;
    }
    if (!s_visible) {
        return; /* 页面隐藏停刷新；kitchen.c 模块 timer 照走（计时/响铃不停） */
    }
    s_tick++;
    refresh();
}

/* ---------- 页面构建 ---------- */

void ui_kitchen_create(lv_obj_t *parent)
{
    ui_ds_page_cfg_t pcfg = {0};
    lv_obj_t *body = NULL;

    kitchen_init(); /* 幂等：模块 timer / 铃 / KV 记忆 */

    /* 页骨架（BACK_LAUNCHER：按需页"返回"回启动器，on_hide 由注册表链执行） */
    pcfg.title = "厨房计时";
    pcfg.back = UI_DS_BACK_LAUNCHER;
    s_pg = ui_ds_page_shell(parent, &pcfg);
    body = ui_ds_page_body(s_pg);

    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        KUI_COL_T *c = &s_col[i];
        int x = COL_X[i];

        memset(c, 0, sizeof(*c));
        c->set_min = 3;

        /* 名字钮（SECONDARY 描边灰底；动态名经 set_text，限宽 DOT 截断） */
        c->btn_name = ui_ds_btn_at(body, x, KUI_NAME_Y, KUI_COL_W, "命名",
                                   UI_DS_BTN_SECONDARY, name_btn_cb);
        lv_obj_set_user_data(c->btn_name, (void *)(intptr_t)i);
        {
            lv_obj_t *lbl = lv_obj_get_child(c->btn_name, 0);

            lv_obj_set_width(lbl, KUI_COL_W - 8);
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        }

        seg_clock_new(body, &c->clk, x + 11, KUI_SEG_Y, KUI_SEG_DW, KUI_SEG_DH,
                      KUI_SEG_GAP, KUI_COLON_W, UI_COL_DISABLED);

        c->lbl_st = ui_ds_status_line(body, x + 17, KUI_ST_Y, KUI_COL_W - 17, "未计时",
                                      UI_DS_ST_DIM);

        /* 快捷时长 2x2（常用时长优先，见 quick_slots） */
        for (int k = 0; k < 4; k++) {
            int bx = x + ((0 == (k & 1)) ? 0 : 53);
            int by = KUI_QUICK_Y + (k >> 1) * 44;

            c->btn_quick[k] = ui_ds_btn_at(body, bx, by, 49, "-", UI_DS_BTN_SECONDARY,
                                           quick_cb);
            lv_obj_set_user_data(c->btn_quick[k], (void *)(intptr_t)(i * 4 + k));
        }

        /* ±5 分步进（波 2b：±1 分 → ±5 分，减少连点） */
        c->btn_dec = ui_ds_btn_at(body, x, KUI_STEP_Y, 49, "-5分", UI_DS_BTN_SECONDARY,
                                  dec_inc_cb);
        lv_obj_set_user_data(c->btn_dec, (void *)(intptr_t)(i * 2));
        c->btn_inc = ui_ds_btn_at(body, x + 53, KUI_STEP_Y, 49, "+5分",
                                  UI_DS_BTN_SECONDARY, dec_inc_cb);
        lv_obj_set_user_data(c->btn_inc, (void *)(intptr_t)(i * 2 + 1));

        c->btn_main = ui_ds_btn_at(body, x, KUI_MAIN_Y, KUI_COL_W, "开始",
                                   UI_DS_BTN_PRIMARY, main_btn_cb);
        lv_obj_set_user_data(c->btn_main, (void *)(intptr_t)i);
    }

    /* 每列设定值初值 = 常用时长的第一名（无记忆用 3 分），快捷槽位随之 */
    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        uint32_t slots[4];
        int n = 0;

        quick_slots(i, slots, &n);
        if (n > 0) {
            s_col[i].set_min = slots[0];
        }
        refresh_quick_btns(i);
    }

    s_lbl_hint = ui_ds_status_line(body, 8, KUI_HINT_Y, 304,
                                   "点快捷时长直达；加减调自定义时长", UI_DS_ST_DIM);

    s_timer = lv_timer_create(timer_cb, 250, NULL);

    PR_NOTICE("KITCHEN page ready (ui_ds)");
}

void ui_kitchen_on_show(void)
{
    s_visible = true;
    /* shell 生命周期：状态行复位（本页提示在 body 内 status_line，250ms
     * timer 首拍即刷；shell 状态行未用） */
    ui_ds_page_on_show(s_pg);
}

void ui_kitchen_on_hide(void)
{
    /* shell 生命周期：收键盘（命名弹窗建过输入框时）+ 关本页弹窗（取消确认/
     * 命名）+ 清状态行——键盘/弹窗义务已组件化，不再依赖本页自觉 */
    ui_ds_page_on_hide(s_pg);
    s_visible = false;
    s_cancel_col = -1;
}

void ui_kitchen_destroy(void)
{
    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    /* 删页根即整页回收：列对象/弹窗全是 shell 根的子孙件（弹窗结构随其
     * scrim 的 DELETE 释放，见 ui_ds.c modal_scrim_delete_cb） */
    ui_ds_page_delete(s_pg);
    s_pg = NULL;
    s_lbl_hint = NULL;
    s_cancel_col = -1;
    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        memset(&s_col[i], 0, sizeof(s_col[i]));
    }
    s_visible = false;
    s_tick = 0;

    /* 模块级 timer 的"跨页豁免"条款（INTEGRATION §4.3）：有活动会话时
     * timer 必须残留（计时/响铃跨页照走；残留前提 = 回调零 LVGL 访问，
     * kitchen __tick_cb 只碰数据层）；无活动会话则顺手回收（删 timer/放
     * 铃缓冲），不留空转 timer——下次进页 kitchen_init 完整重建 */
    if (!kitchen_busy()) {
        kitchen_deinit();
    }

    PR_NOTICE("KITCHEN page destroyed");
}

bool ui_kitchen_visible(void)
{
    return s_visible;
}
