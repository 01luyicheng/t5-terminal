/**
 * @file ui_pomo.c
 * @brief 专注页实现：自绘 7 段数码管时钟 + 状态按钮 + 7 天柱状图
 *
 * 为什么自绘 7 段数码管而不是 Montserrat_48：工程 Kconfig 只启用了
 * montserrat_14/16/24（见 .build/include/tuya_kconfig.h），48/64 未编译，
 * 启用它要动 app_default.config 并重编字体。7 段管 30 个小矩形对象由
 * LVGL 直接渲染，零配置依赖，观感就是"计时器"，与专注盒形态最贴。
 *
 * 线程约定：本文件全在 LVGL 线程；倒计时/铃声/统计在 pomo.c 工作线程，
 * UI 每 250ms 用 pomo_status() 拉快照刷新。
 *
 * 波 2a 打磨：
 * - "放弃"加二次确认弹窗（厨房"取消计时"同款卡片规范：280x120 + 边框 +
 *   双按钮）——误触即作废整轮，痛感最高的单点；
 * - 顶行 y=2 → y=8（UI_PAD_PAGE 节奏），返回键 50x24 → 60x36（触控达标），
 *   下方数码管/进度条/按钮/柱图整链下移对齐；
 * - 长休段色 0x34d399（与休息 0x4ade80 难分）→ UI_COL_ACCENT，配合
 *   "长休"文字双通道区分；全页硬编码色并入 ui_theme.h 令牌。
 * - RING 全局事件波 1 已接（pomo.c ui_notify_post），本页无需重复。
 */

#include "ui_pomo.h"
#include "ui_font.h"
#include "ui_app.h"
#include "ui_power.h" /* 息屏豁免注册表：pomo_hold_screen 运行期常亮 */
#include "ui_theme.h" /* 波 2a：设计令牌 */

#include "pomo.h"

#include "tal_api.h"

#include <stdio.h>
#include <string.h>

/* 数码管几何：单体 40x80，笔画厚 12，四位数 + 1 个冒号 */
#define SEG_W      40
#define SEG_H      80
#define DIGIT_GAP  6
#define COLON_W    12
#define CLOCK_X0   62
#define CLOCK_Y0   52 /* 波 2a：顶行下移后整链顺延（原 36，phase 行让位） */
#define BARS_MAX_H 64

/* 7 段位图：bit0=a(顶) 1=b(右上) 2=c(右下) 3=d(底) 4=e(左下) 5=f(左上) 6=g(中) */
static const uint8_t SEG_MAP[10] = {
    0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F,
};

/* 段几何（相对数字容器，LVGL area 含端点） */
static const lv_area_t SEG_GEO[7] = {
    {6, 0, 33, 11},   /* a: 顶 */
    {28, 6, 39, 33},  /* b: 右上 */
    {28, 46, 39, 73}, /* c: 右下 */
    {6, 68, 33, 79},  /* d: 底 */
    {0, 46, 11, 73},  /* e: 左下 */
    {0, 6, 11, 33},   /* f: 左上 */
    {6, 34, 33, 45},  /* g: 中 */
};

static lv_obj_t *s_page = NULL;
static lv_obj_t *s_digits[4][7] = {{0}};
static lv_obj_t *s_colon[2] = {0};
static lv_obj_t *s_lbl_status = NULL;
static lv_obj_t *s_lbl_phase = NULL;
static lv_obj_t *s_bar = NULL;
static lv_obj_t *s_btn_main = NULL;  /* 开始/暂停/继续 复用 */
static lv_obj_t *s_btn_giveup = NULL;
static lv_obj_t *s_btn_ack = NULL;
static lv_obj_t *s_overlay = NULL;   /* 整页点击层：空闲=开始 / RING=确认 */
static lv_obj_t *s_lbl_today = NULL;
static lv_obj_t *s_bar_fills[7] = {0};
static lv_obj_t *s_bar_lbls[7] = {0};
static bool s_visible = false;
static bool s_blink = false;
static uint32_t s_tick = 0;
static lv_timer_t *s_timer = NULL;   /* G8：刷新定时器句柄，destroy 时删除 */
static POMO_PHASE_E s_seg_color_phase = (POMO_PHASE_E)-1;
static lv_obj_t *s_dlg_giveup = NULL; /* 波 2a：放弃二次确认弹窗（挂 s_page） */

