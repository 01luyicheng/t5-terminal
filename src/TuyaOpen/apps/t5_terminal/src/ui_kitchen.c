/**
 * @file ui_kitchen.c
 * @brief 计时器页面实现：3 张纵向卡片 + 公共操作区（作用于选中路）
 *
 * r5 改版：原"三列并排、每列自带 7 钮"（21 钮挤满一屏、七段管 17x34 站在
 * 灶台前看不清）改为"三张纵向卡片 + 一个公共操作区"，操作区只作用于当前
 * 选中的那一路：
 * - 卡片（296x64，body y=0/72/144）：名称（16px TEXT_HI，DOT 截断，点=
 *   命名弹窗）/ 状态行（"未计时 · 设 N 分"/"计时中"/"到点了"，语义色）/
 *   右侧 7 段管（24x48 数字 + 8 宽冒号，右缘离卡右 12px）；选中卡描边
 *   PRIMARY 2px，到点卡沿用 RING_FLASH/RING_DIM 闪烁对刷底色；
 * - 公共操作区：行 1 快捷时长 4 槽（68x40，常用时长按【选中路】记忆读，
 *   数值=选中路设定值的槽 PRIMARY 高亮；点=只设设定值，不再点了即开始，
 *   开始统一走主钮）；行 2 "-5 分/+5 分"（IDLE 态编辑设定值）+ 主钮
 *   （开始 PRIMARY / 取消 DANGER+二次确认 / 知道了 WARN 直达 ack）；
 * - 选中 s_sel 自动切换（refresh 内按状态沿触发，s_prev_st 记上一轮各路
 *   状态）：进页选第一 IDLE 路（on_show）；选中路开始计时 → 自动切下一
 *   IDLE 路；出现新到点路而选中路非 RING → 切第一个 RING 路（"知道了"
 *   立即可用）；
 * - 页壳状态行 = 上下文提示（按选中路状态给一句）。
 *
 * 数据层 kitchen.c（模块级 1s timer）与 250ms 快照刷新、页面切走/销毁计时
 * 照走的语义不变；本页 250ms timer 只拉快照刷新。
 *
 * M3.2 设计系统迁移（docs/design_system_v2.md §4.1 仪表型模板）：
 * - 骨架：ui_ds_page_shell(BACK_LAUNCHER)——标题/返回键组件拥有；
 * - 仪表主体：3 路 7 段管保留手写，色值全为 ui_theme 令牌（RING 闪烁对色
 *   0xef4444/0x7f1d1d 收编 UI_COL_RING_FLASH/UI_COL_RING_DIM 成对宏）；
 * - 按钮：全部 ui_ds_btn_at（快捷时长/±5/主钮三态），btn_new 工厂删除；
 * - 取消确认弹窗迁 ui_ds_modal（danger 型，遮罩/面板/按钮几何组件内定）；
 * - 命名弹窗迁 prompt 型 modal（快捷词行 prompt_quick 组件内定，键盘避让
 *   几何写死键盘顶 236 之下——§14.4 手写避让几何由此归零，ui_kbd_bind/
 *   unbind 义务随弹窗销毁由组件承担）；
 * - 上下文提示迁 shell 状态行（ui_ds_page_status，§4.1 仪表型 status 位）。
 *
 * 保留的既有成果（一条不丢）：
 * - 误触保护：计时中"取消"弹二次确认（做饭手湿误触代价高）；"知道了"直达
 *   不确认（到点停止是高频操作，不该有摩擦）；
 * - ±5 分步进（做饭场景减少连点；细调交给快捷时长直达）；
 * - 快捷时长槽位（常用时长优先，默认 1/3/5/10 补足）与设定值联动；
 * - 常用时长按每路分别记忆（quick_slots 按 sel 路读取）；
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

/* ---------- 7 段管（ui_sleep.c 同款千分比几何，24x48 数字） ---------- */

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

