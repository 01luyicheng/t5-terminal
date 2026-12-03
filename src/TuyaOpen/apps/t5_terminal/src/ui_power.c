/**
 * @file ui_power.c
 * @brief 息屏状态机：AWAKE -> DIM(15%) -> OFF(0%)，触摸/按键立即回 AWAKE
 */
#include "ui_power.h"

#include "audio_app.h"
#include "vnc_client.h"
#include "ui_font.h"

#include "tal_api.h"
#include "tal_kv.h"
#include "lv_port_disp.h"

#include "lvgl.h"
#include "tdl_button_manage.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KV_IDLE_MIN     "idle_min"
#define KV_PWR_EXEMPT   "pwr_exempt"
/* 浸泡镜像把默认改成 1 分钟，方便 8 小时内反复验证变暗/关屏；交付镜像仍是 5 分钟 */
#if defined(T5_SOAK_ENABLE) && T5_SOAK_ENABLE
#define DEFAULT_IDLE_MIN 1
#else
#define DEFAULT_IDLE_MIN 5
#endif

#define LOG_EVERY_TICKS 600 /* 每 10 分钟一条状态日志 */

/* 触摸唤醒轮询周期：OFF/DIM 态 30ms 一查（AWAKE 态只重置 idle 计时，开销为
 * 几次链表遍历）。旧实现挂在 1s 心跳里，点在按钮上的按下最多迟 1s 才唤醒
 * ——CLICKED 早已随手指抬起派发，"点亮又误触"无从拦截（wave3b 真机 §2） */
#define PWR_WAKE_POLL_MS 30

static uint32_t s_idle_min = DEFAULT_IDLE_MIN;
static uint32_t s_page_override_s = 0; /* 页面级息屏覆盖（秒），0=不覆盖（M2 时钟页接入） */
static bool s_exempt = true;

static UI_POWER_STATE_E s_state = UI_POWER_AWAKE;
static uint8_t s_bright = UI_POWER_BRIGHT_FULL;
static uint32_t s_idle_s = 0;
static uint32_t s_log_s = 0;

static volatile bool s_key_wake = false;
static uint32_t s_key_ms = 0;
static uint32_t s_wake_latency_ms = 0;
static TDL_BUTTON_HANDLE s_btn = NULL;
static lv_display_t *s_disp = NULL;
static bool s_inited = false;

/* ---------- KV ---------- */

static void __kv_get_u32(const char *key, uint32_t *out)
{
    uint8_t *val = NULL;
    size_t len = 0;

    if (0 != tal_kv_get(key, &val, &len) || NULL == val || 0 == len) {
        if (NULL != val) {
            tal_kv_free(val);
        }
        return;
    }
    *out = (uint32_t)strtoul((const char *)val, NULL, 10);
    tal_kv_free(val);
}

static void __load_cfg(void)
{
    uint32_t v = DEFAULT_IDLE_MIN;

    __kv_get_u32(KV_IDLE_MIN, &v);
    if (!(0 == v || 1 == v || 3 == v || 5 == v || 10 == v || 30 == v)) {
        v = DEFAULT_IDLE_MIN;
    }
    s_idle_min = v;

    v = 1;
    __kv_get_u32(KV_PWR_EXEMPT, &v);
    s_exempt = (0 != v);

    PR_NOTICE("PWR cfg: idle=%u min exempt=%d", (unsigned)s_idle_min, s_exempt ? 1 : 0);
}

static void __save_u32(const char *key, uint32_t v)
{
    char buf[12];

    snprintf(buf, sizeof(buf), "%u", (unsigned)v);
    if (0 != tal_kv_set(key, (const uint8_t *)buf, strlen(buf))) {
        PR_ERR("PWR kv save failed: %s", key);
    }
}

/* ---------- 背光 ---------- */

static void __apply_brightness(uint8_t v)
{
    if (NULL == s_disp || v == s_bright) {
        return;
    }
    disp_set_backlight(s_disp, v);
    s_bright = v;
}

