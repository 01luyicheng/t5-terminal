/**
 * @file ui_notify.c
 * @brief 全局提示层实现：互斥队列 + 代数号交接 + 状态栏事件区（波 1 基建）
 *
 * 数据层（写侧，任意线程）：
 *   post → 锁内：同类未过期事件覆盖（防抖）否则入 4 槽环形队列（满丢最旧）
 *        → s_seq++（volatile 代数号，weather_client 同式样）
 * UI 层（读侧，仅 LVGL 线程 __ui_1s_cb）：
 *   tick → s_seq 变化才锁内拷贝快照 → 取 born 最新一条显示；RING/ALARM
 *        类亮屏（ui_power_activity，LVGL 线程专属 API，心跳内调用合法）+
 *        弹回（ui_app_launch，ensure_built 同线程）。显示 10s 后 fade_out。
 *
 * 内存：零动态分配（队列/文本缓冲全静态）；事件区 1 容器 + 2 label。
 */

#include "ui_notify.h"
#include "ui_theme.h"
#include "ui_power.h"
#include "ui_app.h"
#include "ui_font.h" /* lv_font_cjk_16（事件区文本字体） */
#include "ui_text.h"
#include "tal_api.h"

#include "lvgl.h"

#include <stdio.h>
#include <string.h>

/* ---------- 内部数据 ---------- */

#define UI_NOTIFY_Q_N 4 /* 环形队列槽数：同类覆盖 + 满丢最旧，够用且零动态分配 */

typedef struct {
    bool used;
    uint8_t type;                /* ui_notify_type_t */
    int app_id;                  /* >=0 弹回目标（ui_app_id_t）；<0 只显示 */
    uint32_t born_ms;            /* 发布时刻（monotonic ms，"最近一条"判据） */
    char text[UI_NOTIFY_TEXT_MAX];
} UI_NOTIFY_EV_T;

static MUTEX_HANDLE s_lock = NULL;        /* 队列互斥（ui_notify_ui_create 建） */
static UI_NOTIFY_EV_T s_q[UI_NOTIFY_Q_N]; /* 事件队列（锁内访问） */
static volatile uint32_t s_seq = 0;       /* 代数号：post +1，tick 对比消费 */
static uint32_t s_seq_seen = 0;           /* tick 上次消费到的代数号 */

/* ---------- 事件区 UI（LVGL 线程专用指针） ---------- */

#define EV_BOX_W   86 /* 图标16 + 缝2 + 文本68 */
#define EV_BOX_H   16 /* 状态栏 28px 内的一行 16px 字 */
#define EV_TEXT_W  68 /* 4 个 16px 汉字；超长 DOT 截断 */

static lv_obj_t *s_ev_box = NULL;  /* 容器（隐藏/显示/淡出作用对象） */
static lv_obj_t *s_ev_icon = NULL; /* LV_SYMBOL_*（montserrat_16 自带符号字形） */
static lv_obj_t *s_ev_text = NULL; /* 短文本（lv_font_cjk_16） */

static bool s_showing = false;  /* 事件区正在显示 */
static uint32_t s_shown_ms = 0; /* 本次显示起始时刻 */

/* ALARM/RING 前台抢占门控：RING/ALARM 触发时若用户正在实时采集页（相机/录像，
 * UI_APP_ID_MEDIA），强转会打断采集并可能丢已录数据——此时只亮屏 + 事件区提示，
 * 不强切前台，把目标 app_id 记在这里；采集页退出后（本函数后续每拍检测到前台已非
 * 采集类）再补一次 launch。非采集类页面维持原强抢行为。恒 -1 = 无待补发 */
static int s_deferred_app = -1;

/* 实时采集类前台判定：媒体页同时承载相机录像与录音采集，强转即中断采集。 */
static bool __is_capture_foreground(void)
{
    return UI_APP_ID_MEDIA == ui_app_current_app();
}
/* 防重入说明：每条事件只在代数号变化的那一拍消费一次（s_seq_seen 记账），
 * 亮屏+弹回不会逐拍重复；post 侧规矩是只在状态翻转沿 post（见头文件） */

