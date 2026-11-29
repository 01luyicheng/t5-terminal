/**
 * @file soak_app.c
 * @brief 8 小时浸泡测试：每 5 分钟一次 VNC 会话、每 30 分钟切页、每小时打点
 *
 * 只在 T5_SOAK_ENABLE=1 的测试镜像里编译出实体；交付镜像为空函数。
 * 日志行格式（供 tools/soak_report.py 解析）：
 *   每 5 分钟： SOAK t=<秒> heap=... psram=... min_ever=... largest=... stack_*=... ...
 *   每小时：   SOAK h=<小时> heap=... largest=... min_stack=... wifi_reconn=...
 */
#include "soak_app.h"

#ifndef T5_SOAK_ENABLE
#define T5_SOAK_ENABLE 0
#endif

#ifndef T5_NOCARD_TEST
#define T5_NOCARD_TEST 0
#endif

#if T5_SOAK_ENABLE

#include "tal_api.h"
#include "tal_wifi.h"
#include "net_app.h"
#include "fs_app.h"
#include "key_app.h"
#include "ui_app.h"
#include "ui_power.h"
#include "sleepbox.h" /* sleepbox_alarm_ring_active：响铃期轮切让路（本 tick 唯一
                       * 用途，调用点在下方 #if 体内；=0 空实现不引用，链接无忧） */
#include "vnc_client.h"
#include "soak_cfg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* FreeRTOS heap_4 与 tal_system 堆是同一个池（tkl_system_get_free_heap_size -> xPortGetFreeHeapSize） */
extern uint32_t xPortGetFreeHeapSize(void);
extern uint32_t xPortGetMinimumEverFreeHeapSize(void);
extern void *pvPortMalloc(size_t size);
extern void vPortFree(void *ptr);
extern unsigned int uxTaskGetStackHighWaterMark(void *xTask);

#define SESSION_PERIOD_MS 300000u  /* 5 分钟一次会话 */
#define SWITCH_PERIOD_MS  1800000u /* 30 分钟切一遍 5 个 tab（M2 收敛后 0..4） */
#define SAMPLE_PERIOD_MS  300000u  /* 5 分钟一次采样 */
#define HOUR_MS           3600000u
#define SESSION_FIRST_MS  60000u   /* 开机 1 分钟后先来一次，尽早暴露问题 */
#define SESSION_STREAM_MS 30000u
#define SESSION_READY_MS  20000u

#define SOAK_STACK 6144

#if T5_NOCARD_TEST
/* 页名顺序 = M2 的 5 个固定 tab（ui_app.c 标签栏顺序）：时钟/终端/远程/应用/配置。
 * 媒体/文件不再是 tab（启动器入口），NOCARD 巡检不再覆盖；它们的容器仍 RESIDENT
 * 常驻，真机回归走启动器手动进入（见 M2 回归清单）。 */
static const char *const s_nocard_pages[UI_PAGE_COUNT] = {"时钟", "终端", "远程",
                                                          "应用", "配置"};
#endif

static THREAD_HANDLE s_thread = NULL;
static volatile bool s_started = false;
static volatile int s_page_req = -1;
static volatile bool s_page_req_pending = false;
static uint32_t s_page_cur = 0;

static uint32_t s_vnc_ok = 0;
static uint32_t s_vnc_fail = 0;
static uint32_t s_frames_total = 0;
static uint32_t s_rx_total = 0;
static uint32_t s_hour = 0;
static uint32_t s_hour_min_heap = 0xFFFFFFFFu;
static uint16_t s_hour_min_stack = 0xFFFFu;
static uint16_t s_stack_wm = 0;
static bool s_drop3_done = false;
static bool s_drop6_done = false;
static bool s_wake_test_done = false;

static uint32_t __now(void)
{
    return (uint32_t)tal_system_get_millisecond();
}

/* 最大空闲块：二分探测，命中立刻归还 */
static uint32_t __largest_block(void)
{
    uint32_t free_bytes = (uint32_t)xPortGetFreeHeapSize();
    uint32_t lo = 0;
    uint32_t hi = (free_bytes > 8192u) ? (free_bytes - 8192u) : free_bytes;

    for (int i = 0; i < 16 && hi > lo + 1024u; i++) {
        uint32_t mid = lo + (hi - lo) / 2;
        void *p = pvPortMalloc(mid);

        if (NULL != p) {
            vPortFree(p);
            lo = mid;
        } else {
            hi = mid;
        }
    }

    return lo;
}

