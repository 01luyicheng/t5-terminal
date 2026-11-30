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
 * M3.2 设计系统迁移（docs/design_system_v2.md §4.1 仪表型模板）：
 * - 骨架：ui_ds_page_shell(BACK_LAUNCHER)——页头标题/返回键组件拥有；
 *   仪表主体（7 段管/段进度条/柱图）保留手写，色值全为 ui_theme 令牌；
 * - 按钮：ui_ds_btn_at 3 键（主钮三态 开始=PRIMARY/暂停=WARN/继续=SECONDARY、
 *   放弃=DANGER、确认=SUCCESS），三态经 ui_ds_btn_set_text + set_style；
 * - 放弃二次确认弹窗迁 ui_ds_modal（danger 型，遮罩/面板/按钮几何组件内定）；
 * - 顶行状态/副行/统计行迁 ui_ds_status_line（语义色 st 枚举驱动，
 *   §4.1 状态语义色：专注=ACCENT、休息=OK、暂停/响铃=WARN）。
 *
 * 保留的既有成果（一条不丢）：
 * - RING 全局事件波 1 已接（pomo.c ui_notify_post，数据层）；
 * - 整页 overlay 态机：空闲=点哪都开始 / RING=点哪都确认（250ms 一闪）；
 *   迁移后 overlay 挂 shell body 垫底，页头返回键不受影响；
 * - RING 态按钮显隐态机（主/放弃先藏，避免"可点但无效"）；
 * - 放弃弹窗期间会话跑完进 RING 的守卫（只有 RUN 态才执行放弃）；
 * - 息屏豁免注册（pomo_hold_screen 运行期常亮）、destroy 幂等。
 */

#include "ui_pomo.h"
#include "ui_font.h"
#include "ui_app.h"
#include "ui_power.h" /* 息屏豁免注册表：pomo_hold_screen 运行期常亮 */
#include "ui_theme.h" /* 设计令牌 */
#include "ui_ds.h"    /* M3.2：设计系统组件库 */

#include "pomo.h"

#include "tal_api.h"

#include <stdio.h>
#include <string.h>

/* 数码管几何：单体 40x80，笔画厚 12，四位数 + 1 个冒号（body 内坐标） */
#define SEG_W      40
#define SEG_H      80
#define DIGIT_GAP  6
#define COLON_W    12
#define CLOCK_X0   62
#define CLOCK_Y0   44  /* M3.2：shell body（y44 起）内重排，原页 y52 整链平移 */
#define BAR_Y      132 /* 段进度条 */
#define BTN_Y      152 /* 按钮行 */
#define TODAY_Y    200 /* 统计行 */
#define BARS_BASE_Y 288 /* 柱图底座底边（底座顶 = 本值 - BARS_MAX_H） */
#define BARS_LBL_Y  290 /* 柱图日期标签 */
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

/* ---------- 页对象（shell 拥有根，destroy 删页根即可） ---------- */

static ui_ds_page_t *s_pg = NULL;
static lv_obj_t *s_digits[4][7] = {{0}};
static lv_obj_t *s_colon[2] = {0};
static lv_obj_t *s_lbl_status = NULL; /* 顶行（语义色随 phase） */
static lv_obj_t *s_lbl_phase = NULL;  /* 副行（响铃中/暂停，WARN） */
static lv_obj_t *s_bar = NULL;
static lv_obj_t *s_btn_main = NULL;  /* 开始/暂停/继续 复用（三态钮） */
static lv_obj_t *s_btn_giveup = NULL;
static lv_obj_t *s_btn_ack = NULL;
static lv_obj_t *s_overlay = NULL;   /* body 整页点击层：空闲=开始 / RING=确认 */
static lv_obj_t *s_lbl_today = NULL;
static lv_obj_t *s_bar_fills[7] = {0};
static lv_obj_t *s_bar_lbls[7] = {0};
static bool s_visible = false;
static bool s_blink = false;
static uint32_t s_tick = 0;
static lv_timer_t *s_timer = NULL;   /* G8：刷新定时器句柄，destroy 时删除 */
static POMO_PHASE_E s_seg_color_phase = (POMO_PHASE_E)-1;
static POMO_ST_E s_prev_st = POMO_ST_IDLE; /* RING 进入沿检测（overlay 双闪用） */
static bool s_ring_flash = false; /* RING 双闪动画进行中：blink 分支不写 opa */