/* ---------- 显示映射 ---------- */

static uint32_t __ev_color(uint8_t type)
{
    switch ((ui_notify_type_t)type) {
    case UI_NOTIFY_RING:
    case UI_NOTIFY_ALARM:
        return UI_COL_WARN;      /* 响铃/闹钟：警告色 */
    case UI_NOTIFY_DONE:
        return UI_COL_OK;        /* 完成：成功色 */
    case UI_NOTIFY_ERROR:
        return UI_COL_ERR_TEXT;  /* 错误：错误文本色 */
    case UI_NOTIFY_GW_DONE:
        return UI_COL_OK;        /* 网关完成：成功色 */
    case UI_NOTIFY_GW_ERROR:
        return UI_COL_ERR_TEXT;  /* 网关失败：错误文本色 */
    default:
        return UI_COL_ACCENT;    /* INFO：浅蓝 */
    }
}

static const char *__ev_icon(uint8_t type)
{
    switch ((ui_notify_type_t)type) {
    case UI_NOTIFY_RING:
    case UI_NOTIFY_ALARM:
        return LV_SYMBOL_BELL;   /* 0xF0F3（ui_launcher 已核对同区段） */
    case UI_NOTIFY_DONE:
        return LV_SYMBOL_OK;
    case UI_NOTIFY_ERROR:
        return LV_SYMBOL_WARNING;
    case UI_NOTIFY_GW_DONE:
        return LV_SYMBOL_OK;
    case UI_NOTIFY_GW_ERROR:
        return LV_SYMBOL_WARNING;
    default:
        return LV_SYMBOL_BULLET; /* INFO：小圆点 */
    }
}

/* ---------- 数据层 ---------- */

int ui_notify_post(ui_notify_type_t type, const char *text, int app_id)
{
    UI_NOTIFY_EV_T *slot = NULL;
    UI_NOTIFY_EV_T *oldest = NULL;
    uint32_t now;
    int i;

    if (type < UI_NOTIFY_RING || type > UI_NOTIFY_GW_ERROR || NULL == text || '\0' == text[0]) {
        return -1;
    }
    if (NULL == s_lock) {
        /* 防御：UI 未建（正常接入点都晚于 ui_app_create，不会走到） */
        PR_ERR("ui_notify_post: lock not ready, drop \"%s\"", text);
        return -1;
    }

    now = (uint32_t)tal_system_get_millisecond();

    tal_mutex_lock(s_lock);
    /* 1) 同类未过期事件覆盖（防抖：多路同时到点/重复 post 只留最新文本） */
    for (i = 0; i < UI_NOTIFY_Q_N; i++) {
        if (s_q[i].used && s_q[i].type == (uint8_t)type) {
            slot = &s_q[i];
            break;
        }
    }
    /* 2) 否则找空槽 */
    if (NULL == slot) {
        for (i = 0; i < UI_NOTIFY_Q_N; i++) {
            if (!s_q[i].used) {
                slot = &s_q[i];
                break;
            }
        }
    }
    /* 3) 全满丢最旧 */
    if (NULL == slot) {
        for (i = 0; i < UI_NOTIFY_Q_N; i++) {
            if (NULL == oldest || (int32_t)(s_q[i].born_ms - oldest->born_ms) < 0) {
                oldest = &s_q[i];
            }
        }
        slot = oldest;
    }

    slot->used = true;
    slot->type = (uint8_t)type;
    slot->app_id = app_id;
    slot->born_ms = now;
    snprintf(slot->text, sizeof(slot->text), "%s", text);
    s_seq++; /* 代数号：tick 侧据此消费（volatile 单写多读，同 weather_client） */
    tal_mutex_unlock(s_lock);

    PR_DEBUG("ui_notify_post: type=%d app=%d text=%s", (int)type, app_id, text);

    return 0;
}