/* ---------- 背光渐变（v0.12.1 惊艳包 B）----------
 * 三件套：AWAKE->DIM 沿渐暗 1200ms / DIM->OFF 沿渐暗 1200ms / 唤醒渐亮 250ms
 * （lv_anim ease_inout，纯 PWM 写，零渲染成本）。动画只在 LVGL 线程启动与
 * 推进；与睡眠盒渐亮闹钟（sleepbox 工作线程 1Hz 直调 set_bright_ext）的交互
 * 约定：ext 直调路径置 s_bl_anim_kill 标志并立即写 PWM——动画 exec_cb 在下一
 * 帧（30fps ≤33ms）见到标志自删让位，不会把 RAMP 刚写下的步进值又改回去；
 * 若 ext 直调时无动画在跑，残留标志由 __apply_brightness_anim 入口处消费
 * （下一条渐变正常启动，不被误杀）。RAMP 期本身被 hold 豁免冻结状态机，
 * tick 不启动新渐变；触摸唤醒的 250ms 渐亮会被下一次 RAMP 直调（棘轮取 max，
 * sleepbox 侧读 ui_power_brightness 即动画每帧更新的 s_bright）平滑接管，
 * 两路亮度只会向上收敛、无回落闪烁。 */
static volatile bool s_bl_anim_kill = false; /* ext 直调请求动画让位（跨线程置位，LVGL 线程消费） */
static uint8_t s_bl_anim_to = 0xFF;          /* 进行中渐变的目标亮度（0xFF=无）：同目标重入不重启 */

static void __bl_anim_ready_cb(lv_anim_t *a)
{
    (void)a;
    s_bl_anim_to = 0xFF; /* 自然完成：清目标（被 lv_anim_del 删除时不触发，由重启方自行覆盖） */
}

static void __bl_anim_exec(void *var, int32_t v)
{
    if (s_bl_anim_kill) {
        s_bl_anim_kill = false; /* ext 直调已接管亮度：动画自删 */
        s_bl_anim_to = 0xFF;
        lv_anim_del(var, __bl_anim_exec);
        return;
    }
    if (v == s_bright) {
        return;
    }
    disp_set_backlight((lv_display_t *)var, (uint8_t)v);
    s_bright = (uint8_t)v;
}

/** 渐变到 v（仅 LVGL 线程）：从当前亮度出发 ease_inout；同目标渐变进行中就
 * 不重启（__wake 在按压持续期每 30ms 一调——不挡会每拍重启、亮度永远差最后
 * 一帧到不了 100%），换目标则旧渐变先删 */
static void __apply_brightness_anim(uint8_t v, uint32_t ms)
{
    lv_anim_t a;

    if (s_bl_anim_kill) {
        s_bl_anim_kill = false; /* ext 直调后无动画在跑的残留标志：消费掉 */
        s_bl_anim_to = 0xFF;
    }
    if (NULL == s_disp || v == s_bright) {
        return; /* 目标即当前：不动画（按压持续期的常态短路） */
    }
    if (v == s_bl_anim_to) {
        return; /* 同目标渐变进行中：不重启（按压 30ms 重入） */
    }
    s_bl_anim_to = v;
    lv_anim_del(s_disp, __bl_anim_exec); /* 换目标：旧渐变让位新渐变 */
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_disp);
    lv_anim_set_exec_cb(&a, __bl_anim_exec);
    lv_anim_set_values(&a, (int32_t)s_bright, (int32_t)v);
    lv_anim_set_time(&a, ms);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_set_ready_cb(&a, __bl_anim_ready_cb);
    lv_anim_start(&a);
}

static void __wake_poll_cb(lv_timer_t *t); /* 30ms 唤醒轮询，init 里注册（实现见 tick 段前） */