/* 卡片几何（body 320x332 内，r5 卡片式布局） */
#define KUI_CARD_X  12
#define KUI_CARD_W  296
#define KUI_CARD_H  64
#define KUI_CARD_DY 72      /* 卡片纵向步进（y = 0 / 72 / 144） */
#define KUI_NAME_X  12      /* 卡内名称/状态标签列 */
#define KUI_NAME_Y  8
#define KUI_NAME_W  150
#define KUI_ST_Y    38
#define KUI_SEG_X   174     /* 7 段管：右缘 284（卡右 -12），总宽 110 = 4*24+2*3+8 */
#define KUI_SEG_Y   8
#define KUI_SEG_DW  24
#define KUI_SEG_DH  48
#define KUI_SEG_GAP 3
#define KUI_COLON_W 8

/* 公共操作区（body 内，作用于 sel 路） */
#define KUI_QUICK_Y  216    /* 快捷时长行（高 40） */
#define KUI_QUICK_W  68
#define KUI_QUICK_DX 76     /* x = 12 / 88 / 164 / 240 */
#define KUI_STEP_Y   264    /* ±5 分 + 主钮行 */
#define KUI_STEP_W   68
#define KUI_MAIN_X   164
#define KUI_MAIN_W   144

static ui_ds_page_t *s_pg = NULL;

static int s_sel = 0;                                 /* 当前选中的路 */
static uint8_t s_prev_st[KTC_TIMER_MAX] = {0};        /* 上一轮各路状态（沿检测） */
static bool s_st_seen = false;                        /* 首帧只记录不触发沿 */

typedef struct {
    lv_obj_t *card;      /* 路卡片（点=选中；RING 闪红底） */
    lv_obj_t *lbl_name;  /* 名称标签（可点 → 命名弹窗） */
    lv_obj_t *lbl_st;    /* 状态标签（未计时·设 N 分/计时中/到点了） */
    SEG_CLOCK_T clk;
    uint32_t set_min;    /* 自定义设定值（±5 分步进编辑） */
    char edit_name[16];  /* UI 侧编辑名（启动时传数据层） */
} KUI_COL_T;

static KUI_COL_T s_col[KTC_TIMER_MAX];

/* 公共操作区（全局一份，作用于 s_sel） */
static lv_obj_t *s_btn_quick[4]; /* 快捷时长 4 槽 */
static lv_obj_t *s_btn_dec;      /* -5 分 */
static lv_obj_t *s_btn_inc;      /* +5 分 */
static lv_obj_t *s_btn_main;     /* 开始/取消/知道了 三态钮 */

/* 刷新缓存（250ms 快照里文本/样式没变不重复 set） */
static char s_nm_cache[KTC_TIMER_MAX][KTC_NAME_MAX];      /* 名称标签现文本 */
static char s_stc_cache[KTC_TIMER_MAX][24];               /* 状态标签现文本 */
static uint32_t s_bg_cache[KTC_TIMER_MAX];                /* 卡片底色 */
static uint32_t s_bc_cache[KTC_TIMER_MAX];                /* 卡片描边色 */
static char s_dec_cache[8];                               /* 行2左钮现文本（再煮/−5 分） */
static char s_qc_cache[4][12];                            /* 快捷钮现文本 */
static int s_qsty_cache[4] = {-1, -1, -1, -1};            /* 快捷钮现样式 */
static char s_main_cache[12];                             /* 主钮现文本 */
static int s_main_sty_cache = -1;                         /* 主钮现样式 */
static char s_hint_cache[48];                             /* 页壳状态行现文本 */

/* 弹窗共享缓冲（ui_ds_modal_cfg_t 字符串引用语义：须静态存储） */
static char s_cancel_msg[64]; /* 取消确认弹窗次行 */
static char s_name_title[32]; /* 命名弹窗标题 */
static int s_cancel_col = -1; /* 取消确认目标列快照（弹窗打开时刻） */

static lv_timer_t *s_timer = NULL;
static bool s_visible = false;
static uint32_t s_tick = 0;

static void refresh(void); /* 事件回调里做即时反馈用（定义在后） */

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
        .ok_text = "确定", /* r5b B2：与右侧"取消"拉开区分，防并排双"取消"误触 */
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
 * 键盘避让几何组件内定（面板挂顶部、底 < 键盘顶 236，不依赖键盘 show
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
    refresh(); /* 卡片名称标签立即跟上（不等 250ms 快照） */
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

/* 页头主操作槽"命名"：对当前选中的那一路打开命名弹窗（r5b B1：卡片名称
 * 标签不再可点，卡片任何位置点击都只是选中） */
