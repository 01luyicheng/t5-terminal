/**
 * @file kitchen.c
 * @brief 厨房多路计时器数据层实现：3 路并行计时 + 响铃排队 + 常用时长 KV 记忆
 *
 * 响铃方案：开机（首次 init）用 256 点正弦表合成 1s"叮叮叮"三连音（1760Hz
 * 三声短促双音，PSRAM 32000B），经 audio_app_play_extern() 复用播放线程出声
 * ——与 pomo/sleepbox/voice_memo 共用同一音频状态机与守卫（提交前查
 * RECORDING/PLAYING + audio_app_rec_pending 未落盘录音，忙则本拍放弃、
 * 下一拍重试，绝不抢占；守卫统一为 wave2 §4.1 的 rec_pending 版）。
 *
 * 响铃排队（多路同时到点）：s_ring_q[] 按到点先后入队，队头是"当前响铃路"
 * （pomo 同款节奏：3 声/组 0/5/10s，组间静默 30s，循环到确认）。任意 RING 路
 * 都可先按"知道了"（不一定要等队头）——按队头 ack 才会触发下一路立即响。
 *
 * 常用时长记忆：每路 tal_kv 存 "m1,m2,m3" 字符串（新在前），启动计时即记账
 * （去重提前，挤掉最旧）。
 */

#include "kitchen.h"
#include "audio_app.h"
#include "sleepbox.h"
#include "ui_notify.h"   /* 波 1：到点全局事件（事件区 + 亮屏弹回计时页） */
#include "ui_app.h"      /* UI_APP_ID_KITCHEN（弹回目标） */
#include "ui_settings.h" /* v0.12.1：铃声音量三档（到点铃统一缩放入口） */

#include "tal_api.h"
#include "tal_kv.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 集成新增项（v0.12 落地）：守卫统一为 wave2 §4.1 的 rec_pending 版
 * （wave3b INTEGRATION §2），四个使用方（pomo/voice_memo/sleepbox/kitchen）
 * 同一式样。play_extern/rec_pending 均在 audio_app.h（v0.10 已集），
 * wip 阶段 extern 声明删除 */

/* ---------- 铃声 ---------- */

#define KTC_BELL_RATE       16000
#define KTC_BELL_SAMPLES    16000 /* 1.0 秒 */
#define KTC_BELL_BYTES      (KTC_BELL_SAMPLES * 2)

/* 256 点正弦表，幅值 10000（pomo.c 同款，留 Flash） */
static const int16_t __sin_lut[256] = {
        0,    245,    491,    736,    980,   1224,   1467,   1710,
     1951,   2191,   2430,   2667,   2903,   3137,   3369,   3599,
     3827,   4052,   4276,   4496,   4714,   4929,   5141,   5350,
     5556,   5758,   5957,   6152,   6344,   6532,   6716,   6895,
     7071,   7242,   7410,   7572,   7730,   7883,   8032,   8176,
     8315,   8449,   8577,   8701,   8819,   8932,   9040,   9142,
     9239,   9330,   9415,   9495,   9569,   9638,   9700,   9757,
     9808,   9853,   9892,   9925,   9952,   9973,   9988,   9997,
    10000,   9997,   9988,   9973,   9952,   9925,   9892,   9853,
     9808,   9757,   9700,   9638,   9569,   9495,   9415,   9330,
     9239,   9142,   9040,   8932,   8819,   8701,   8577,   8449,
     8315,   8176,   8032,   7883,   7730,   7572,   7410,   7242,
     7071,   6895,   6716,   6532,   6344,   6152,   5957,   5758,
     5556,   5350,   5141,   4929,   4714,   4496,   4276,   4052,
     3827,   3599,   3369,   3137,   2903,   2667,   2430,   2191,
     1951,   1710,   1467,   1224,    980,    736,    491,    245,
        0,   -245,   -491,   -736,   -980,  -1224,  -1467,  -1710,
    -1951,  -2191,  -2430,  -2667,  -2903,  -3137,  -3369,  -3599,
    -3827,  -4052,  -4276,  -4496,  -4714,  -4929,  -5141,  -5350,
    -5556,  -5758,  -5957,  -6152,  -6344,  -6532,  -6716,  -6895,
    -7071,  -7242,  -7410,  -7572,  -7730,  -7883,  -8032,  -8176,
    -8315,  -8449,  -8577,  -8701,  -8819,  -8932,  -9040,  -9142,
    -9239,  -9330,  -9415,  -9495,  -9569,  -9638,  -9700,  -9757,
    -9808,  -9853,  -9892,  -9925,  -9952,  -9973,  -9988,  -9997,
   -10000,  -9997,  -9988,  -9973,  -9952,  -9925,  -9892,  -9853,
    -9808,  -9757,  -9700,  -9638,  -9569,  -9495,  -9415,  -9330,
    -9239,  -9142,  -9040,  -8932,  -8819,  -8701,  -8577,  -8449,
    -8315,  -8176,  -8032,  -7883,  -7730,  -7572,  -7410,  -7242,
    -7071,  -6895,  -6716,  -6344,  -6152,  -5957,  -5758,  -5556,
    -5350,  -5141,  -4929,  -4714,  -4496,  -4276,  -4052,  -3827,
    -3599,  -3369,  -3137,  -2903,  -2667,  -2430,  -2191,  -1951,
    -1710,  -1467,  -1224,   -980,   -736,   -491,   -245,
};