static void __wake(const char *src, bool src_is_key)
{
    uint32_t now = (uint32_t)tal_system_get_millisecond();
    uint32_t base = src_is_key ? s_key_ms : now;

    if (UI_POWER_AWAKE != s_state) {
        s_wake_latency_ms = now - base;
        PR_NOTICE("PWR wake src=%s latency=%ums (from %s)", src, (unsigned)s_wake_latency_ms,
                  (UI_POWER_DIM == s_state) ? "DIM" : "OFF");
        /* OFF->点亮沿：息屏只是亮度 0，LVGL 照常派发——同一次手势的 PRESSED
         * 已落在某个对象上，抬起时的 CLICKED 照常执行，"点亮又误触"（wave3b
         * 真机修复 §2）。在 CLICKED 派发之前 reset 全部输入设备：act_obj 被清
         * 后抬起不再发 RELEASED/SHORT_CLICKED/CLICKED；对象按压视觉态由 LVGL
         * 对 LV_EVENT_INDEV_RESET 的默认处理还原（lv_obj.c：移除 PRESSED 态）。
         * DIM->AWAKE 不 reset（15% 亮度可见，用户点的是真按钮，吞了=点了没反
         * 应）；物理键唤醒不 reset（键无误触问题，唤醒后紧接的触摸应生效）。
         * scr_pressed_cb 路径本调用发生在 PRESSED 事件回调内，reset_query 会让
         * LVGL 中止本轮 indev 处理，是其设计支持的用法 */
        if (UI_POWER_OFF == s_state && !src_is_key) {
            lv_indev_reset(NULL, NULL);
        }
    }
    s_state = UI_POWER_AWAKE;
    s_idle_s = 0;
    /* 唤醒渐亮 250ms（惊艳包 B，0->100 也走同一渐变）：OFF 沿误触吞除等
     * 唤醒语义不受影响（只动亮度，不碰 indev） */
    __apply_brightness_anim(UI_POWER_BRIGHT_FULL, 250);
}

/* ---------- 外部控制（v0.12 wave3b INTEGRATION §3：睡眠盒集成） ----------
 * request_off/set_bright_ext 设计上允许从睡眠盒工作线程调用（1Hz 沿触发 +
 * 失效退出沿）；与 ui_power 1s tick（LVGL 线程）并发写 s_state/PWM 的窗口是
 * 毫秒级对 1s 周期，最坏一次状态跳变交错、下一拍收敛，无锁成立
 * （wave3b SELF_REVIEW §6）。state_bright 只读缓存。 */

void ui_power_request_off(void)
{
    if (!s_inited) {
        return;
    }
    s_state = UI_POWER_OFF;
    s_idle_s = 0;
    s_bl_anim_kill = true; /* 睡前息屏直调：可能在跑的渐暗/渐亮动画让位 */
    __apply_brightness(0);
    PR_NOTICE("PWR request off (extern)");
}

void ui_power_set_bright_ext(uint8_t v)
{
    if (!s_inited) {
        return;
    }
    /* 睡眠盒 RAMP 1Hz 步进 / 设置页亮度滑条直调：置让位标志后立即生效，
     * 在跑的渐变动画下一帧自删（交互约定见 s_bl_anim_kill 注释） */
    s_bl_anim_kill = true;
    __apply_brightness(v);
}

uint8_t ui_power_state_bright(void)
{
    return (UI_POWER_AWAKE == s_state) ? UI_POWER_BRIGHT_FULL
         : (UI_POWER_DIM == s_state)   ? UI_POWER_BRIGHT_DIM
                                       : 0;
}

/* ---------- 抑制判断 ---------- */

/* v0.10（wip_wave2b §3 权威版）：动态豁免注册表。
 * 注册/注销/遍历全在 LVGL 线程（或持 disp lock 的互斥上下文），单线程访问
 * 无锁。现网注册者：pomo_hold_screen（番茄钟非 IDLE 常亮），容量 4 留余量。 */