static uint16_t __min_stack(void)
{
    uint16_t vnc_wm = vnc_client_stack_watermark();
    uint16_t lvgl_wm = ui_app_stack_watermark();
    uint16_t m = 0xFFFFu;

    /* uxTaskGetStackHighWaterMark 返回"剩余最少空闲 word"，越小越危险 */
    if (s_stack_wm && s_stack_wm < m) {
        m = s_stack_wm;
    }
    if (vnc_wm && vnc_wm < m) {
        m = vnc_wm;
    }
    if (lvgl_wm && lvgl_wm < m) {
        m = lvgl_wm;
    }
    return (0xFFFFu == m) ? 0 : m;
}

static void __sample_line(const char *tag)
{
    uint32_t heap = (uint32_t)xPortGetFreeHeapSize();
    uint32_t min_ever = (uint32_t)xPortGetMinimumEverFreeHeapSize();
    uint32_t largest = __largest_block();
    int psram = tal_psram_get_free_heap_size();

    s_stack_wm = (uint16_t)uxTaskGetStackHighWaterMark(NULL);
    if (heap < s_hour_min_heap) {
        s_hour_min_heap = heap;
    }
    if (__min_stack() < s_hour_min_stack) {
        s_hour_min_stack = __min_stack();
    }

    PR_NOTICE("SOAK t=%us tag=%s heap=%u psram=%d min_ever=%u largest=%u min_stack=%u "
              "stack_soak=%u stack_vnc=%u stack_lvgl=%u vnc_ok=%u vnc_fail=%u frames=%u rx=%u "
              "wifi_reconn=%u wifi_disc=%u",
              (unsigned)__now() / 1000u, tag, (unsigned)heap, psram, (unsigned)min_ever,
              (unsigned)largest, (unsigned)__min_stack(), (unsigned)s_stack_wm,
              (unsigned)vnc_client_stack_watermark(), (unsigned)ui_app_stack_watermark(),
              (unsigned)s_vnc_ok, (unsigned)s_vnc_fail, (unsigned)s_frames_total,
              (unsigned)s_rx_total, (unsigned)net_app_reconnect_count(),
              (unsigned)net_app_disconnect_count());
}

/* 每小时固定格式行 */
static void __hour_line(void)
{
    uint32_t heap = (uint32_t)xPortGetFreeHeapSize();
    uint32_t largest = __largest_block();
    uint16_t min_stack = __min_stack();

    s_hour++;
    PR_NOTICE("SOAK h=%u heap=%u largest=%u min_stack=%u wifi_reconn=%u psram=%d heap_min=%u "
              "vnc_ok=%u vnc_fail=%u stack_vnc=%u stack_lvgl=%u",
              (unsigned)s_hour, (unsigned)heap, (unsigned)largest, (unsigned)min_stack,
              (unsigned)net_app_reconnect_count(), tal_psram_get_free_heap_size(),
              (unsigned)s_hour_min_heap, (unsigned)s_vnc_ok, (unsigned)s_vnc_fail,
              (unsigned)vnc_client_stack_watermark(), (unsigned)ui_app_stack_watermark());

    s_hour_min_heap = 0xFFFFFFFFu;
    s_hour_min_stack = 0xFFFFu;
}

static void __parse_target(VNC_CFG_T *cfg)
{
    char tmp[64];
    char *colon = NULL;

    memset(cfg, 0, sizeof(*cfg));
    snprintf(tmp, sizeof(tmp), "%s", SOAK_VNC_TARGET);
    colon = strrchr(tmp, ':');
    if (NULL != colon) {
        *colon = '\0';
        cfg->port = (uint16_t)strtoul(colon + 1, NULL, 10);
    }
    snprintf(cfg->host, sizeof(cfg->host), "%s", tmp);
    snprintf(cfg->password, sizeof(cfg->password), "%s", SOAK_VNC_PASS);
    cfg->dst_w = 320;
    cfg->dst_h = 352;
    cfg->shared = true;
}

static void __wait_idle(uint32_t timeout_ms)
{
    uint32_t t0 = __now();

    while (vnc_client_state() != VNC_ST_IDLE && (__now() - t0) < timeout_ms) {
        tal_system_sleep(100);
    }
}