/* ---------- overlay 完成双闪（惊艳包 B：原 RING 只 opa 10% 一闪太弱） ---------- */

static void overlay_flash_opa_cb(void *var, int32_t v)
{
    lv_obj_set_style_bg_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

static void overlay_flash_ready_cb(lv_anim_t *a)
{
    (void)a;
    s_ring_flash = false;
}

/** RING 进入沿调用：overlay（PRIMARY 底）opa 0→60%→0 往返 2 次，共 600ms。
 * 结束后交还 RING 态既有的 250ms 10% 慢闪（refresh 的 blink 分支） */
static void overlay_ring_flash(void)
{
    lv_anim_t a;

    if (NULL == s_overlay) {
        return;
    }
    s_ring_flash = true;
    lv_anim_del(s_overlay, overlay_flash_opa_cb);
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_overlay);
    lv_anim_set_exec_cb(&a, overlay_flash_opa_cb);
    lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_60);
    lv_anim_set_time(&a, 150);
    lv_anim_set_playback_time(&a, 150);
    lv_anim_set_repeat_count(&a, 2); /* 去回 2 轮 = 闪 2 次 */
    lv_anim_set_ready_cb(&a, overlay_flash_ready_cb);
    lv_anim_start(&a);
}

/* 语义行动态文案缓冲（ui_ds_status_line_set 是引用语义，弹刷新窗口期须持久） */
static char s_st_buf[64];    /* 顶行状态 */
static char s_today_buf[96]; /* 统计行 */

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

/* ---------- 数码管（仪表主体，手写保留；色值全为 ui_theme 令牌） ---------- */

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
    seg_set_digit(s_digits[3], s % 60);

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

/* 语义色映射（§4.1：运行/专注=ACCENT、休息/完成=OK），段色与状态行共用 */
static uint32_t phase_seg_color(POMO_PHASE_E phase)
{
    /* 长休与休息原 0x34d399 与休息绿难分：长休=ACCENT + "长休"文字双通道 */
    return (POMO_PHASE_BREAK == phase) ? UI_COL_OK : UI_COL_ACCENT;
}