static void primary_name_cb(void)
{
    if (s_sel < 0 || s_sel >= KTC_TIMER_MAX) {
        return;
    }
    dlg_build_name(s_sel);
}

/* ---------- 事件 ---------- */

/* 点卡片（名称标签以外的区域）= 选中该路 */
static void card_click_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));

    if (i < 0 || i >= KTC_TIMER_MAX) {
        return;
    }
    if (s_sel != i) {
        s_sel = i;
    }
    refresh(); /* 选中描边/公共操作区立即跟手，不等 250ms */
}

/* 快捷时长：只设选中路的设定值（开始统一走主钮）；仅未计时态可改 */
static void quick_cb(void *user_data)
{
    int slot = (int)(intptr_t)user_data;
    uint32_t slots[4];
    int n = 0;
    KTC_TIMER_T lanes[KTC_TIMER_MAX];

    if (s_sel < 0 || s_sel >= KTC_TIMER_MAX || slot < 0 || slot >= 4 ||
        !kitchen_status(lanes)) {
        return;
    }
    if (KTC_ST_IDLE != lanes[s_sel].st) {
        return; /* 仅未计时态可编辑设定值 */
    }
    quick_slots(s_sel, slots, &n);
    if (slot >= n) {
        return;
    }
    s_col[s_sel].set_min = slots[slot];
    refresh(); /* 状态行"未计时 · 设 N 分"+ 槽位高亮立即跟手 */
}

/* ±5 分步进（做饭场景减少连点；细调交给快捷时长直达）；仅未计时态可编辑 */
static void dec_inc_cb(void *user_data)
{
    bool inc = (0 != ((int)(intptr_t)user_data & 1));
    KTC_TIMER_T lanes[KTC_TIMER_MAX];

    if (s_sel < 0 || s_sel >= KTC_TIMER_MAX || !kitchen_status(lanes)) {
        return;
    }
    /* RING 态复用 ±5 按钮位（惊艳包 B 场景闭环，手湿免"回列表重设"）：
     * "+5 分"= 从现在再计时 5 分钟；"再煮" = 按原 lane 参数重启。lane 的
     * name/set_s 在 ack 前已拷进快照，kitchen_start 要求 IDLE，先 ack 止铃
     * 出队（队列摘除 + st 归 IDLE）再按快照重启（r5b A1 补回） */
    if (KTC_ST_RING == lanes[s_sel].st) {
        const char *name = ('\0' != s_col[s_sel].edit_name[0])
                               ? s_col[s_sel].edit_name
                               : (('\0' != lanes[s_sel].name[0]) ? lanes[s_sel].name : NULL);
        uint32_t again_min = (0u != lanes[s_sel].set_s / 60u) ? (lanes[s_sel].set_s / 60u)
                                                              : 1u;

        kitchen_ack(s_sel);
        if (inc) {
            kitchen_start(s_sel, 5, name);
        } else {
            kitchen_start(s_sel, again_min, name);
        }
        refresh(); /* RING→RUN 沿会让自动选中按规格切路 */
        return;
    }
    if (KTC_ST_IDLE != lanes[s_sel].st) {
        return; /* 仅未计时态可编辑设定值 */
    }
    if (inc) {
        s_col[s_sel].set_min = (s_col[s_sel].set_min + 5 > KTC_MAX_MIN)
                                   ? KTC_MAX_MIN
                                   : s_col[s_sel].set_min + 5;
    } else {
        s_col[s_sel].set_min = (s_col[s_sel].set_min <= 5) ? 1 : s_col[s_sel].set_min - 5;
    }
    refresh();
}

/* 主钮三态：IDLE=开始（PRIMARY）/ RUN=取消（DANGER，二次确认）/
 * RING=知道了（WARN，直达 ack 不确认） */