#define PWR_EXEMPT_FN_MAX 4

static ui_power_exempt_fn_t s_exempt_fns[PWR_EXEMPT_FN_MAX];
static int s_exempt_n = 0;

int ui_power_exempt_register(ui_power_exempt_fn_t fn)
{
    if (NULL == fn || s_exempt_n >= PWR_EXEMPT_FN_MAX) {
        return -1;
    }
    for (int i = 0; i < s_exempt_n; i++) {
        if (s_exempt_fns[i] == fn) {
            return -1; /* 已注册 */
        }
    }
    s_exempt_fns[s_exempt_n++] = fn;
    return 0;
}

int ui_power_exempt_unregister(ui_power_exempt_fn_t fn)
{
    for (int i = 0; i < s_exempt_n; i++) {
        if (s_exempt_fns[i] == fn) {
            for (int k = i; k < s_exempt_n - 1; k++) {
                s_exempt_fns[k] = s_exempt_fns[k + 1];
            }
            s_exempt_n--;
            return 0;
        }
    }
    return -1;
}

/* v0.12（wave3b INTEGRATION §3.1）：hold 型豁免表——fn 为 true 期间 tick 只清
 * 空闲计时并跳过 DIM/OFF 推进，不 __wake、不写亮度（亮度控制权在注册者，如
 * 睡眠盒渐亮闹钟的 1Hz 步进）。注册/注销/遍历同 active 表：仅 LVGL 线程（或
 * 持 disp lock 的互斥上下文）访问，无锁。容量复用 PWR_EXEMPT_FN_MAX=4（active
 * 与 hold 各一张表；现网注册者最多 3 个：录音/VNC/白噪音 hold，留 1 个余量）。
 * 惯用式样仍是"常驻注册 + 回调分态"（sleepbox_power_hold 仅 RAMP 态 true）。 */
static ui_power_exempt_fn_t s_hold_fns[PWR_EXEMPT_FN_MAX];
static int s_hold_n = 0;

int ui_power_exempt_register_hold(ui_power_exempt_fn_t fn)
{
    if (NULL == fn || s_hold_n >= PWR_EXEMPT_FN_MAX) {
        return -1;
    }
    for (int i = 0; i < s_hold_n; i++) {
        if (s_hold_fns[i] == fn) {
            return -1; /* 已注册 */
        }
    }
    s_hold_fns[s_hold_n++] = fn;
    return 0;
}

int ui_power_exempt_unregister_hold(ui_power_exempt_fn_t fn)
{
    for (int i = 0; i < s_hold_n; i++) {
        if (s_hold_fns[i] == fn) {
            for (int k = i; k < s_hold_n - 1; k++) {
                s_hold_fns[k] = s_hold_fns[k + 1];
            }
            s_hold_n--;
            return 0;
        }
    }
    return -1;
}

static bool __exempt_hold(void)
{
    for (int i = 0; i < s_hold_n; i++) {
        if (NULL != s_hold_fns[i] && s_hold_fns[i]()) {
            return true;
        }
    }
    return false;
}

static bool __exempt_active(void)
{
    if (!s_exempt) {
        return false;
    }
    if (AUDIO_APP_RECORDING == audio_app_state()) {
        return true;
    }
    switch (vnc_client_state()) {
    case VNC_ST_CONNECTING:
    case VNC_ST_HANDSHAKE:
    case VNC_ST_READY:
    case VNC_ST_RETRYING:
        return true;
    default:
        break; /* 原为 return false：改 break，注册表循环才可达（wave2b §3） */
    }

    for (int i = 0; i < s_exempt_n; i++) {
        if (NULL != s_exempt_fns[i] && s_exempt_fns[i]()) {
            return true;
        }
    }
    /* wave3b §3.1：末尾并入 hold 判定（active 表循环之后）——s_exempt 总开关
     * 在函数头部已统一把关，hold 同受其约束。hold 命中时 __exempt_active()
     * 返回 true，tick 分支再单独识别 hold（先于 __wake return，见下） */
    return __exempt_hold();
}