static void __vnc_session_once(uint32_t seq)
{
    VNC_CFG_T cfg;
    uint32_t t0;
    uint32_t ready_ms = 0;
    uint32_t frames = 0;
    uint32_t rx = 0;
    uint32_t heap_b = tal_system_get_free_heap_size();
    uint32_t psram_b = tal_psram_get_free_heap_size();
    bool ready = false;

    if (VNC_ST_IDLE != vnc_client_state()) {
        vnc_client_close();
        __wait_idle(3000);
    }

    __parse_target(&cfg);
    t0 = __now();
    if (0 != vnc_client_open(&cfg)) {
        s_vnc_fail++;
        PR_ERR("SOAK session %u open failed", (unsigned)seq);
        return;
    }

    while ((__now() - t0) < SESSION_READY_MS) {
        if (VNC_ST_READY == vnc_client_state()) {
            ready = true;
            ready_ms = __now() - t0;
            break;
        }
        tal_system_sleep(200);
    }

    if (!ready) {
        s_vnc_fail++;
        PR_ERR("SOAK session %u not ready: state=%s err=%s", (unsigned)seq,
               vnc_client_state_text(), vnc_client_last_error());
        vnc_client_close();
        __wait_idle(3000);
        PR_NOTICE("SOAK sess%u heap %u->%u (%+d) psram %u->%u (%+d)", (unsigned)seq, (unsigned)heap_b,
                  (unsigned)tal_system_get_free_heap_size(),
                  (int)((int)tal_system_get_free_heap_size() - (int)heap_b), (unsigned)psram_b,
                  (unsigned)tal_psram_get_free_heap_size(),
                  (int)((int)tal_psram_get_free_heap_size() - (int)psram_b));
        return;
    }

    vnc_client_set_stream(true);
    t0 = __now();
    while ((__now() - t0) < SESSION_STREAM_MS) {
        VNC_STATE_E st = vnc_client_state();

        /* 断线重试期间不能提前收工，否则会把产品侧自愈掐断 */
        if (VNC_ST_READY != st && VNC_ST_RETRYING != st && VNC_ST_CONNECTING != st &&
            VNC_ST_HANDSHAKE != st) {
            break;
        }
        tal_system_sleep(1000);
    }

    frames = vnc_client_frames();
    rx = vnc_client_rx_bytes();
    if (VNC_ST_READY == vnc_client_state()) {
        s_vnc_ok++;
    } else {
        s_vnc_fail++;
    }
    s_frames_total += frames;
    s_rx_total += rx;
    PR_NOTICE("SOAK session %u done: state=%s ready=%ums frames=%u rx=%u retry=%u recover=%ums",
              (unsigned)seq, vnc_client_state_text(), (unsigned)ready_ms, (unsigned)frames,
              (unsigned)rx, (unsigned)vnc_client_retry_count(), (unsigned)vnc_client_recover_ms());

    vnc_client_close();
    __wait_idle(3000);

    /* 每会话堆快照：判据是"会话前后应回到同一水位"（泄漏会在这里逐次可见） */
    PR_NOTICE("SOAK sess%u heap %u->%u (%+d) psram %u->%u (%+d)", (unsigned)seq, (unsigned)heap_b,
              (unsigned)tal_system_get_free_heap_size(),
              (int)((int)tal_system_get_free_heap_size() - (int)heap_b), (unsigned)psram_b,
              (unsigned)tal_psram_get_free_heap_size(),
              (int)((int)tal_psram_get_free_heap_size() - (int)psram_b));
}

static void __soak_thread(void *arg)
{
    uint32_t t_start = __now();
    uint32_t next_session = t_start + SESSION_FIRST_MS;
    uint32_t next_switch = t_start + SWITCH_PERIOD_MS;
    uint32_t next_sample = t_start + SAMPLE_PERIOD_MS;
    uint32_t next_hour = t_start + HOUR_MS;
    uint32_t seq = 0;

    (void)arg;

    PR_NOTICE("SOAK start: ssid=%s target=%s session=%us switch=%us", SOAK_WIFI_SSID,
              SOAK_VNC_TARGET, (unsigned)(SESSION_PERIOD_MS / 1000u),
              (unsigned)(SWITCH_PERIOD_MS / 1000u));

    /* 开机等联网稳定；未在线则用测试凭据连一次（不写 KV） */
    tal_system_sleep(10000);
    if (NET_APP_ONLINE != net_app_state()) {
        PR_NOTICE("SOAK wifi connect with test credential");
        (void)net_app_wifi_connect(SOAK_WIFI_SSID, SOAK_WIFI_PASS);
        tal_system_sleep(5000);
    }

#if T5_NOCARD_TEST
    /* 无卡自检：5 个 tab 各停 20 s（0..4=时钟/终端/远程/应用/配置），
     * 切页请求仍由 UI 的 1 s 心跳消费 */
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        if (!s_page_req_pending) {
            s_page_req_pending = true;
            s_page_req = i;
        }
        tal_system_sleep(20000);
        PR_NOTICE("NOCARD page %d %s ok", i, s_nocard_pages[i]);
    }
    PR_NOTICE("NOCARD sweep done pages=%d", UI_PAGE_COUNT);