static void main_btn_cb(void *user_data)
{
    KTC_TIMER_T lanes[KTC_TIMER_MAX];

    (void)user_data;
    if (s_sel < 0 || s_sel >= KTC_TIMER_MAX || !kitchen_status(lanes)) {
        return;
    }
    if (KTC_ST_IDLE == lanes[s_sel].st) {
        s_col[s_sel].set_min = (0 == s_col[s_sel].set_min) ? 1 : s_col[s_sel].set_min;
        kitchen_start(s_sel, s_col[s_sel].set_min,
                      ('\0' != s_col[s_sel].edit_name[0]) ? s_col[s_sel].edit_name : NULL);
        /* 常用时长此时才记账（数据层 kitchen_start）；下一轮 refresh 沿检测
         * 自动切到下一 IDLE 路，槽位顺序变化也由缓存 diff 刷出 */
    } else if (KTC_ST_RUN == lanes[s_sel].st) {
        dlg_build_cancel(s_sel, lanes); /* 误触保护：二次确认 */
        return; /* 弹窗打开，不刷主钮 */
    } else if (KTC_ST_RING == lanes[s_sel].st) {
        kitchen_ack(s_sel); /* 到点停止高频操作，不设确认 */
    }
    refresh();
}

/* ---------- 刷新 ---------- */