/* ---------- 物理键 ---------- */

static void __btn_cb(char *name, TDL_BUTTON_TOUCH_EVENT_E event, void *arg)
{
    (void)name;
    (void)arg;

    if (TDL_BUTTON_PRESS_SINGLE_CLICK == event || TDL_BUTTON_PRESS_DOWN == event) {
        s_key_ms = (uint32_t)tal_system_get_millisecond();
        s_key_wake = true;
    }
}

static void __button_init(void)
{
#ifdef BUTTON_NAME
    TDL_BUTTON_CFG_T cfg = {.long_start_valid_time = 3000,
                            .long_keep_timer = 1000,
                            .button_debounce_time = 50,
                            .button_repeat_valid_count = 2,
                            .button_repeat_valid_time = 500};

    if (OPRT_OK == tdl_button_create(BUTTON_NAME, &cfg, &s_btn)) {
        tdl_button_event_register(s_btn, TDL_BUTTON_PRESS_DOWN, __btn_cb);
        tdl_button_event_register(s_btn, TDL_BUTTON_PRESS_SINGLE_CLICK, __btn_cb);
        PR_NOTICE("PWR physical key ready: %s", BUTTON_NAME);
    } else {
        PR_ERR("PWR button create failed");
    }
#else
    PR_NOTICE("PWR no BUTTON_NAME, touch-only wake");
#endif
}

/* ---------- 对外 ---------- */

void ui_power_init(void)
{
    if (s_inited) {
        return;
    }

    s_disp = lv_display_get_default();
    __load_cfg();
    s_state = UI_POWER_AWAKE;
    s_bright = UI_POWER_BRIGHT_FULL;

    __button_init();

    /* 触摸唤醒轮询（wave3b 真机修复 §2）：30ms 一拍，与 1s 心跳解耦 */
    lv_timer_create(__wake_poll_cb, PWR_WAKE_POLL_MS, NULL);

    s_inited = true;
    PR_NOTICE("PWR ready: idle=%u min exempt=%d bright=%u", (unsigned)s_idle_min, s_exempt ? 1 : 0,
              (unsigned)s_bright);
}

void ui_power_activity(void)
{
    if (!s_inited) {
        return;
    }
    __wake("touch", false);
}

void ui_power_key_activity(void)
{
    s_key_ms = (uint32_t)tal_system_get_millisecond();
    s_key_wake = true;
}

/* 唤醒轮询（30ms lv_timer，LVGL 线程）：旧兜底在 1s 心跳里，点在按钮上的
 * 按下最多迟 1s 唤醒——抬起时 CLICKED 已派发，即使 __wake 里的 reset 也救
 * 不回。提频后按下 -> PRESSED 事件（空白区）/ 本轮询（按钮上）两条路都在
 * 手势结束前唤醒，OFF 沿的 lv_indev_reset 才真正赶在 CLICKED 之前 */
static void __wake_poll_cb(lv_timer_t *t)
{
    lv_indev_t *indev = NULL;

    (void)t;
    if (!s_inited) {
        return;
    }
    for (indev = lv_indev_get_next(NULL); indev != NULL; indev = lv_indev_get_next(indev)) {
        if (LV_INDEV_STATE_PRESSED == lv_indev_get_state(indev)) {
            __wake("touch", false); /* OFF 沿的误触吞除统一在 __wake 内 */
            break;
        }
    }
}