static uint8_t *s_bell = NULL; /* PSRAM 32000B，首次 init 合成 */

/**
 * @brief 合成"叮叮叮"三连音：1760Hz(A6) 三声各 0.16s（隔 0.14s），穿透力强，
 *        12ms 起音防爆音
 */
static void __bell_build(void)
{
    uint32_t ph = 0;

    s_bell = (uint8_t *)tal_psram_malloc(KTC_BELL_BYTES);
    if (NULL == s_bell) {
        PR_ERR("ktc bell malloc %d failed (silent mode)", (int)KTC_BELL_BYTES);
        return;
    }

    for (int i = 0; i < KTC_BELL_SAMPLES; i++) {
        int32_t s = 0;

        if ((i < 2560) || (i >= 4000 && i < 6560) || (i >= 8000 && i < 10560)) {
            int k;    /* 音内位置 */
            int dur;  /* 单音长度 */

            if (i < 2560) {
                k = i;
                dur = 2560;
            } else if (i < 8000) {
                k = i - 4000;
                dur = 2560;
            } else {
                k = i - 8000;
                dur = 2560;
            }
            {
                int env = 10000 - 7800 * k / dur; /* 10000 -> 2200 线性衰减 */

                if (k < 192) {
                    env = env * k / 192; /* 12ms 起音防爆音 */
                }
                ph += (uint32_t)(1760 * 4096 / 1000);
                s = (int32_t)__sin_lut[(ph >> 8) & 0xFF] * env / 10000;
            }
        }

        s_bell[2 * i] = (uint8_t)(s & 0xFF);
        s_bell[2 * i + 1] = (uint8_t)((s >> 8) & 0xFF);
    }

    PR_NOTICE("ktc bell built %d bytes @%dHz", (int)KTC_BELL_BYTES, (int)KTC_BELL_RATE);
}

/**
 * @brief 响一声。音频被占用（录音/回放/缓冲有未落盘录音）就放弃这一拍，
 *        下个节拍点再试；例外：占通道的是睡眠盒白噪音（4s 块 ~97% 占空比
 *        的无缝续播）时抢停后本拍直接提交——铃优先于背景声（wave3b §1）
 */