/* ---------- UI 层 ---------- */

void ui_notify_ui_create(lv_obj_t *status_bar)
{
    lv_obj_t *icon = NULL;
    lv_obj_t *text = NULL;

    if (NULL == status_bar) {
        return;
    }

    /* 互斥先行：后续任何 post（各页面 create 后的业务线程/LVGL timer）都有锁 */
    if (NULL == s_lock) {
        if (OPRT_OK != tal_mutex_create_init(&s_lock)) {
            PR_ERR("ui_notify: mutex create failed, post disabled");
            return;
        }
    }

    /* 事件区容器：右侧存储徽标（最宽 "NONE"=4*8px=32）左边留
     * 8(边距)+32(徽标)+6(缝)=46px；容器 86px，左缘 320-46-86=188，
     * 与中部时钟右缘 ~180 保持 8px 空隙（无叠字） */
    s_ev_box = lv_obj_create(status_bar);
    lv_obj_remove_style_all(s_ev_box);
    lv_obj_set_size(s_ev_box, EV_BOX_W, EV_BOX_H);
    lv_obj_align(s_ev_box, LV_ALIGN_RIGHT_MID, -46, 0);
    lv_obj_remove_flag(s_ev_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_ev_box, LV_OBJ_FLAG_EVENT_BUBBLE); /* 触摸透传打点（息屏唤醒） */
    lv_obj_clear_flag(s_ev_box, LV_OBJ_FLAG_CLICKABLE);  /* 纯显示区：不拦触摸 */
    lv_obj_add_flag(s_ev_box, LV_OBJ_FLAG_HIDDEN);

    icon = lv_label_create(s_ev_box);
    lv_label_set_text(icon, LV_SYMBOL_BELL);
    lv_obj_set_style_text_font(icon, &lv_font_montserrat_16, 0); /* 符号字形在此字体 */
    lv_obj_set_style_text_color(icon, lv_color_hex(UI_COL_WARN), 0);
    lv_obj_align(icon, LV_ALIGN_LEFT_MID, 0, 0);

    text = lv_label_create(s_ev_box);
    lv_label_set_text(text, "");
    lv_obj_set_style_text_font(text, &lv_font_cjk_16, 0);
    lv_obj_set_style_text_color(text, lv_color_hex(UI_COL_WARN), 0);
    lv_obj_set_width(text, EV_TEXT_W);
    lv_label_set_long_mode(text, LV_LABEL_LONG_DOT); /* 超长文案点号截断 */
    lv_obj_align(text, LV_ALIGN_LEFT_MID, 18, 0);    /* 图标16 + 缝2 */

    s_ev_icon = icon;
    s_ev_text = text;
    s_showing = false;
    PR_NOTICE("ui_notify: event area ready (status bar right)");
}