static void refresh(const POMO_STATUS_T *st)
{
    const char *phase_txt = "专注";

    switch (st->phase) {
    case POMO_PHASE_BREAK:
        phase_txt = "休息";
        break;
    case POMO_PHASE_LBREAK:
        phase_txt = "长休";
        break;
    default:
        break;
    }
    if (s_seg_color_phase != st->phase) {
        s_seg_color_phase = st->phase;
        seg_set_color(phase_seg_color(st->phase)); /* 只在段切换时改色，避免每拍全量刷样式 */
    }

    /* 状态行（§4.1 状态语义色：运行随 phase=ACCENT/OK、暂停=WARN、响铃=ERR） */
    if (POMO_ST_IDLE == st->st) {
        ui_ds_status_line_set(s_lbl_status, "点屏幕任意处 = 开始专注", UI_DS_ST_ACCENT);
    } else if (POMO_ST_RING == st->st) {
        snprintf(s_st_buf, sizeof(s_st_buf), "%s完成！点屏幕确认", phase_txt);
        ui_ds_status_line_set(s_lbl_status, s_st_buf, UI_DS_ST_ERR);
    } else if (st->paused) {
        snprintf(s_st_buf, sizeof(s_st_buf), "已暂停 · 第 %u 轮", (unsigned)(st->round + 1));
        ui_ds_status_line_set(s_lbl_status, s_st_buf, UI_DS_ST_WARN);
    } else {
        snprintf(s_st_buf, sizeof(s_st_buf), "%s中 · 第 %u / %u 轮", phase_txt,
                 (unsigned)(st->round + 1), (unsigned)POMO_ROUNDS);
        ui_ds_status_line_set(s_lbl_status, s_st_buf,
                              (POMO_PHASE_BREAK == st->phase) ? UI_DS_ST_OK : UI_DS_ST_ACCENT);
    }

    /* 副行（暂停/响铃=WARN） */
    if (POMO_ST_RING == st->st) {
        ui_ds_status_line_set(s_lbl_phase, "响铃中（3 声一组，响到确认为止）", UI_DS_ST_WARN);
    } else if (st->paused) {
        ui_ds_status_line_set(s_lbl_phase, "暂停", UI_DS_ST_WARN);
    } else {
        ui_ds_status_line_set(s_lbl_phase, "", UI_DS_ST_WARN);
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

    /* 按钮态机：RING 态只留 确认 + 返回（主/放弃按钮先藏，避免"可点但无效"）。
     * 主钮三态：开始=PRIMARY / 暂停=WARN（暂停/忙碌警示）/ 继续=SECONDARY */
    if (POMO_ST_IDLE == st->st) {
        ui_ds_btn_set_text(s_btn_main, "开始");
        ui_ds_btn_set_style(s_btn_main, UI_DS_BTN_PRIMARY);
        lv_obj_add_flag(s_btn_giveup, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_ack, LV_OBJ_FLAG_HIDDEN);
    } else if (POMO_ST_RING == st->st) {
        lv_obj_add_flag(s_btn_main, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_giveup, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_btn_ack, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(s_btn_main, LV_OBJ_FLAG_HIDDEN);
        ui_ds_btn_set_text(s_btn_main, st->paused ? "继续" : "暂停");
        ui_ds_btn_set_style(s_btn_main,
                            st->paused ? UI_DS_BTN_SECONDARY : UI_DS_BTN_WARN);
        lv_obj_remove_flag(s_btn_giveup, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_ack, LV_OBJ_FLAG_HIDDEN);
    }

    /* 整页 overlay：空闲与 RING 常驻（空闲=点哪都能开始，RING=点哪都算确认）；
     * RING 进入沿先双闪 2 次完成提示（惊艳包 B），期间 blink 分支不写 opa；
     * 双闪结束后 RING 持续期恢复 250ms 10% 慢闪提示"有铃在响" */
    if (POMO_ST_IDLE == st->st || POMO_ST_RING == st->st) {
        lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
        if (!s_ring_flash) {
            lv_obj_set_style_bg_opa(s_overlay,
                                    (POMO_ST_RING == st->st && s_blink) ? LV_OPA_10 : LV_OPA_TRANSP,
                                    0);
        }
    } else {
        /* 离开 RING（进入 RUN）：双闪未完（极快确认）则终止并复位 opa */
        if (s_ring_flash) {
            s_ring_flash = false;
            lv_anim_del(s_overlay, overlay_flash_opa_cb);
        }
        lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    }

    /* 统计行 + 柱图每 2 秒刷一次（秒级足够） */
    if (0 == (s_tick & 0x07)) {
        if (st->stats_dirty) {
            /* 建议7：拔卡等导致统计写盘失败，明示"未落盘"，否则丢数据无感 */
            snprintf(s_today_buf, sizeof(s_today_buf),
                     "今日 %u 轮（放弃 %u）· 本周 %u 轮 · 统计未落盘（TF 卡？）",
                     (unsigned)st->today_ok, (unsigned)st->today_fail,
                     (unsigned)st->week_ok);
            ui_ds_status_line_set(s_lbl_today, s_today_buf, UI_DS_ST_WARN);
        } else {
            snprintf(s_today_buf, sizeof(s_today_buf),
                     "今日 %u 轮（放弃 %u）· 本周 %u 轮",
                     (unsigned)st->today_ok, (unsigned)st->today_fail,
                     (unsigned)st->week_ok);
            ui_ds_status_line_set(s_lbl_today, s_today_buf, UI_DS_ST_INFO);
        }
        refresh_bars(st);
    }
}

static void timer_cb(lv_timer_t *t)
{
    POMO_STATUS_T st;
    (void)t;

    if (NULL == s_pg) {
        return;
    }
    s_tick++;
    s_blink = (0 != (s_tick & 0x01));

    if (pomo_status(&st)) {
        /* RING 进入沿（IDLE/RUN→RING 翻转）触发 overlay 双闪（惊艳包 B） */
        if (POMO_ST_RING == st.st && POMO_ST_RING != s_prev_st) {
            overlay_ring_flash();
        }
        s_prev_st = st.st;
        refresh(&st);
    }
}

/* ---------- 事件（组件回调签名 void(*)(void*)） ---------- */

static void main_btn_cb(void *user_data)
{
    POMO_STATUS_T st;
    (void)user_data;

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

/* ---------- 放弃二次确认（danger 型 modal，M3.2 迁移） ---------- */

static void giveup_ok_cb(void *ud)
{
    POMO_STATUS_T st;
    (void)ud;

    /* 弹窗已由组件先关（on_ok 先关弹窗再执行业务）。弹窗期间会话可能自己
     * 跑完进 RING（giveup 按钮已被 refresh 藏起）：只有运行态（含暂停，
     * paused 是 RUN 下的标志）才执行放弃，RING 态不执行（确认响铃走整页
     * 点击，铃优先，行为可预期） */
    if (pomo_status(&st) && POMO_ST_RUN == st.st) {
        pomo_giveup(); /* UI 已确认，数据层直接执行（厨房同款） */
    }
}

/* "放弃"不再一键执行：先弹确认（误触即作废整轮，代价高）。弹窗挂 pg 根
 * （M1 规矩，组件内定）；遮罩 CLICKABLE 吃掉下层点击，运行中本页 overlay
 * 隐藏、遮罩外点击不误触；弹窗打开时按返回=先关弹窗（shell 统一语义） */
static void giveup_btn_cb(void *user_data)
{
    static const ui_ds_modal_cfg_t k_dlg = {
        .title = "确认放弃本次专注？",
        .msg = "当前进度将作废",
        .ok_text = "放弃",
        .danger = true, /* 危险动作红色识别（§6.2-B3） */
        .on_ok = giveup_ok_cb,
        .on_cancel = NULL, /* 点遮罩/取消=只关弹窗 */
        .ud = NULL,
    };

    (void)user_data;
    ui_ds_modal_open(s_pg, &k_dlg); /* 组件防重入：先关旧弹窗 */
}

static void ack_btn_cb(void *user_data)
{
    (void)user_data;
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

/* ---------- 页面构建 ---------- */

void ui_pomo_create(lv_obj_t *parent)
{
    ui_ds_page_cfg_t pcfg = {0};
    lv_obj_t *body = NULL;

    (void)pomo_init(); /* 幂等：线程/铃声/统计在这里拉起 */

    /* 息屏豁免（v0.10 集成接入）：专注/休息/响铃期间保持常亮。
     * 注册表只在 LVGL 线程或持 disp lock 上下文动（tick 遍历同锁互斥），
     * ui_pomo_create 恒处于这两种上下文（开机建页/启动器点击/P8 自测）。
     * 常驻注册不随 destroy 注销：会话照跑期间豁免必须继续生效，
     * IDLE 态 pomo_hold_screen() 恒 false，不注册时也无副作用。 */
    if (0 != ui_power_exempt_register(pomo_hold_screen)) {
        PR_DEBUG("pomo power exempt already registered (or table full)");
    }

    /* 页骨架：标题/右上返回（BACK_LAUNCHER，"返回不停止会话"——专注盒的
     * 核心价值就是"人走了表还在走"，on_hide 由注册表链自然执行） */
    pcfg.title = "番茄钟";
    pcfg.back = UI_DS_BACK_LAUNCHER;
    s_pg = ui_ds_page_shell(parent, &pcfg);
    body = ui_ds_page_body(s_pg);

    /* 整页点击层最先建（body 内垫底）：控件后建自然压在其上，点击优先级
     * 正确；空白区域点击落到它身上，实现"点哪都行"。页头返回键在 header
     * 层不受 overlay 影响（shell 统一返回语义） */
    s_overlay = lv_obj_create(body);
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_size(s_overlay, 320, 332);
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(UI_COL_PRIMARY), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, overlay_cb, LV_EVENT_CLICKED, NULL);

    /* 状态行/副行（语义色 st 枚举，DOT 截断） */
    s_lbl_status = ui_ds_status_line(body, 8, 2, 304, "点屏幕任意处 = 开始专注",
                                     UI_DS_ST_ACCENT);
    s_lbl_phase = ui_ds_status_line(body, 8, 22, 304, "", UI_DS_ST_WARN);

    /* 数码管时钟：4 位数 + 冒号（第 2、3 位之间）——仪表主体手写保留 */
    for (int d = 0; d < 4; d++) {
        lv_obj_t *cell = lv_obj_create(body);

        lv_obj_remove_style_all(cell);
        lv_obj_clear_flag(cell, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(cell, CLOCK_X0 + d * (SEG_W + DIGIT_GAP) + (d >= 2 ? COLON_W : 0),
                       CLOCK_Y0);
        lv_obj_set_size(cell, SEG_W, SEG_H);
        seg_rect_new(cell, s_digits[d]);
    }
    for (int i = 0; i < 2; i++) {
        s_colon[i] = lv_obj_create(body);

        deco_obj(s_colon[i], COLON_W - 2, COLON_W - 2, UI_COL_ACCENT, LV_RADIUS_CIRCLE);
        lv_obj_set_pos(s_colon[i], CLOCK_X0 + 2 * (SEG_W + DIGIT_GAP) + 1,
                       CLOCK_Y0 + (0 == i ? 26 : 46));
        lv_obj_add_flag(s_colon[i], LV_OBJ_FLAG_HIDDEN);
    }
    s_seg_color_phase = (POMO_PHASE_E)-1;

    /* 段进度条 */
    s_bar = lv_bar_create(body);
    lv_obj_set_pos(s_bar, 16, BAR_Y);
    lv_obj_set_size(s_bar, 288, 10);
    lv_bar_set_range(s_bar, 0, 100);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_CARD), 0);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(UI_COL_PRIMARY), LV_PART_INDICATOR);

    /* 按钮行 3 键（组件化）：主钮三态（开始/暂停/继续）经 set_text+set_style、
     * 放弃 DANGER、确认 SUCCESS（止铃确认语义） */
    s_btn_main = ui_ds_btn_at(body, 16, BTN_Y, 92, "开始", UI_DS_BTN_PRIMARY, main_btn_cb);
    s_btn_giveup = ui_ds_btn_at(body, 114, BTN_Y, 92, "放弃", UI_DS_BTN_DANGER,
                                giveup_btn_cb);
    s_btn_ack = ui_ds_btn_at(body, 212, BTN_Y, 92, "确认", UI_DS_BTN_SUCCESS, ack_btn_cb);
    lv_obj_add_flag(s_btn_giveup, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_btn_ack, LV_OBJ_FLAG_HIDDEN);

    /* 统计行。建议3：固定宽度 + DOT 截断——文字里有动态数字，不固定宽度时
     * "统计未落盘"等长文案可能把柱图区顶乱 */
    s_lbl_today = ui_ds_status_line(body, 16, TODAY_Y, 288, "今日 0 轮（放弃 0）· 本周 0 轮",
                                    UI_DS_ST_INFO);

    /* 7 天柱图：底座 + 按值填充 + 日期标签（仪表主体手写保留） */
    for (int i = 0; i < 7; i++) {
        int x = 52 + i * 32;

        {
            lv_obj_t *col = lv_obj_create(body);

            deco_obj(col, 24, BARS_MAX_H, UI_COL_CARD, 3);
            lv_obj_set_pos(col, x, BARS_BASE_Y - BARS_MAX_H);

            s_bar_fills[i] = lv_obj_create(col);
            deco_obj(s_bar_fills[i], 24, 0, UI_COL_PRIMARY, 3);
            lv_obj_align(s_bar_fills[i], LV_ALIGN_BOTTOM_MID, 0, 0);
            lv_obj_add_flag(s_bar_fills[i], LV_OBJ_FLAG_HIDDEN);
        }

        s_bar_lbls[i] = label_new(body, "-", UI_COL_TEXT_LO);
        lv_obj_set_pos(s_bar_lbls[i], x, BARS_LBL_Y);
    }

    s_timer = lv_timer_create(timer_cb, 250, NULL);

    PR_NOTICE("POMO page ready (ui_ds)");
}

void ui_pomo_on_show(void)
{
    s_visible = true;
    /* shell 生命周期：状态行复位（本页状态展示在 body 内自绘行，shell 状态
     * 行未用） */
    ui_ds_page_on_show(s_pg);
}

void ui_pomo_on_hide(void)
{
    /* shell 生命周期：关本页弹窗（放弃确认）。会话照跑：专注盒的核心价值
     * 就是"人离开屏幕，表还在走" */
    ui_ds_page_on_hide(s_pg);
    s_visible = false;
}

/**
 * @brief G8 销毁回调：删定时器 + 删页根 + 清全部 static 指针（规矩见 ui_app.h 注释）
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
    /* 删页根即整页回收：overlay/数码管/柱图/按钮/弹窗全是 shell 根的子孙件 */
    ui_ds_page_delete(s_pg);
    s_pg = NULL;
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
    s_blink = false;
    s_tick = 0;
    s_seg_color_phase = (POMO_PHASE_E)-1;
    s_prev_st = POMO_ST_IDLE;
    s_ring_flash = false;
    PR_NOTICE("POMO page destroyed");
}

/* 自测/浸泡探测用：页面是否可见 */
bool ui_pomo_visible(void)
{
    return s_visible;
}