static void __ring_once(void)
{
    AUDIO_APP_STATE_E st;

    if (NULL == s_bell || !audio_app_ready()) {
        return; /* 无铃声资源：UI 靠该路闪红提示，到点提示不中断 */
    }
    st = audio_app_state();
    if (AUDIO_APP_RECORDING == st) {
        return; /* 录音中不抢占 */
    }
    if (AUDIO_APP_PLAYING == st && !sleepbox_noise_playing()) {
        return; /* 别人的播放（备忘录/媒体回放等）：下个节拍点再试 */
    }
    /* 断噪音续播（含铃在 4s 块间隙插队的场景：此时 READY 也可能"下一拍
     * 就续上"）。未开噪音时空操作；线程侧只断续播不调 stop，本模块下面
     * 同步停音，不会掐掉自己刚提交的铃。铃播完后噪音不自动恢复 */
    sleepbox_noise_yield();
    if (AUDIO_APP_PLAYING == st) {
        (void)audio_app_stop_play(); /* 停掉在播的噪音块，立即给铃让通道 */
    }
    if (audio_app_rec_pending()) {
        /* 缓冲里有未落盘录音：本声降级为闪红提示，保存成功后自动恢复
         * （wave2 §4.1 S3 策略）。rec_pending 只认录音链路（start_rec 置位、
         * save_wav 清位），play_extern 播放不触碰它——"上一声是自己的铃"
         * 不会被误判，无需旧版 s_own_ring 补偿标志（守卫统一时删除） */
        return;
    }

    /* COM_ERROR：stop→play 竞态小窗口，5s 后的下一拍自然重试。
     * 铃声音量三档（惊艳包 B）：gain<100 时 audio_app 锁内统一缩放 PCM */
    (void)audio_app_play_extern_vol(s_bell, KTC_BELL_BYTES, ui_settings_bell_gain_pct());
}

/* ---------- 计时状态（全部仅 LVGL 线程访问：tick 与 UI 回调同线程，零锁） ---------- */

typedef struct {
    KTC_ST_E st;
    uint32_t set_ms;   /* 设定时长 ms */
    uint32_t end_ms;   /* 到点时刻（tal_system_get_millisecond 时间轴） */
    char name[KTC_NAME_MAX];
} KTC_LANE_T;

static KTC_LANE_T s_lane[KTC_TIMER_MAX];

/* 响铃队列：按到点先后（入队序） */
static int s_ring_q[KTC_TIMER_MAX];
static int s_ring_n = 0;

/* 当前队头的响铃节奏锚（pomo S4 同款：3 声/组，组间静默 30s） */
static uint32_t s_group_ms = 0;
static uint32_t s_last_ring_ms = 0;
static uint8_t s_ring_cnt = 0;
static int s_cur_ring = -1; /* 上一次节奏锚对应的路（换队头时重锚） */

/* 常用时长记忆（分钟，新在前） */
static uint32_t s_recent[KTC_TIMER_MAX][KTC_RECENT_N];
static int s_recent_n[KTC_TIMER_MAX];

static lv_timer_t *s_tick_timer = NULL;
static bool s_inited = false;

/* v0.12：自测探针（ui_app.c P9d）置位期间常用时长不记账不写 KV——KV 跨重启
 * 持久化，"探针后清理"要同时回滚内存与 KV 两条路，mute 一处开关更省且与
 * pomo_stats_mute（wip_wave2 INTEGRATION §7 建议 5）模式对齐 */
static volatile bool s_stats_mute = false;

/* ---------- KV 记忆 ---------- */

#define KTC_KV_BASE "ktc_h"

static void __recent_save(int idx)
{
    char buf[32];
    int used = 0;

    used += snprintf(buf, sizeof(buf), "%u", (unsigned)s_recent[idx][0]);
    for (int i = 1; i < s_recent_n[idx]; i++) {
        used += snprintf(buf + used, sizeof(buf) - used, ",%u", (unsigned)s_recent[idx][i]);
    }
    {
        char key[12];

        snprintf(key, sizeof(key), "%s%d", KTC_KV_BASE, idx);
        if (0 != tal_kv_set(key, (const uint8_t *)buf, strlen(buf))) {
            PR_ERR("ktc kv save failed: %s", key);
        }
    }
}

