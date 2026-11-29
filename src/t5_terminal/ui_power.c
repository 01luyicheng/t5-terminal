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

static void __wake(const char *src, bool src_is_key)
{
    uint32_t now = (uint32_t)tal_system_get_millisecond();
    uint32_t base = src_is_key ? s_key_ms : now;

    if (UI_POWER_AWAKE != s_state) {
        s_wake_latency_ms = now - base;
        PR_NOTICE("PWR wake src=%s latency=%ums (from %s)", src, (unsigned)s_wake_latency_ms,
                  (UI_POWER_DIM == s_state) ? "DIM" : "OFF");
    }
    s_state = UI_POWER_AWAKE;
    s_idle_s = 0;
    __apply_brightness(UI_POWER_BRIGHT_FULL);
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
    __apply_brightness(0);
    PR_NOTICE("PWR request off (extern)");
}

void ui_power_set_bright_ext(uint8_t v)
{
    if (!s_inited) {
        return;
    }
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

void ui_power_tick(void)
{
    uint32_t limit_s;
    lv_indev_t *indev = NULL;

    if (!s_inited) {
        return;
    }

    /* 物理键：线程安全落地 */
    if (s_key_wake) {
        s_key_wake = false;
        __wake("key", true);
    }

    /* 兜底：短按可能没触发事件，直接轮询 indev 按下状态 */
    for (indev = lv_indev_get_next(NULL); indev != NULL; indev = lv_indev_get_next(indev)) {
        if (LV_INDEV_STATE_PRESSED == lv_indev_get_state(indev)) {
            __wake("touch", false);
            break;
        }
    }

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
        __apply_brightness(UI_POWER_BRIGHT_DIM);
        PR_NOTICE("PWR dim idle=%us bright=%u", (unsigned)s_idle_s, (unsigned)s_bright);
    } else if (UI_POWER_DIM == s_state && s_idle_s >= 2u * limit_s) {
        s_state = UI_POWER_OFF;
        __apply_brightness(0);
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