/* ---------- 基础控件 ---------- */

static lv_obj_t *label_new(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);

    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
    lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);

    return lbl;
}

static lv_obj_t *btn_new(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                         uint32_t bg, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);

    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COL_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, UI_RADIUS, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);

    lv_obj_t *lbl = label_new(btn, text, 0xffffff);

    lv_obj_center(lbl);
    if (NULL != cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }

    return btn;
}

/* 非交互容器的公共样式清理：不点亮、不接收点击（点击要透给整页 overlay） */
static void deco_obj(lv_obj_t *obj, int w, int h, uint32_t bg, int radius)
{
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE);
}

/* ---------- 数码管 ---------- */

static void seg_rect_new(lv_obj_t *parent, lv_obj_t *out[7])
{
    for (int i = 0; i < 7; i++) {
        lv_obj_t *r = lv_obj_create(parent);

        deco_obj(r, lv_area_get_width(&SEG_GEO[i]), lv_area_get_height(&SEG_GEO[i]),
                 UI_COL_ACCENT, 4);
        lv_obj_set_pos(r, SEG_GEO[i].x1, SEG_GEO[i].y1);
        lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN); /* 初始全灭 */
        out[i] = r;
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

static void seg_set_color(uint32_t color)
{
    for (int d = 0; d < 4; d++) {
        for (int i = 0; i < 7; i++) {
            lv_obj_set_style_bg_color(s_digits[d][i], lv_color_hex(color), 0);
        }
    }
    for (int i = 0; i < 2; i++) {
        lv_obj_set_style_bg_color(s_colon[i], lv_color_hex(color), 0);
    }
}

static void clock_show(uint32_t sec, bool colon_on)
{
    int m = (int)(sec / 60u);
    int s = (int)(sec % 60u);

    if (m > 99) {
        m = 99;
        s = 59;
    }
    seg_set_digit(s_digits[0], m / 10);
    seg_set_digit(s_digits[1], m % 10);
    seg_set_digit(s_digits[2], s / 10);
    seg_set_digit(s_digits[3], s % 10);

    for (int i = 0; i < 2; i++) {
        if (colon_on) {
            lv_obj_remove_flag(s_colon[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_colon[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ---------- 刷新 ---------- */

static void refresh_bars(const POMO_STATUS_T *st)
{
    for (int i = 0; i < 7; i++) {
        uint32_t v = st->bars[i];
        int h = (0 == v) ? 0 : (int)(v * 12u);

        if (h > BARS_MAX_H) {
            h = BARS_MAX_H;
        }
        if (0 == h) {
            lv_obj_add_flag(s_bar_fills[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(s_bar_fills[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_height(s_bar_fills[i], h);
            lv_obj_align(s_bar_fills[i], LV_ALIGN_BOTTOM_MID, 0, 0);
        }
        lv_label_set_text(s_bar_lbls[i], st->bars_lbl[i][0] ? st->bars_lbl[i] : "-");
    }
}

static void refresh(const POMO_STATUS_T *st)
{
    uint32_t color = UI_COL_ACCENT;
    const char *phase_txt = "专注";

    switch (st->phase) {
    case POMO_PHASE_FOCUS:
        phase_txt = "专注";
        color = UI_COL_ACCENT;
        break;
    case POMO_PHASE_BREAK:
        phase_txt = "休息";
        color = UI_COL_OK; /* 0x4ade80，收编进色板 */
        break;
    case POMO_PHASE_LBREAK:
        phase_txt = "长休"; /* 波 2a：原 0x34d399 与休息绿难分——色改浅蓝主强调
                             * + "长休"文字，颜色/文字双通道区分 */
        color = UI_COL_ACCENT;
        break;
    }
    if (s_seg_color_phase != st->phase) {
        s_seg_color_phase = st->phase;
        seg_set_color(color); /* 只在段切换时改色，避免每拍全量刷样式 */
    }

    /* 状态行 */
    if (POMO_ST_IDLE == st->st) {
        lv_label_set_text(s_lbl_status, "点屏幕任意处 = 开始专注");
    } else if (POMO_ST_RING == st->st) {
        lv_label_set_text_fmt(s_lbl_status, "%s完成！点屏幕确认", phase_txt);
    } else if (st->paused) {
        lv_label_set_text_fmt(s_lbl_status, "已暂停 · 第 %u 轮", (unsigned)(st->round + 1));
    } else {
        lv_label_set_text_fmt(s_lbl_status, "%s中 · 第 %u / %u 轮", phase_txt,
                              (unsigned)(st->round + 1), (unsigned)POMO_ROUNDS);
    }
    lv_obj_set_style_text_color(s_lbl_status, lv_color_hex(color), 0);

    /* 副行 */
    if (POMO_ST_RING == st->st) {
        lv_label_set_text(s_lbl_phase, "响铃中（3 声一组，响到确认为止）");
    } else if (st->paused) {
        lv_label_set_text(s_lbl_phase, "暂停");
    } else {
        lv_label_set_text(s_lbl_phase, "");
    }

    /* 时钟：空闲静置显示 25:00（无冒号），运行时冒号每 500ms 闪 */
    if (POMO_ST_IDLE == st->st) {
        clock_show(POMO_FOCUS_MIN * 60u, false);
    } else {
        clock_show(st->remain_s, s_blink);
    }

    /* 段进度条 */
    if (0 != st->total_s) {
        uint32_t done = st->total_s - st->remain_s;

        lv_bar_set_value(s_bar, (int32_t)(done * 100 / st->total_s), LV_ANIM_OFF);
    } else {
        lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    }

    /* 按钮态机：RING 态只留 确认 + 返回（主/放弃按钮先藏，避免"可点但无效"） */
    {
        lv_obj_t *main_lbl = lv_obj_get_child(s_btn_main, 0);

        if (POMO_ST_IDLE == st->st) {
            lv_label_set_text(main_lbl, "开始");
            lv_obj_set_style_bg_color(s_btn_main, lv_color_hex(UI_COL_PRIMARY), 0);
            lv_obj_add_flag(s_btn_giveup, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_btn_ack, LV_OBJ_FLAG_HIDDEN);
        } else if (POMO_ST_RING == st->st) {
            lv_obj_add_flag(s_btn_main, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_btn_giveup, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_btn_ack, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(s_btn_main, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(main_lbl, st->paused ? "继续" : "暂停");
            /* 继续=UI_COL_TEAL（次操作）/暂停=UI_COL_AMBER（暂停/忙碌）：
             * 波 2c 色板补齐后收编原 0x0f766e/0xb45309 字面量 */
            lv_obj_set_style_bg_color(s_btn_main,
                                      lv_color_hex(st->paused ? UI_COL_TEAL : UI_COL_AMBER), 0);
            lv_obj_remove_flag(s_btn_giveup, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_btn_ack, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* 整页 overlay：空闲与 RING 常驻（空闲=点哪都能开始，RING=点哪都算确认）；
     * RING 时 250ms 一闪提示"有铃在响" */
    if (POMO_ST_IDLE == st->st || POMO_ST_RING == st->st) {
        lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_opa(s_overlay, (POMO_ST_RING == st->st && s_blink) ? LV_OPA_10 : LV_OPA_TRANSP, 0);
    } else {
        lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    }

    /* 统计行 + 柱图每 2 秒刷一次（秒级足够） */
    if (0 == (s_tick & 0x07)) {
        if (st->stats_dirty) {
            /* 建议7：拔卡等导致统计写盘失败，明示"未落盘"，否则丢数据无感 */
            lv_label_set_text_fmt(s_lbl_today,
                                  "今日 %u 轮（放弃 %u）· 本周 %u 轮 · 统计未落盘（TF 卡？）",
                                  (unsigned)st->today_ok, (unsigned)st->today_fail,
                                  (unsigned)st->week_ok);
            lv_obj_set_style_text_color(s_lbl_today, lv_color_hex(UI_COL_WARN), 0);
        } else {
            lv_label_set_text_fmt(s_lbl_today, "今日 %u 轮（放弃 %u）· 本周 %u 轮",
                                  (unsigned)st->today_ok, (unsigned)st->today_fail,
                                  (unsigned)st->week_ok);
            lv_obj_set_style_text_color(s_lbl_today, lv_color_hex(UI_COL_TEXT_MID), 0);
        }
        refresh_bars(st);
    }
}

static void timer_cb(lv_timer_t *t)
{
    POMO_STATUS_T st;
    (void)t;

    if (NULL == s_page) {
        return;
    }
    s_tick++;
    s_blink = (0 != (s_tick & 0x01));

    if (pomo_status(&st)) {
        refresh(&st);
    }
}

/* ---------- 事件 ---------- */

static void main_btn_cb(lv_event_t *e)
{
    (void)e;

    POMO_STATUS_T st;

    if (!pomo_status(&st)) {
        return;
    }
    if (POMO_ST_IDLE == st.st) {
        pomo_start();
    } else if (POMO_ST_RUN == st.st) {
        pomo_pause_resume();
    }
    /* RING 态主按钮已隐藏；确认必须走 ack（显式按钮或整页点击） */
}

/* ---------- 放弃二次确认（波 2a，厨房"取消计时"同款卡片规范） ---------- */

static void dlg_giveup_close(void)
{
    if (NULL != s_dlg_giveup) {
        lv_obj_del(s_dlg_giveup);
        s_dlg_giveup = NULL;
    }
}

static void dlg_giveup_ok_cb(lv_event_t *e)
{
    POMO_STATUS_T st;
    (void)e;

    /* 弹窗期间会话可能自己跑完进 RING（giveup 按钮已被 refresh 藏起）：
     * 只有运行态（含暂停，paused 是 RUN 下的标志）才执行放弃，RING 态直接
     * 关弹窗（确认响铃走整页点击） */
    if (pomo_status(&st) && POMO_ST_RUN == st.st) {
        pomo_giveup(); /* UI 已确认，数据层直接执行（厨房同款） */
    }
    dlg_giveup_close();
}

static void dlg_giveup_no_cb(lv_event_t *e)
{
    (void)e;
    dlg_giveup_close();
}

/* "放弃"不再一键执行：先弹确认（误触即作废整轮，代价高，厨房同款）。
 * 弹窗挂 s_page（M1 规矩：按需页弹层不得挂 screen）。波 2c 对齐 UI_MODAL
 * 规范：补全屏黑 60% 遮罩层（原裸面板浮在页上、四周点击穿透），面板
 * 280 → 300（UI_MODAL_PANEL_W）。运行中本页 overlay 隐藏，点遮罩外/遮罩
 * 本身不会误触"点哪都行"层（遮罩 CLICKABLE 吃掉点击）；若弹窗期间段恰好
 * 跑完进 RING，overlay 恢复且垫底，点空白 = 确认响铃（铃优先，行为可预期） */
static void giveup_btn_cb(lv_event_t *e)
{
    lv_obj_t *panel = NULL;
    lv_obj_t *lbl = NULL;

    (void)e;
    dlg_giveup_close(); /* 幂等：重复触发先关旧的 */

    /* 全屏遮罩层（dlg_giveup_close 删它即整组回收） */
    s_dlg_giveup = lv_obj_create(s_page);
    lv_obj_remove_style_all(s_dlg_giveup);
    lv_obj_set_pos(s_dlg_giveup, 0, 0);
    lv_obj_set_size(s_dlg_giveup, 320, 412);
    lv_obj_set_style_bg_color(s_dlg_giveup, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_dlg_giveup, UI_MODAL_SCRIM_OPA, 0);
    lv_obj_remove_flag(s_dlg_giveup, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_dlg_giveup, LV_OBJ_FLAG_CLICKABLE); /* 吃掉下层点击 */

    panel = lv_obj_create(s_dlg_giveup);
    lv_obj_set_pos(panel, 10, 130);
    lv_obj_set_size(panel, UI_MODAL_PANEL_W, 120);
    lv_obj_set_style_bg_color(panel, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_radius(panel, UI_RADIUS_MODAL, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(UI_COL_WARN), 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    lbl = label_new(panel, "确认放弃本次专注？当前进度将作废", UI_COL_WARN);
    lv_obj_set_pos(lbl, 12, 14);
    lv_obj_set_width(lbl, 276);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);

    {
        lv_obj_t *ok = btn_new(panel, 12, 70, 120, 40, "放弃", UI_COL_DANGER,
                               dlg_giveup_ok_cb);

        (void)ok;
        (void)btn_new(panel, 148, 70, 120, 40, "继续", UI_COL_MODAL_CANCEL,
                      dlg_giveup_no_cb);
    }
}

static void ack_btn_cb(lv_event_t *e)
{
    (void)e;
    pomo_ack();
}

/* 空闲页整页点击 = 开始（"按键即开始"）；RING 态整页点击 = 确认 */
static void overlay_cb(lv_event_t *e)
{
    POMO_STATUS_T st;
    (void)e;

    if (!pomo_status(&st)) {
        return;
    }
    if (POMO_ST_RING == st.st) {
        pomo_ack();
    } else if (POMO_ST_IDLE == st.st) {
        pomo_start();
    }
}

static void back_btn_cb(lv_event_t *e)
{
    (void)e;
    /* 不停止会话：专注盒的核心价值就是"人走了表还在走"。
     * M2 适配：UI_PAGE_HOME 已随 5 tab 改版废弃，入口在启动器"生活"组，
     * 返回即回启动器（ui_app_launch，与格子进入同一接口）。 */
    ui_app_launch(UI_APP_ID_LAUNCHER);
}

/* ---------- 页面构建 ---------- */

void ui_pomo_create(lv_obj_t *parent)
{
    s_page = parent;

    (void)pomo_init(); /* 幂等：线程/铃声/统计在这里拉起 */

    /* 息屏豁免（v0.10 集成接入）：专注/休息/响铃期间保持常亮。
     * 注册表只在 LVGL 线程或持 disp lock 上下文动（tick 遍历同锁互斥），
     * ui_pomo_create 恒处于这两种上下文（开机建页/启动器点击/P8 自测）。
     * 常驻注册不随 destroy 注销：会话照跑期间豁免必须继续生效，
     * IDLE 态 pomo_hold_screen() 恒 false，不注册时也无副作用。 */
    if (0 != ui_power_exempt_register(pomo_hold_screen)) {
        PR_DEBUG("pomo power exempt already registered (or table full)");
    }

    /* 整页点击层最先建（垫底）：控件后建自然压在其上，点击优先级正确；
     * 空白区域点击落到它身上，实现"点哪都行" */
    s_overlay = lv_obj_create(parent);
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_size(s_overlay, 320, 412);
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(UI_COL_PRIMARY), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, overlay_cb, LV_EVENT_CLICKED, NULL);

    /* 顶行（波 2a：y=2 → y=8，对齐 UI_PAD_PAGE 节奏；返回键加高触控达标） */
    s_lbl_status = label_new(parent, "点屏幕任意处 = 开始专注", UI_COL_ACCENT);
    lv_obj_set_pos(s_lbl_status, 8, 8);
    lv_obj_set_width(s_lbl_status, 240);
    lv_label_set_long_mode(s_lbl_status, LV_LABEL_LONG_DOT);

    btn_new(parent, 252, 0, 60, 40, "返回", UI_COL_BORDER, back_btn_cb);

    s_lbl_phase = label_new(parent, "", UI_COL_WARN);
    lv_obj_set_pos(s_lbl_phase, 8, 28);
    lv_obj_set_width(s_lbl_phase, 240); /* 限宽避让加高后的返回键（x 方向分离） */
    lv_label_set_long_mode(s_lbl_phase, LV_LABEL_LONG_DOT);

    /* 数码管时钟：4 位数 + 冒号（第 2、3 位之间） */
    for (int d = 0; d < 4; d++) {
        lv_obj_t *cell = lv_obj_create(parent);

        lv_obj_remove_style_all(cell);
        lv_obj_clear_flag(cell, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(cell, CLOCK_X0 + d * (SEG_W + DIGIT_GAP) + (d >= 2 ? COLON_W : 0), CLOCK_Y0);
        lv_obj_set_size(cell, SEG_W, SEG_H);
        seg_rect_new(cell, s_digits[d]);
    }
    for (int i = 0; i < 2; i++) {
        s_colon[i] = lv_obj_create(parent);

        deco_obj(s_colon[i], COLON_W - 2, COLON_W - 2, UI_COL_ACCENT, LV_RADIUS_CIRCLE);
        lv_obj_set_pos(s_colon[i], CLOCK_X0 + 2 * (SEG_W + DIGIT_GAP) + 1,
                       CLOCK_Y0 + (0 == i ? 26 : 46));
        lv_obj_add_flag(s_colon[i], LV_OBJ_FLAG_HIDDEN);
    }
    s_seg_color_phase = (POMO_PHASE_E)-1;

    /* 段进度条（波 2a：随数码管下移） */
    s_bar = lv_bar_create(parent);
    lv_obj_set_pos(s_bar, 16, 140);
    lv_obj_set_size(s_bar, 288, 10);
    lv_bar_set_range(s_bar, 0, 100);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_PRIMARY), LV_PART_INDICATOR);

    /* 按钮行（波 2a：下移 + 高度 38 → 40 触控达标；放弃键改危险红令牌，
     * 确认绿波 2c 收编 UI_COL_OK_DEEP（止铃确认语义）） */
    s_btn_main = btn_new(parent, 16, 160, 92, 40, "开始", UI_COL_PRIMARY, main_btn_cb);
    s_btn_giveup = btn_new(parent, 114, 160, 92, 40, "放弃", UI_COL_DANGER, giveup_btn_cb);
    s_btn_ack = btn_new(parent, 212, 160, 92, 40, "确认", UI_COL_OK_DEEP, ack_btn_cb);
    lv_obj_add_flag(s_btn_giveup, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_btn_ack, LV_OBJ_FLAG_HIDDEN);

    /* 统计行。建议3：固定宽度 + DOT 截断——文字里有动态数字，不固定宽度时
     * "统计未落盘"等长文案可能把柱图区顶乱 */
    s_lbl_today = label_new(parent, "今日 0 轮（放弃 0）· 本周 0 轮", UI_COL_TEXT_MID);
    lv_obj_set_pos(s_lbl_today, 16, 208);
    lv_obj_set_width(s_lbl_today, 288);
    lv_label_set_long_mode(s_lbl_today, LV_LABEL_LONG_DOT);

    /* 7 天柱图：底座 + 按值填充 + 日期标签（波 2a：整体下移 8px） */
    for (int i = 0; i < 7; i++) {
        int x = 52 + i * 32;

        {
            lv_obj_t *col = lv_obj_create(parent);

            deco_obj(col, 24, BARS_MAX_H, UI_COL_CARD, 3);
            lv_obj_set_pos(col, x, 304 - BARS_MAX_H);

            s_bar_fills[i] = lv_obj_create(col);
            deco_obj(s_bar_fills[i], 24, 0, UI_COL_PRIMARY, 3);
            lv_obj_align(s_bar_fills[i], LV_ALIGN_BOTTOM_MID, 0, 0);
            lv_obj_add_flag(s_bar_fills[i], LV_OBJ_FLAG_HIDDEN);
        }

        s_bar_lbls[i] = label_new(parent, "-", UI_COL_TEXT_LO);
        lv_obj_set_pos(s_bar_lbls[i], x, 306);
    }

    s_timer = lv_timer_create(timer_cb, 250, NULL);

    PR_NOTICE("POMO page ready");
}

void ui_pomo_on_show(void)
{
    s_visible = true;
}

void ui_pomo_on_hide(void)
{
    s_visible = false;
    /* 会话照跑：专注盒的核心价值就是"人离开屏幕，表还在走" */
}

/**
 * @brief G8 销毁回调：删定时器 + 清全部 static 指针（规矩见 ui_app.h 注释）
 *
 * 定时器回调触碰本页全部控件，必须在控件销毁前摘除（同 ui_dl_destroy）。
 * 幂等；RESIDENT 阶段不会被调，转 ON_DEMAND 时把注册表 destroy 指到这里。
 * 注意：销毁只拆 UI，pomo 工作线程与会话照跑（pomo.c 生命周期独立于页面）。
 */
void ui_pomo_destroy(void)
{
    if (NULL != s_timer) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    s_page = NULL;
    s_dlg_giveup = NULL; /* 弹窗挂 s_page，随对象树连带回收，只清指针 */
    memset(s_digits, 0, sizeof(s_digits));
    s_colon[0] = NULL;
    s_colon[1] = NULL;
    s_lbl_status = NULL;
    s_lbl_phase = NULL;
    s_bar = NULL;
    s_btn_main = NULL;
    s_btn_giveup = NULL;
    s_btn_ack = NULL;
    s_overlay = NULL;
    s_lbl_today = NULL;
    for (int i = 0; i < 7; i++) {
        s_bar_fills[i] = NULL;
        s_bar_lbls[i] = NULL;
    }
    s_visible = false;
    s_seg_color_phase = (POMO_PHASE_E)-1;
    PR_NOTICE("POMO page destroyed");
}

/* 自测/浸泡探测用：页面是否可见 */
bool ui_pomo_visible(void)
{
    return s_visible;
}