static void __recent_load(void)
{
    for (int idx = 0; idx < KTC_TIMER_MAX; idx++) {
        char key[12];
        uint8_t *val = NULL;
        size_t len = 0;

        s_recent_n[idx] = 0;
        snprintf(key, sizeof(key), "%s%d", KTC_KV_BASE, idx);
        if (0 != tal_kv_get(key, &val, &len) || NULL == val || 0 == len) {
            if (NULL != val) {
                tal_kv_free(val);
            }
            continue;
        }
        /* llm_client __kv_str 惯例：限长拷贝补 NUL 再解析 */
        char buf[32];
        size_t n = (len < sizeof(buf) - 1) ? len : (sizeof(buf) - 1);

        memcpy(buf, val, n);
        buf[n] = '\0';
        tal_kv_free(val);

        {
            const char *p = buf;

            while (s_recent_n[idx] < KTC_RECENT_N && '\0' != *p) {
                char *end = NULL;
                unsigned long m = strtoul(p, &end, 10);

                if (end == p) {
                    break; /* 解析不动：脏数据按已有条数收尾 */
                }
                if (m > 0 && m <= KTC_MAX_MIN) {
                    s_recent[idx][s_recent_n[idx]++] = (uint32_t)m;
                }
                p = (',' == *end) ? end + 1 : end;
                if (NULL == end || '\0' == *p) {
                    break;
                }
            }
        }
        PR_NOTICE("ktc recent[%d]: %u.. (%d)", idx,
                  s_recent_n[idx] ? (unsigned)s_recent[idx][0] : 0u, s_recent_n[idx]);
    }
}

static void __recent_add(int idx, uint32_t minutes)
{
    int found = -1;

    if (s_stats_mute) {
        return; /* 探针静默：不记账不写盘（pomo_stats_mute 同款，见 s_stats_mute 注释） */
    }

    for (int i = 0; i < s_recent_n[idx]; i++) {
        if (s_recent[idx][i] == minutes) {
            found = i;
            break;
        }
    }

    if (found >= 0) {
        /* 已存在：提到最前（稳定的 LRU 前移） */
        for (int i = found; i > 0; i--) {
            s_recent[idx][i] = s_recent[idx][i - 1];
        }
        s_recent[idx][0] = minutes;
    } else {
        /* 插入最前，挤掉最旧 */
        int n = (s_recent_n[idx] < KTC_RECENT_N) ? s_recent_n[idx] + 1 : KTC_RECENT_N;

        for (int i = n - 1; i > 0; i--) {
            s_recent[idx][i] = s_recent[idx][i - 1];
        }
        s_recent[idx][0] = minutes;
        s_recent_n[idx] = n;
    }

    __recent_save(idx);
}

/* ---------- UTF-8 安全截断 ---------- */

/**
 * @brief 返回 s 在 cap 字节内能容纳的完整字符字节数（绝不切半多字节字符）
 *
 * 非法首字节按 1 字节算（吞掉容错，同 ui_text 语义）；正向扫描天然处理
 * "首字节结尾放不下整个字符"的边界，比回退法少两个坑。
 */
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

/* ---------- 响铃队列 ---------- */

static void __ring_push(int idx)
{
    if (s_ring_n < KTC_TIMER_MAX) {
        s_ring_q[s_ring_n++] = idx;
    }
}

static void __ring_remove(int idx)
{
    for (int i = 0; i < s_ring_n; i++) {
        if (s_ring_q[i] == idx) {
            for (int k = i; k < s_ring_n - 1; k++) {
                s_ring_q[k] = s_ring_q[k + 1];
            }
            s_ring_n--;
            return;
        }
    }
}

/**
 * @brief 响铃节拍：队头 3 声/组（0/5/10s），组间静默 30s，循环到确认。
 *        队头变化时重锚节奏（新队头立即响第一声）。
 */