void ui_power_tick(void)
{
    uint32_t limit_s;

    if (!s_inited) {
        return;
    }

    /* 物理键：线程安全落地 */
    if (s_key_wake) {
        s_key_wake = false;
        __wake("key", true);
    }

    /* 触摸兜底轮询已移到 __wake_poll_cb（30ms，见其注释）；AWAKE 态的
     * idle 重置同样由它覆盖（任何按下都会 __wake -> s_idle_s=0） */

    /* 人在用（录音/VNC/注册豁免）：不熄屏，并且不留残余倒计时。
     * v0.12 hold 语义（wave3b §3.1）：hold 命中（渐亮期）→ 在 __wake 之前
     * return——不唤醒、不写亮度、空闲计时仍清零（退出 hold 后不留残余倒计时），
     * 亮度控制权完全在注册者；仅 active 命中 → 现状行为（__wake 拉满）；
     * 都未命中 → 正常 DIM/OFF 推进。 */
    if (__exempt_active()) {
        s_idle_s = 0;
        if (__exempt_hold()) {
            return; /* hold（渐亮期）：不唤醒不写亮度，亮度控制权在注册者 */
        }
        if (UI_POWER_AWAKE != s_state) {
            __wake("activity", false);
        }
        return;
    }

    if (0 != s_page_override_s) {
        /* 页面级覆盖：无视全局 idle_min（含 0=关闭），时长由页面自定（时钟页 60s） */
        limit_s = s_page_override_s;
    } else {
        if (0 == s_idle_min) {
            if (UI_POWER_AWAKE != s_state) {
                __wake("cfg", false);
            }
            return;
        }
        limit_s = s_idle_min * 60u;
    }
    s_idle_s++;
    s_log_s++;

    if (UI_POWER_AWAKE == s_state && s_idle_s >= limit_s) {
        s_state = UI_POWER_DIM;
        __apply_brightness_anim(UI_POWER_BRIGHT_DIM, 1200); /* DIM 缓降（惊艳包 B） */
        PR_NOTICE("PWR dim idle=%us bright=%u", (unsigned)s_idle_s, (unsigned)s_bright);
    } else if (UI_POWER_DIM == s_state && s_idle_s >= 2u * limit_s) {
        s_state = UI_POWER_OFF;
        __apply_brightness_anim(0, 1200); /* 息屏渐暗（惊艳包 B） */
        PR_NOTICE("PWR off idle=%us", (unsigned)s_idle_s);
    }

    if (s_log_s >= LOG_EVERY_TICKS) {
        s_log_s = 0;
        PR_NOTICE("PWR state=%s bright=%u idle_s=%u", (UI_POWER_AWAKE == s_state)   ? "AWAKE"
                                                    : (UI_POWER_DIM == s_state) ? "DIM"
                                                                                 : "OFF",
                  (unsigned)s_bright, (unsigned)s_idle_s);
    }
}

uint32_t ui_power_idle_min(void)
{
    return s_idle_min;
}

void ui_power_set_idle_min(uint32_t minutes)
{
    if (!(0 == minutes || 1 == minutes || 3 == minutes || 5 == minutes || 10 == minutes ||
          30 == minutes)) {
        return;
    }
    s_idle_min = minutes;
    s_idle_s = 0;
    __save_u32(KV_IDLE_MIN, minutes);
    if (UI_POWER_AWAKE != s_state) {
        __wake("cfg", false);
    }
    PR_NOTICE("PWR cfg updated: idle=%u min", (unsigned)s_idle_min);
}

void ui_power_set_page_idle_override(uint32_t seconds)
{
    s_page_override_s = seconds;
    s_idle_s = 0; /* 换息屏时长时重置本段空闲计时，避免刚切页就息屏 */
    PR_DEBUG("PWR page idle override: %us", (unsigned)seconds);
}

bool ui_power_exempt_enabled(void)
{
    return s_exempt;
}

void ui_power_set_exempt_enabled(bool on)
{
    s_exempt = on;
    __save_u32(KV_PWR_EXEMPT, on ? 1 : 0);
    PR_NOTICE("PWR cfg updated: exempt=%d", s_exempt ? 1 : 0);
}

UI_POWER_STATE_E ui_power_state(void)
{
    return s_state;
}

uint8_t ui_power_brightness(void)
{
    return s_bright;
}