void ui_notify_tick(void)
{
    uint32_t now = (uint32_t)tal_system_get_millisecond();
    UI_NOTIFY_EV_T snap;
    bool fresh = false;
    int i;

    if (NULL == s_ev_box || NULL == s_lock) {
        return; /* UI 未建（心跳先于 ui_notify_ui_create 的一拍）或锁缺失 */
    }

    /* 消费新事件：代数号变化才拿锁拷贝（常态 no-op，无锁开销） */
    if (s_seq != s_seq_seen) {
        memset(&snap, 0, sizeof(snap));
        tal_mutex_lock(s_lock);
        for (i = 0; i < UI_NOTIFY_Q_N; i++) {
            if (s_q[i].used &&
                (!fresh || (int32_t)(s_q[i].born_ms - snap.born_ms) > 0)) {
                snap = s_q[i]; /* 取 born 最新一条（多事件排队显示最近） */
                fresh = true;
            }
        }
        tal_mutex_unlock(s_lock);
        s_seq_seen = s_seq;

        if (fresh) {
            char fit[UI_NOTIFY_TEXT_MAX + 8];

            ui_text_fit(fit, sizeof(fit), snap.text, &lv_font_cjk_16, EV_TEXT_W);
            lv_label_set_text(s_ev_icon, __ev_icon(snap.type));
            lv_obj_set_style_text_color(s_ev_icon, lv_color_hex(__ev_color(snap.type)), 0);
            lv_label_set_text(s_ev_text, fit);
            lv_obj_set_style_text_color(s_ev_text, lv_color_hex(__ev_color(snap.type)), 0);
            /* 复显（惊艳包 B 微动效）：先删上轮淡出动画（300ms 淡出窗口内新
             * 事件到达时，动画会把 opa 压回 TRANSP 导致复显失败——边界见
             * wave 1 自查），再 200ms 淡入（fade_in 结束停在不透明；删除时机
             * 总在重挂之前，不会残留半透明） */
            lv_anim_del(s_ev_box, NULL);
            lv_obj_clear_flag(s_ev_box, LV_OBJ_FLAG_HIDDEN);
            lv_obj_fade_in(s_ev_box, 200, 0);
            s_showing = true;
            s_shown_ms = now;

            /* 响铃/闹钟类：亮屏 + （非采集页时）弹回对应页。只在本拍执行一次。
             * ui_power_activity 文档要求 LVGL 线程——心跳是 lv_timer 回调，
             * 合法；ui_app_launch 未建页时 ensure_built 也在本线程（与启动器
             * 格子点按同路径）。app_id 越界跳过（防御，post 侧已约束来源）。
             *
             * 抢占门控（v0.12.1 性能批 P2）：若前台正处实时采集类页面（相机/录像，
             * UI_APP_ID_MEDIA），强转会打断采集丢数据——此时只亮屏 + 事件区提示，
             * 把目标 app_id 记入 s_deferred_app，待采集页退出后（下方每拍检测）
             * 再补发一次 launch。非采集类前台维持原强抢行为。
             * ui_power_activity 始终生效（亮屏不门控）。 */
            if ((UI_NOTIFY_RING == (ui_notify_type_t)snap.type ||
                 UI_NOTIFY_ALARM == (ui_notify_type_t)snap.type) &&
                snap.app_id >= 0 && snap.app_id < UI_APP_ID_COUNT) {
                ui_power_activity();
                if (__is_capture_foreground()) {
                    /* 采集页在前：记待补发，本次不强切（事件区提示照常显示） */
                    s_deferred_app = snap.app_id;
                    PR_DEBUG("ui_notify: RING/ALARM deferred (capture fg), app=%d",
                             snap.app_id);
                } else {
                    (void)ui_app_launch(snap.app_id);
                    s_deferred_app = -1; /* 已直接弹回，清掉可能残留的待补发 */
                }
            }
        }
    }

    /* 超时淡出：显示满 10s 渐隐 300ms（fade_out 落 style opa，透明后不可见
     * 不可点——CLICKABLE 已 clear；下条事件复显时重置 opa COVER） */
    if (s_showing && now - s_shown_ms >= UI_NOTIFY_SHOW_MS) {
        s_showing = false;
        lv_obj_fade_out(s_ev_box, 300, 0);
    }

    /* 采集页退出后的补发门控（v0.12.1 性能批 P2）：RING/ALARM 到点时用户正在
     * 采集页，本次只提示不强切（见上）。此后每拍检测：前台已非采集类且仍有待
     * 补发目标，则补一次 launch 并清账。仅在待补发时动作，无 pending 时零开销。
     * 心跳是 LVGL 线程，ui_app_launch 合法 */
    if (s_deferred_app >= 0 && !__is_capture_foreground()) {
        int app = s_deferred_app;

        s_deferred_app = -1;
        (void)ui_app_launch(app);
        PR_DEBUG("ui_notify: deferred RING/ALARM launch fired, app=%d", app);
    }
}