static void __ring_pace(uint32_t now)
{
    int head;

    if (0 == s_ring_n) {
        s_cur_ring = -1; /* 队列空：下一轮到点重新锚定第一声 */
        return;
    }
    head = s_ring_q[0];

    if (head != s_cur_ring) {
        s_cur_ring = head;
        s_group_ms = now;
        s_last_ring_ms = now - 5000u; /* 新队头第一声立即响 */
        s_ring_cnt = 0;
    }

    if (now - s_group_ms >= 30000u) {
        s_group_ms = now;
        s_last_ring_ms = now - 5000u;
        s_ring_cnt = 0;
    }
    if (s_ring_cnt < 3 && now - s_last_ring_ms >= 5000u) {
        s_last_ring_ms = now;
        s_ring_cnt++;
        __ring_once();
    }
}

/* ---------- 1s tick（模块级 lv_timer，LVGL 线程） ---------- */

static void __tick_cb(lv_timer_t *t)
{
    uint32_t now = (uint32_t)tal_system_get_millisecond();
    (void)t;

    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        KTC_LANE_T *ln = &s_lane[i];

        if (KTC_ST_RUN != ln->st) {
            continue;
        }
        /* 用到点时刻反算剩余：timer 抖动不漂移，跨分钟/小时天然正确。
         * 入队先于 st=RING 发布（同 kitchen_start 写序纪律：数据先写、
         * st 最后）：__ring_push 不防重，若先置 RING 后入队，跨线程读侧
         * （P9d 探针）会见 RING 却 ring_count 不含本路；cancel 撕裂在两
         * 写之间时 remove 落空、随后入队成幽灵铃（lane 已 IDLE 无 ack 路
         * 径）。入队在前，见 RING 时队列必已登记，cancel 的 remove 必能
         * 摘除 */
        if ((int32_t)(now - ln->end_ms) >= 0) {
            __ring_push(i);
            ln->st = KTC_ST_RING;
            PR_NOTICE("ktc lane %d done (%s)", i, ln->name[0] ? ln->name : "-");
            /* 波 1：全局事件（翻转沿才走这里，RING 持续期不重入）。人不在
             * 计时页时事件区提示 + 亮屏 + 弹回；同类覆盖防抖，多路同拍到
             * 点只发一条 */
            ui_notify_post(UI_NOTIFY_RING, "计时到点", UI_APP_ID_KITCHEN);
        }
    }

    __ring_pace(now);
}

/* ---------- 对外 ---------- */

void kitchen_init(void)
{
    if (s_inited) {
        return;
    }

    memset(s_lane, 0, sizeof(s_lane));
    s_ring_n = 0;
    s_cur_ring = -1;

    __recent_load();
    __bell_build();

    /* 模块级 timer：不属于任何页面，页面切走/销毁计时照走（厨房场景关键；
     * 豁免条款与回收条件见 kitchen.h kitchen_deinit 注释、INTEGRATION §4.3） */
    s_tick_timer = lv_timer_create(__tick_cb, 1000, NULL);

    s_inited = true;
    PR_NOTICE("kitchen ready: 3 lanes, bell=%s", (NULL != s_bell) ? "ok" : "NA");
}

void kitchen_deinit(void)
{
    /* 调用点：整体卸载 / ui_kitchen_destroy 的无活动会话回收（见 kitchen.h） */
    if (NULL != s_tick_timer) {
        lv_timer_del(s_tick_timer);
        s_tick_timer = NULL;
    }
    if (NULL != s_bell) {
        tal_psram_free(s_bell);
        s_bell = NULL;
    }
    s_inited = false;
    s_ring_n = 0;
    s_cur_ring = -1;
    memset(s_lane, 0, sizeof(s_lane));
}

int kitchen_recent(int idx, uint32_t out[KTC_RECENT_N], int *out_n)
{
    if (idx < 0 || idx >= KTC_TIMER_MAX || NULL == out || NULL == out_n) {
        return -1;
    }
    for (int i = 0; i < KTC_RECENT_N; i++) {
        out[i] = s_recent[idx][i];
    }
    *out_n = s_recent_n[idx];
    return 0;
}