static void refresh(void)
{
    KTC_TIMER_T lanes[KTC_TIMER_MAX];
    bool blink = (0 != (s_tick & 0x1));
    char buf[48];
    int sel = s_sel;

    if (!kitchen_status(lanes)) {
        return;
    }
    if (sel < 0 || sel >= KTC_TIMER_MAX) {
        sel = 0;
        s_sel = 0;
    }

    /* ---- 自动选中（按状态沿触发，s_prev_st 记上一轮各路状态） ---- */
    if (s_st_seen) {
        /* 规则 3：出现新到点路而选中路非 RING → 切第一个 RING 路
         * （"知道了"立即可用；RING 沿优先于规则 2） */
        if (KTC_ST_RING != lanes[sel].st) {
            for (int i = 0; i < KTC_TIMER_MAX; i++) {
                if (KTC_ST_RING == lanes[i].st && KTC_ST_RING != s_prev_st[i]) {
                    s_sel = i;
                    break;
                }
            }
        }
        /* 规则 2：选中路开始计时 → 自动选下一个 IDLE 路（若有），接着设 */
        if (KTC_ST_RUN == lanes[s_sel].st && KTC_ST_RUN != s_prev_st[s_sel]) {
            for (int j = 0; j < KTC_TIMER_MAX; j++) {
                if (KTC_ST_IDLE == lanes[j].st) {
                    s_sel = j;
                    break;
                }
            }
        }
    }
    sel = s_sel;

    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        KUI_COL_T *c = &s_col[i];
        const KTC_TIMER_T *ln = &lanes[i];
        const char *nm;
        char nm_buf[KTC_NAME_MAX];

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
            seg_clock_show(&c->clk, (int)c->set_min, 0, true); /* r5b C2：空闲冒号常亮 */
            seg_clock_color(&c->clk, UI_COL_DISABLED);
        }

        /* 名称标签：编辑名优先，其次数据层保留名，再否则"计时器 N"。
         * 颜色建时定死 TEXT_HI，这里只 diff 文本 */
        if ('\0' != c->edit_name[0]) {
            nm = c->edit_name;
        } else if ('\0' != ln->name[0]) {
            nm = ln->name;
        } else {
            snprintf(nm_buf, sizeof(nm_buf), "计时器 %d", i + 1);
            nm = nm_buf;
        }
        if (0 != strcmp(nm, s_nm_cache[i])) {
            snprintf(s_nm_cache[i], sizeof(s_nm_cache[i]), "%s", nm);
            lv_label_set_text(c->lbl_name, s_nm_cache[i]);
            (void)ui_ds_text_ok(s_nm_cache[i]);
        }

        /* 状态标签（§4.1 状态语义色：计时中=OK、到点=ERR、未计时=MID） */
        if (KTC_ST_RUN == ln->st) {
            snprintf(buf, sizeof(buf), "计时中");
        } else if (KTC_ST_RING == ln->st) {
            snprintf(buf, sizeof(buf), "到点了");
        } else {
            snprintf(buf, sizeof(buf), "未计时 · 设 %u 分", (unsigned)c->set_min);
        }
        if (0 != strcmp(buf, s_stc_cache[i])) {
            ui_ds_st_t st = (KTC_ST_RUN == ln->st)   ? UI_DS_ST_OK
                            : (KTC_ST_RING == ln->st) ? UI_DS_ST_ERR
                                                      : UI_DS_ST_INFO;

            snprintf(s_stc_cache[i], sizeof(s_stc_cache[i]), "%s", buf);
            ui_ds_status_line_set(c->lbl_st, s_stc_cache[i], st);
        }

        /* 卡片底色：到点闪红（沿用 RING_FLASH/RING_DIM 闪烁对），其余 CARD。
         * 描边：r5b B3 起恒 2px 只切颜色（1px↔2px 会让卡内内容左右跳 1px），
         * 选中 PRIMARY / 未选 BORDER */
        {
            uint32_t bg = (KTC_ST_RING == ln->st)
                              ? (blink ? UI_COL_RING_FLASH : UI_COL_RING_DIM)
                              : UI_COL_CARD;
            uint32_t bc = (sel == i) ? UI_COL_PRIMARY : UI_COL_BORDER;

            if (bg != s_bg_cache[i]) {
                lv_obj_set_style_bg_color(c->card, lv_color_hex(bg), 0);
                s_bg_cache[i] = bg;
            }
            if (bc != s_bc_cache[i]) {
                lv_obj_set_style_border_color(c->card, lv_color_hex(bc), 0);
                s_bc_cache[i] = bc;
            }
        }
    }

    /* ---- 公共操作区（作用于 sel 路） ---- */

    /* 快捷时长 4 槽（常用时长按【sel 路】记忆读；数值=sel 路设定值的槽
     * PRIMARY 高亮） */
    {
        uint32_t slots[4];
        int n = 0;

        quick_slots(sel, slots, &n);
        for (int k = 0; k < 4; k++) {
            if (k < n) {
                char t[12];
                /* r5b C1："开始"是本页唯一蓝色——等于当前设定值的档
                 * SECONDARY（石板灰），其余槽 GHOST（描边） */
                ui_ds_btn_style_t sty = (slots[k] == s_col[sel].set_min)
                                            ? UI_DS_BTN_SECONDARY
                                            : UI_DS_BTN_GHOST;

                snprintf(t, sizeof(t), "%u 分", (unsigned)slots[k]);
                if (0 != strcmp(t, s_qc_cache[k]) || sty != s_qsty_cache[k]) {
                    ui_ds_btn_set_text(s_btn_quick[k], t);
                    ui_ds_btn_set_style(s_btn_quick[k], sty);
                    snprintf(s_qc_cache[k], sizeof(s_qc_cache[k]), "%s", t);
                    s_qsty_cache[k] = (int)sty;
                }
                lv_obj_remove_flag(s_btn_quick[k], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_btn_quick[k], LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    /* 行 2 左钮随 sel 路状态换文案（r5b A1：RING=再煮，其余=−5 分） */
    {
        const char *dt = (KTC_ST_RING == lanes[sel].st) ? "再煮" : "-5 分";

        if (0 != strcmp(dt, s_dec_cache)) {
            ui_ds_btn_set_text(s_btn_dec, dt);
            snprintf(s_dec_cache, sizeof(s_dec_cache), "%s", dt);
        }
    }

    /* 主钮三态（§4.1：开始=PRIMARY / 运行取消=DANGER（r5 规格改：放弃类
     * 红色识别，弹二次确认）/ 到点知道了=WARN 止铃确认） */
    {
        const char *mt;
        ui_ds_btn_style_t ms;

        if (KTC_ST_RUN == lanes[sel].st) {
            mt = "取消";
            ms = UI_DS_BTN_DANGER;
        } else if (KTC_ST_RING == lanes[sel].st) {
            mt = "知道了";
            ms = UI_DS_BTN_WARN;
        } else {
            mt = "开始";
            ms = UI_DS_BTN_PRIMARY;
        }
        if (0 != strcmp(mt, s_main_cache) || ms != s_main_sty_cache) {
            ui_ds_btn_set_text(s_btn_main, mt);
            ui_ds_btn_set_style(s_btn_main, ms);
            snprintf(s_main_cache, sizeof(s_main_cache), "%s", mt);
            s_main_sty_cache = (int)ms;
        }
    }

    /* 页壳状态行：上下文提示（按 sel 路状态给一句；文本没变不重复 set） */
    {
        const char *hint;
        ui_ds_st_t hst;

        if (KTC_ST_RING == lanes[sel].st) {
            hint = "到点了，按「知道了」停止响铃";
            hst = UI_DS_ST_ERR;
        } else if (KTC_ST_RUN == lanes[sel].st) {
            hint = "计时中，到点自动响铃";
            hst = UI_DS_ST_INFO;
        } else {
            hint = "点时长或加减设定，再点开始"; /* r5b D1：压进一行 */
            hst = UI_DS_ST_DIM;
        }
        if (0 != strcmp(hint, s_hint_cache)) {
            ui_ds_page_status(s_pg, hint, hst);
            snprintf(s_hint_cache, sizeof(s_hint_cache), "%s", hint);
        }
    }

    /* 记录本轮状态（下一轮沿检测用） */
    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        s_prev_st[i] = (uint8_t)lanes[i].st;
    }
    s_st_seen = true;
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

/* 路卡片：CARD 底 / BORDER 1px / UI_RADIUS 圆角 / 按下态 PRESSED / 可点 */
static lv_obj_t *card_new(lv_obj_t *parent, int y, int i)
{
    lv_obj_t *card = lv_obj_create(parent);

    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, KUI_CARD_W, KUI_CARD_H);
    lv_obj_set_pos(card, KUI_CARD_X, y);
    lv_obj_set_style_bg_color(card, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(UI_COL_BORDER), 0);
    lv_obj_set_style_border_width(card, 2, 0); /* r5b B3：描边恒 2px */
    lv_obj_set_style_radius(card, UI_RADIUS, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(card, (void *)(intptr_t)i);
    lv_obj_add_event_cb(card, card_click_cb, LV_EVENT_CLICKED, NULL);
    return card;
}

void ui_kitchen_create(lv_obj_t *parent)
{
    ui_ds_page_cfg_t pcfg = {0};
    lv_obj_t *body = NULL;

    kitchen_init(); /* 幂等：模块 timer / 铃 / KV 记忆 */

    memset(s_col, 0, sizeof(s_col));
    memset(s_prev_st, 0, sizeof(s_prev_st));
    memset(s_nm_cache, 0, sizeof(s_nm_cache));
    memset(s_stc_cache, 0, sizeof(s_stc_cache));
    memset(s_bg_cache, 0, sizeof(s_bg_cache));
    memset(s_bc_cache, 0, sizeof(s_bc_cache));
    memset(s_dec_cache, 0, sizeof(s_dec_cache));
    memset(s_qc_cache, 0, sizeof(s_qc_cache));
    memset(s_qsty_cache, 0xff, sizeof(s_qsty_cache));
    memset(s_main_cache, 0, sizeof(s_main_cache));
    s_main_sty_cache = -1;
    memset(s_hint_cache, 0, sizeof(s_hint_cache));
    s_sel = 0;
    s_st_seen = false;
    s_cancel_col = -1;

    /* 页骨架（BACK_LAUNCHER：按需页"返回"回启动器，on_hide 由注册表链执行） */
    pcfg.title = "计时器";
    pcfg.back = UI_DS_BACK_LAUNCHER;
    pcfg.primary_text = "命名"; /* r5b B1：命名入口收进页头主操作槽 */
    pcfg.primary_cb = primary_name_cb;
    pcfg.status0 = "点时长或加减设定，再点开始";
    s_pg = ui_ds_page_shell(parent, &pcfg);
    body = ui_ds_page_body(s_pg);

    /* 三张路卡片（y = 0 / 72 / 144） */
    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        KUI_COL_T *c = &s_col[i];
        char nm[KTC_NAME_MAX];

        c->set_min = 3;
        c->card = card_new(body, KUI_CARD_DY * i, i);

        /* 名称标签（TEXT_HI、DOT 截断；r5b B1 起不可点——命名走页头"命名"，
         * 卡片任何位置点击都只是选中） */
        snprintf(nm, sizeof(nm), "计时器 %d", i + 1);
        c->lbl_name = ui_ds_status_line(c->card, KUI_NAME_X, KUI_NAME_Y, KUI_NAME_W,
                                        nm, UI_DS_ST_INFO);
        lv_obj_set_style_text_color(c->lbl_name, lv_color_hex(UI_COL_TEXT_HI), 0);

        /* 状态标签（TEXT_MID 起步，refresh 按状态切语义色） */
        c->lbl_st = ui_ds_status_line(c->card, KUI_NAME_X, KUI_ST_Y, KUI_NAME_W,
                                      "未计时 · 设 3 分", UI_DS_ST_INFO);

        /* 7 段管（卡内右侧，右缘离卡右 12px） */
        seg_clock_new(c->card, &c->clk, KUI_SEG_X, KUI_SEG_Y, KUI_SEG_DW, KUI_SEG_DH,
                      KUI_SEG_GAP, KUI_COLON_W, UI_COL_DISABLED);
    }

    /* 每路设定值初值 = 常用时长的第一名（无记忆用 3 分），快捷槽位随之 */
    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        uint32_t slots[4];
        int n = 0;

        quick_slots(i, slots, &n);
        if (n > 0) {
            s_col[i].set_min = slots[0];
        }
    }

    /* 公共操作区行 1：快捷时长 4 槽（x = 12 / 88 / 164 / 240） */
    for (int k = 0; k < 4; k++) {
        s_btn_quick[k] = ui_ds_btn_at(body, KUI_CARD_X + k * KUI_QUICK_DX, KUI_QUICK_Y,
                                      KUI_QUICK_W, "-", UI_DS_BTN_SECONDARY, quick_cb);
        lv_obj_set_user_data(s_btn_quick[k], (void *)(intptr_t)k);
    }

    /* 公共操作区行 2：±5 分步进 + 主钮三态 */
    s_btn_dec = ui_ds_btn_at(body, KUI_CARD_X, KUI_STEP_Y, KUI_STEP_W, "-5 分",
                             UI_DS_BTN_SECONDARY, dec_inc_cb);
    lv_obj_set_user_data(s_btn_dec, (void *)(intptr_t)0);
    s_btn_inc = ui_ds_btn_at(body, KUI_CARD_X + KUI_QUICK_DX, KUI_STEP_Y, KUI_STEP_W,
                             "+5 分", UI_DS_BTN_SECONDARY, dec_inc_cb);
    lv_obj_set_user_data(s_btn_inc, (void *)(intptr_t)1);
    s_btn_main = ui_ds_btn_at(body, KUI_MAIN_X, KUI_STEP_Y, KUI_MAIN_W, "开始",
                              UI_DS_BTN_PRIMARY, main_btn_cb);

    s_timer = lv_timer_create(timer_cb, 250, NULL);

    PR_NOTICE("KITCHEN page ready (cards+common ops, ui_ds)");
}

void ui_kitchen_on_show(void)
{
    KTC_TIMER_T lanes[KTC_TIMER_MAX];

    s_visible = true;
    /* 自动选中规则 1：进页选第一路 IDLE 的路，没有就选第 0 路 */
    if (kitchen_status(lanes)) {
        int sel = -1;

        for (int i = 0; i < KTC_TIMER_MAX; i++) {
            if (KTC_ST_IDLE == lanes[i].st) {
                sel = i;
                break;
            }
        }
        s_sel = (sel >= 0) ? sel : 0;
    }
    /* shell 生命周期：状态行复位为 cfg.status0（250ms timer 首拍即按 sel 路
     * 状态改写） */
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
    /* 删页根即整页回收：卡片对象/弹窗全是 shell 根的子孙件（弹窗结构随其
     * scrim 的 DELETE 释放，见 ui_ds.c modal_scrim_delete_cb） */
    ui_ds_page_delete(s_pg);
    s_pg = NULL;
    s_cancel_col = -1;
    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        memset(&s_col[i], 0, sizeof(s_col[i]));
    }
    memset(s_prev_st, 0, sizeof(s_prev_st));
    memset(s_nm_cache, 0, sizeof(s_nm_cache));
    memset(s_stc_cache, 0, sizeof(s_stc_cache));
    memset(s_qc_cache, 0, sizeof(s_qc_cache));
    s_main_cache[0] = '\0';
    s_hint_cache[0] = '\0';
    s_sel = 0;
    s_st_seen = false;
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