#endif

    for (;;) {
        uint32_t now = __now();

        if ((int32_t)(now - next_session) >= 0) {
            __vnc_session_once(seq++);
            next_session = __now() + SESSION_PERIOD_MS;
            now = __now();
        }

        if ((int32_t)(now - next_switch) >= 0) {
            if (!s_page_req_pending) {
                s_page_req_pending = true;
                s_page_req = (int)(s_page_cur % UI_PAGE_COUNT);
                s_page_cur++;
            }
            next_switch += SWITCH_PERIOD_MS;
        }

        if ((int32_t)(now - next_sample) >= 0) {
            __sample_line("5m");
            next_sample += SAMPLE_PERIOD_MS;
        }

        if ((int32_t)(now - next_hour) >= 0) {
            __hour_line();
            next_hour += HOUR_MS;
        }

        /* 第 4 分钟注入一次"按键活动"：此时应已 DIM/OFF，用来验证唤醒链路与延迟 */
        if (!s_wake_test_done && (now - t_start) >= 240u * 1000u) {
            s_wake_test_done = true;
            PR_NOTICE("SOAK inject key wake test (state=%d bright=%u)",
                      (int)ui_power_state(), (unsigned)ui_power_brightness());
            ui_power_key_activity();
        }

        /* 第 3、6 小时各模拟一次 Wi-Fi 掉线，验证 net_app 自愈 */
        if (!s_drop3_done && (now - t_start) >= 3u * HOUR_MS) {
            s_drop3_done = true;
            PR_NOTICE("SOAK inject wifi drop #1 (3h)");
            (void)tal_wifi_station_disconnect();
        }
        if (!s_drop6_done && (now - t_start) >= 6u * HOUR_MS) {
            s_drop6_done = true;
            PR_NOTICE("SOAK inject wifi drop #2 (6h)");
            (void)tal_wifi_station_disconnect();
        }

        tal_system_sleep(1000);
    }
}

void soak_app_start(void)
{
    THREAD_CFG_T tcfg;

    if (s_started) {
        return;
    }

#if T5_NOCARD_TEST
    PR_NOTICE("NOCARD boot storage=%s wifi=%s key=%s", fs_app_tag(), net_app_state_text(),
              key_app_ready() ? "ready" : "notready");
#endif

    memset(&tcfg, 0, sizeof(tcfg));
    tcfg.stackDepth = SOAK_STACK;
    tcfg.priority = THREAD_PRIO_2;
    tcfg.thrdname = "soak";
    tcfg.psram_mode = 1;

    if (OPRT_OK != tal_thread_create_and_start(&s_thread, NULL, NULL, __soak_thread, NULL, &tcfg)) {
        PR_ERR("SOAK thread create failed");
        return;
    }
    s_started = true;
}

void soak_app_tick(void)
{
    int req;

    if (!s_page_req_pending) {
        return;
    }
    /* 响铃期让路（v0.12 审查一般项）：ui_app 1s 心跳钩子正每秒把前台拽回
     * 睡眠页，此刻照常切页会被立刻拽回——soak 切走/心跳拽回每秒拉锯、页面
     * 抖动。丢弃本轮切页请求（巡检少切一页可接受，下轮 30min 周期照常），
     * 响铃结束后不补切：刚停铃人还停在睡眠页，立刻切走同样突兀 */
    if (sleepbox_alarm_ring_active()) {
        s_page_req_pending = false;
        PR_NOTICE("SOAK page skip (alarm ring)");
        return;
    }
    req = s_page_req;
    s_page_req_pending = false;
    if (req >= 0 && req < UI_PAGE_COUNT) {
        ui_app_switch_page(req);
        PR_NOTICE("SOAK page -> %d", req);
    }
}

unsigned int soak_app_stack_watermark(void)
{
    return s_stack_wm;
}

#else /* !T5_SOAK_ENABLE */

void soak_app_start(void)
{
}

void soak_app_tick(void)
{
}

unsigned int soak_app_stack_watermark(void)
{
    return 0;
}

#endif