void kitchen_start(int idx, uint32_t minutes, const char *name)
{
    KTC_LANE_T *ln;

    if (idx < 0 || idx >= KTC_TIMER_MAX) {
        return;
    }
    ln = &s_lane[idx];
    if (KTC_ST_IDLE != ln->st) {
        return; /* 该路已在计时/响铃 */
    }
    if (0 == minutes) {
        minutes = 1;
    }
    if (minutes > KTC_MAX_MIN) {
        minutes = KTC_MAX_MIN;
    }

    /* 写序纪律（v0.12 审查一般项）：set_ms/end_ms/name 等数据字段先写，
     * st=KTC_ST_RUN 最后写（以 st 为发布屏障）。P9d 探针自测线程调本函数
     * 与 LVGL 线程 __tick_cb 并发：若 st 先写、end_ms 后写，tick 可读到
     * RUN + end_ms=0（IDLE 清零残留），(now-0)>=0 恒真 → 误判到点立即转
     * RING，探针 st 检查 FAIL 且响幽灵铃。st 发布时数据必已就绪，读侧
     * 所见状态自洽 */
    ln->set_ms = minutes * 60000u;
    ln->end_ms = (uint32_t)tal_system_get_millisecond() + ln->set_ms;

    memset(ln->name, 0, sizeof(ln->name));
    if (NULL != name) {
        /* 安全截断（KTC_NAME_MAX=16：cap 15 字节容 5 汉字 + NUL，与 ui_kitchen
         * textarea 上限一致），不切半汉字 */
        size_t n = __utf8_fit(name, sizeof(ln->name) - 1);

        memcpy(ln->name, name, n);
        ln->name[n] = '\0';
    }

    __recent_add(idx, minutes);

    ln->st = KTC_ST_RUN;

    PR_NOTICE("ktc lane %d start %u min (%s)", idx, (unsigned)minutes,
              ln->name[0] ? ln->name : "-");
}

void kitchen_cancel(int idx)
{
    KTC_LANE_T *ln;

    if (idx < 0 || idx >= KTC_TIMER_MAX) {
        return;
    }
    ln = &s_lane[idx];
    if (KTC_ST_IDLE == ln->st) {
        return;
    }
    if (KTC_ST_RING == ln->st) {
        __ring_remove(idx);
    }
    ln->st = KTC_ST_IDLE;
    PR_NOTICE("ktc lane %d cancel", idx);
}

void kitchen_ack(int idx)
{
    KTC_LANE_T *ln;

    if (idx < 0 || idx >= KTC_TIMER_MAX) {
        return;
    }
    ln = &s_lane[idx];
    if (KTC_ST_RING != ln->st) {
        return;
    }
    __ring_remove(idx);
    ln->st = KTC_ST_IDLE;
    /* 队头被确认后 __ring_pace 检测到新队头自动重锚，立即响下一路第一声 */
    PR_NOTICE("ktc lane %d ack", idx);
}

bool kitchen_status(KTC_TIMER_T out[KTC_TIMER_MAX])
{
    uint32_t now = (uint32_t)tal_system_get_millisecond();

    if (NULL == out) {
        return false;
    }

    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        const KTC_LANE_T *ln = &s_lane[i];

        out[i].st = ln->st;
        out[i].set_s = ln->set_ms / 1000u;
        memset(out[i].name, 0, sizeof(out[i].name));
        memcpy(out[i].name, ln->name, sizeof(out[i].name) - 1);

        if (KTC_ST_RUN == ln->st) {
            int32_t left_ms = (int32_t)(ln->end_ms - now);

            out[i].remain_s = (left_ms > 0) ? (uint32_t)((left_ms + 999u) / 1000u) : 0;
            if (0 == out[i].remain_s) {
                out[i].remain_s = 1; /* tick 尚未翻转该路：显示 00:01 而非 00:00 */
            }
        } else {
            out[i].remain_s = 0;
        }
    }

    return true;
}

int kitchen_ring_count(void)
{
    return s_ring_n;
}

bool kitchen_busy(void)
{
    for (int i = 0; i < KTC_TIMER_MAX; i++) {
        if (KTC_ST_IDLE != s_lane[i].st) {
            return true;
        }
    }
    return false;
}

void kitchen_stats_mute(bool mute)
{
    s_stats_mute = mute;
}
