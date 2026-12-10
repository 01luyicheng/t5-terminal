/**
 * @file sleepbox.c
 * @brief 床头睡眠盒数据层实现：白噪音流式合成 + 渐亮闹钟 + 睡前模式
 *
 * 白噪音方案（零素材、全整数合成，16k/16bit/mono）：
 * - 4 秒循环块（64000 样本 = 128000 字节，PSRAM 单缓冲）：每拍现场生成
 *   "原始幅度"PCM，提交前按音量档缩放 + 块头尾 24ms 线性淡入淡出（防爆音，
 *   同时掩盖送播间隙），int32 中间量 + 16bit 钳制，绝不溢出。
 * - 送播用 audio_app_play_extern()（同步 memcpy 进 audio_app 的 10s 缓冲后
 *   交播放线程），返回即可重填本缓冲——单缓冲够用，无需双缓冲。
 * - 雨声 = 两级低通白噪（雨幕，实际截止 ~470/224Hz，系数注释见
 *   __rain_sample）+ 5 个并发"雨滴槽"（随机触发的衰减正弦爆点，每槽独立
 *   泊松抽判）；风扇声 = 带通白噪（实际 ~65~373Hz，系数注释见 __fan_sample）
 *   + 15Hz 正弦幅度调制（叶片节奏感）。滤波器状态跨块延续，块间频谱连续；
 *   随机数只用 LCG 高位段（低位周期短，会让 4s 块听出重复）。
 * - 集成增量（v0.12 已全部落地进正式头文件）：audio_app_play_extern /
 *   audio_app_rec_pending（守卫统一为 wave2 §4.1 的 rec_pending 版，见
 *   wave3b INTEGRATION §2）、ui_power_request_off / ui_power_set_bright_ext /
 *   ui_power_state_bright（ui_power §3）、ui_power_exempt_register / _register_hold
 *   （wave2b 注册表 + wave3b hold 扩展 §3.1），声明来自 audio_app.h / ui_power.h。
 *
 * 闹钟方案：tal_kv 存 HH:MM（跨重启保留）；系统时间经 UTC+时区偏移（KV
 * slp_tz，默认北京 +28800）折算本地秒，每 100ms 算一次"距响铃秒差"：
 *   diff in (0,600] → 渐亮期（背光从当前值 1Hz 阶梯爬到 100，档位=整型百分数，
 *                      底层 PWM 连续可调，100 档即每 6s 一档的阶梯渐变）
 *   diff in [-600,0] → 响铃（先停白噪音；渐进音量：每 3 声升一档，35/65/100%）
 * 只用高位段随机数与单写者标量，无浮点；时间未同步（年 < 2024）不触发。
 *
 * 床头场景闭环（v0.12.1 增量，三点都在本文件数据层，UI 见 ui_sleep.c）：
 * - 闹钟贪睡：响铃中 sleepbox_alarm_snooze() -> 停铃重进 RAMP，响铃目标临时
 *   改写为 now+300s（diff 回 300 内走既有渐亮入口/到点回 RING），亮度从 0
 *   重新爬；白噪音不恢复（__goto_ring 已 halt，贪睡不再 start）。次数不限，
 *   到点再响可再贪睡；点"起床"停止即回 IDLE（布防等明天）。
 * - 白噪音渐弱收尾：睡前模式剩 3 分钟起音量按剩余时间线性落 0（提交块内
 *   逐样本插值，听感平滑），到点时已无声再 halt；手动停/闹钟打断不渐弱。
 * - 睡前会话时长：睡前模式启动记 KV 起点（slp_sess_start，UTC posix），响铃
 *   停止/手动结束/自然到点三个停点结算"白噪音开了多久"（posix 差，跨午夜
 *   天然正确）；时间未同步/无起点不出数。KV 仅留痕，跨重启会话不恢复
 *   （断电段不该算进白噪音时长，诚实原则）。
 */

#include "sleepbox.h"
#include "audio_app.h"
#include "audio_arbiter.h"
#include "ui_power.h"
#include "ui_notify.h" /* 波 1：闹钟全局事件（原 ui_app 心跳专用钩子迁入通用
                        * 机制——本文件 __goto_ring 置沿 post，心跳亮屏+弹回） */
#include "ui_app.h"    /* UI_APP_ID_SLEEP（弹回目标） */

#include "tal_kv.h"
#include "tal_api.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- 集成增量（v0.12 落地：以下接口均已进正式头文件，wip 阶段 extern 删除） ----------
 * audio_app_play_extern / audio_app_rec_pending -> audio_app.h（v0.10/v0.11 已集）
 * ui_power_request_off / ui_power_set_bright_ext / ui_power_state_bright
 * ui_power_exempt_register / ui_power_exempt_register_hold -> ui_power.h（v0.12 §3/§3.1）
 * 时间源：tal_time_get_posix（SNTP 对时后的系统时间，本模块不 extern
 * weather_client 接口；时区用 KV slp_tz，见 wave3b INTEGRATION §7） */

/* ---------- 常量 ---------- */

#define SLP_RATE          16000
#define SLP_CHUNK_SEC     4
#define SLP_CHUNK_SAMPLES (SLP_RATE * SLP_CHUNK_SEC)
#define SLP_CHUNK_BYTES   (SLP_CHUNK_SAMPLES * 2) /* 128000，PSRAM */
#define SLP_FADE_N        384                     /* 24ms 淡入淡出 */

#define SLP_BELL_SEC      1
#define SLP_BELL_SAMPLES  (SLP_RATE * SLP_BELL_SEC)
#define SLP_BELL_BYTES    (SLP_BELL_SAMPLES * 2)  /* 32000 */

/* 三档音量 -> 增益百分数（提交时缩放） */
static const uint32_t VOL_GAIN[SLP_VOL_LEVELS] = {45, 70, 100};

/* 响铃渐进音量：第 1/2/3 循环各 3 声，之后保持满档 */
#define SLP_RING_GAIN_N   3
static const uint32_t RING_GAIN[SLP_RING_GAIN_N] = {35, 65, 100};

#define SLP_RING_PERIOD_MS 2200  /* 响铃间隔 */
#define SLP_RAMP_S         600   /* 渐亮窗口 10 分钟 */
#define SLP_ALARM_TICK_MS  100   /* 闹钟秒差检查周期（抓 diff==0 的实时秒沿） */
#define SLP_SNOOZE_S       300   /* 贪睡间隔：再睡 5 分钟后重进渐亮 */
#define SLP_FADEOUT_S      180   /* 白噪音渐弱收尾窗口：睡前模式剩 3 分钟起落音量 */

/* KV 键 */
#define KV_SLP_ALARM_EN  "slp_alarm_en"
#define KV_SLP_ALARM_H   "slp_alarm_h"
#define KV_SLP_ALARM_M   "slp_alarm_m"
#define KV_SLP_TZ        "slp_tz"
#define KV_SLP_VOL       "slp_vol"
#define KV_SLP_NOISE     "slp_noise"
#define KV_SLP_SESS      "slp_sess_start" /* 睡前会话起点（UTC posix，仅留痕） */

/* 默认时区：北京东八区（INTEGRATION.md 说明可换 weather_client 的 utc_off_sec） */
#define SLP_DEFAULT_TZ   28800

/* ---------- 256 点正弦表（幅值 10000，pomo.c 同款，留 Flash） ---------- */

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

/* ---------- 白噪音合成状态（仅工作线程访问） ---------- */

static uint32_t s_rng;                    /* LCG，只用高位段 */

static int32_t s_rain_a, s_rain_b;        /* 雨幕两级低通状态 */
#define RAIN_DROP_MAX 5
typedef struct {
    int32_t left;   /* 剩余样本数（<=0 空槽） */
    uint32_t ph;    /* 相位累加器 */
    uint32_t step;  /* 相位步进 */
    int32_t env;    /* 包络幅值 */
} RAIN_DROP_T;
static RAIN_DROP_T s_drops[RAIN_DROP_MAX];

static int32_t s_fan_a, s_fan_b;          /* 风扇带通两级低通状态 */
static uint32_t s_fan_ph;                 /* 15Hz 叶片调制相位 */

/* 渐亮/响铃节奏（仅工作线程访问） */
static int32_t s_ramp0 = 0;              /* 渐亮起点亮度 */
static uint32_t s_ramp_elapsed = 0;      /* 渐亮已进行秒数 */
static uint32_t s_next_ring_ms = 0;      /* 下一声响铃时刻（ms 时间戳） */
static uint32_t s_ring_done = 0;         /* 本次响铃已提交声数（渐进音量分档） */

/* ---------- 缓冲 ---------- */

static uint8_t *s_chunk = NULL;           /* 128000B 噪音块，PSRAM（页面级生命周期） */
static uint8_t *s_bell = NULL;            /* 32000B 闹钟铃母版，PSRAM（常驻） */
static uint8_t *s_bell_scr = NULL;        /* 32000B 铃缩放暂存，PSRAM（常驻） */

/* ---------- 共享状态（快照锁保护） ---------- */

static MUTEX_HANDLE s_lock = NULL;
static volatile SLP_ST_E s_st = SLP_ST_IDLE;
static volatile bool s_noise_wanted = false;
static volatile bool s_noise_blocked = false;
/* 噪音块已在音频通道上（feed 提交成功置位；__noise_halt / yield 消化清位）。
 * 跨线程只读查询 sleepbox_noise_playing() 用：PLAYING 不区分谁在播，
 * kitchen/pomo 铃与备忘录回放靠它判定"占通道的是不是背景噪音" */
static volatile bool s_noise_out = false;
static volatile SLP_NOISE_TYPE_E s_noise_type = SLP_NOISE_RAIN;
static volatile uint8_t s_vol = 1;
static volatile uint32_t s_sleep_remain_s = 0;
static volatile bool s_alarm_en = false;
static volatile uint8_t s_alarm_h = 7;
static volatile uint8_t s_alarm_m = 30;
static volatile int32_t s_alarm_diff = -1;   /* 距响铃秒数（tick 写，UI 读） */
static bool s_time_ok = false;               /* tick 写，UI 读（1Hz 低频，读半拍无害） */
static int32_t s_tz_off = SLP_DEFAULT_TZ;

/* 闹钟布防：触发一次后撤防，diff 回到 >600（远离）或设置变更时重新布防，
 * 防"响铃停止后 diff 仍在 [-600,600] 窗口内再次触发" */
static bool s_armed = true;

/* 贪睡（床头闭环）：s_snooze_on 快照读（volatile 字节读原子），target 仅工作
 * 线程访问（__tick 与请求消化同线程，无竞争） */
static volatile bool s_snooze_on = false;
static int32_t s_snooze_target_s = -1;   /* 贪睡目标本地当日秒（now+300 折回当日） */

/* 睡前会话时长（床头闭环）：起点 = 睡前模式真正启动的消化时刻（posix，KV
 * 留痕）；active=true 表示"会话在跑且未到停点"，三个停点（响铃停止/手动
 * 结束/自然到点）结算一次。结果给"起床啦"弹层显示（诚实口径：白噪音时长） */
static volatile bool s_sess_active = false;
static volatile bool s_sess_valid = false;
static volatile uint32_t s_sess_min = 0;
static int64_t s_sess_start = 0;         /* 起点 UTC posix（0=无；仅工作线程写） */

/* ---------- 请求标志（UI 单写，线程单读消化，volatile 字节写原子） ---------- */

static volatile bool s_req_noise_start = false;
static volatile SLP_NOISE_TYPE_E s_req_noise_start_v = SLP_NOISE_RAIN;
static volatile bool s_req_noise_stop = false;
static volatile bool s_req_noise_yield = false; /* 外部让路（铃/回放抢占）：只断续播不调 stop */
static volatile bool s_req_type = false;
static volatile SLP_NOISE_TYPE_E s_req_type_v = SLP_NOISE_RAIN;
static volatile bool s_req_vol = false;
static volatile uint8_t s_req_vol_v = 0;
static volatile bool s_req_sleep_start = false;
static volatile uint32_t s_req_sleep_min = 30;
static volatile bool s_req_sleep_cont = false;
static volatile bool s_req_sleep_end = false;
static volatile bool s_req_alarm_stop = false;
static volatile bool s_req_alarm_snooze = false; /* 贪睡（RING 态受理：停铃重进 RAMP） */

static THREAD_HANDLE s_thrd = NULL;
static volatile bool s_inited = false;

/* ---------- 小工具 ---------- */

static int32_t __clamp16(int32_t v)
{
    if (v > 32767) {
        return 32767;
    }
    if (v < -32768) {
        return -32768;
    }
    return v;
}

/* ---------- KV（ui_power.c 同款 u32 风格） ---------- */

static void __kv_get_u32(const char *key, int32_t *out, int32_t def)
{
    uint8_t *val = NULL;
    size_t len = 0;
    int32_t v;

    if (0 != tal_kv_get(key, &val, &len) || NULL == val || 0 == len) {
        if (NULL != val) {
            tal_kv_free(val);
        }
        *out = def;
        return;
    }
    /* llm_client __kv_str 惯例：限长拷贝补 NUL 再解析，val 用完即 free */
    char num[16];
    size_t n = (len < sizeof(num) - 1) ? len : (sizeof(num) - 1);

    memcpy(num, val, n);
    num[n] = '\0';
    tal_kv_free(val);

    v = (int32_t)strtol(num, NULL, 10);
    *out = v;
}

static void __kv_save_u32(const char *key, int32_t v)
{
    char buf[12];

    snprintf(buf, sizeof(buf), "%d", (int)v);
    if (0 != tal_kv_set(key, (const uint8_t *)buf, strlen(buf))) {
        PR_ERR("SLP kv save failed: %s", key);
    }
}

static void __cfg_load(void)
{
    int32_t v = 0;

    __kv_get_u32(KV_SLP_ALARM_EN, &v, 0);
    s_alarm_en = (0 != v);
    __kv_get_u32(KV_SLP_ALARM_H, &v, 7);
    s_alarm_h = (v >= 0 && v <= 23) ? (uint8_t)v : 7;
    __kv_get_u32(KV_SLP_ALARM_M, &v, 30);
    s_alarm_m = (v >= 0 && v <= 59) ? (uint8_t)v : 30;
    __kv_get_u32(KV_SLP_TZ, &v, SLP_DEFAULT_TZ);
    /* 只接受 ±14h 内的合理偏移 */
    s_tz_off = (v > -50400 && v < 50400) ? v : SLP_DEFAULT_TZ;
    __kv_get_u32(KV_SLP_VOL, &v, 1);
    s_vol = (v >= 0 && v < SLP_VOL_LEVELS) ? (uint8_t)v : 1;
    __kv_get_u32(KV_SLP_NOISE, &v, 0);
    s_noise_type = (SLP_NOISE_RAIN == v || SLP_NOISE_FAN == v) ? (SLP_NOISE_TYPE_E)v : SLP_NOISE_RAIN;

    PR_NOTICE("SLP cfg: alarm=%02d:%02d en=%d tz=%d vol=%d noise=%d",
              (int)s_alarm_h, (int)s_alarm_m, s_alarm_en ? 1 : 0, (int)s_tz_off,
              (int)s_vol, (int)s_noise_type);
}

/* ---------- 白噪音合成（全整数，逐样本；仅工作线程调用） ---------- */

static int32_t __wgn(void)
{
    s_rng = s_rng * 1103515245u + 12345u;
    return (int32_t)(s_rng >> 17) - 16384; /* -16384..16383，高位段（低位周期短） */
}

/**
 * @brief 一样本雨声：雨幕底噪（两级低通）+ 并发雨滴（衰减正弦爆点）
 */
static int32_t __rain_sample(void)
{
    int32_t w = __wgn();
    int32_t sum;

    /* 截止频率按实际系数写（审查修复）：单极点低通 fc ≈ fs·α/(2π·1024) ≈
     * 2.5·α Hz @16k。α=190 → ~473Hz，α=90 → ~224Hz——雨幕实际频带比初版
     * 注释（2.2k/1kHz）低一个多倍频程，听感偏闷。按"如实原则"改注释不改
     * 系数（白噪滤波听感无对错参照，用户难感知偏差；想提亮雨幕把 190 调
     * 到 ~450 即回 ~1.1kHz，留作调参注记） */
    s_rain_a += (w - s_rain_a) * 190 / 1024;     /* 低通1，截止 ~470Hz */
    s_rain_b += (s_rain_a - s_rain_b) * 90 / 1024; /* 低通2，~224Hz，雨幕"沙沙" */
    sum = s_rain_b * 9 / 8;

    for (int i = 0; i < RAIN_DROP_MAX; i++) {
        RAIN_DROP_T *d = &s_drops[i];

        if (d->left <= 0) {
            /* 泊松触发，每槽独立抽判（审查修复：旧版所有空槽共用同一样本，
             * 判定同过同拒 → 同拍全触发成簇，实测 ~30 滴/s 聚束；独立抽判
             * 后恢复泊松均匀）。单槽 p = 6/65536 → ~1.46 滴/s，5 槽合计
             * ~7.3 滴/s（设计值；忙槽不抽判的率损失 <2%，忽略）。
             * 判定与滴参数用同一次推进的高位段（bit16+，低位周期短） */
            s_rng = s_rng * 1103515245u + 12345u;
            if ((int32_t)(s_rng >> 16) >= 6) {
                continue;
            }
            /* 判定与参数必须分开抽：判定通过的样本被压在小值域
             * （s_rng < 393216 ⇒ >>18/>>20/>>23 全是常量位），若直接取参数
             * 则每滴波形完全相同（left≈90、step 恒 1.6kHz、env 恒 5200），
             * 随机性完全丧失——复审抓到的"参数压扁"。通过后再独立推进一次
             * 取参数，参数域才是均匀分布 */
            s_rng = s_rng * 1103515245u + 12345u;
            d->left = 90 + (int32_t)((s_rng >> 16) & 0x1FF);            /* 5.6~37ms */
            d->ph = 0;
            d->step = (1600u + ((s_rng >> 18) & 0x7FF)) * 4096u / 1000u; /* 1.6~3.6kHz */
            /* LCG 是 32 位，>>23 只剩 9 个高位——掩码如实写 0x1FF
             * （范围 5200~5711；旧版掩 0x7FF 是无效位，注释虚标 11 位） */
            d->env = 5200 + (int32_t)((s_rng >> 23) & 0x1FF);
        }

        d->env = d->env * 232 / 256; /* 指数衰减 ~1.3dB/样本，滴尾自然消失 */
        d->ph += d->step;
        sum += (int32_t)__sin_lut[(d->ph >> 8) & 0xFF] * d->env / 10000;
        d->left--;
    }

    return sum;
}

/**
 * @brief 一样本风扇声：带通白噪（实际 ~65~373Hz）+ 15Hz 叶片幅度调制
 */
static int32_t __fan_sample(void)
{
    int32_t w = __wgn();
    int32_t band;
    int32_t mod;

    /* 截止按实际系数（审查修复，同 __rain_sample 的换算）：α=150 → ~373Hz、
     * α=26 → ~65Hz——带通比初版注释（360Hz~1.7kHz）低一个多倍频程，听感
     * 更低沉但"风机感"仍在；按"如实原则"只改注释。要回原设计频带把两
     * 系数各乘 ~4.6（150→690、26→120） */
    s_fan_a += (w - s_fan_a) * 150 / 1024;       /* 低通 ~373Hz */
    s_fan_b += (s_fan_a - s_fan_b) * 26 / 1024;  /* 低通 ~65Hz */
    band = s_fan_a - s_fan_b;                    /* 带通差 */

    s_fan_ph += 61; /* 15Hz：step = 15 * 4096 / 1000 */
    mod = 8192 + (int32_t)__sin_lut[(s_fan_ph >> 8) & 0xFF] * 1000 / 10000; /* 1.0 ± 0.12 */

    return band * mod / 8192;
}

/**
 * @brief 生成一块"原始幅度"噪音 PCM（滤波器/雨滴/相位状态跨块延续）
 */
static void __noise_fill(SLP_NOISE_TYPE_E type)
{
    int16_t *pcm = (int16_t *)s_chunk;

    for (uint32_t i = 0; i < SLP_CHUNK_SAMPLES; i++) {
        int32_t s = (SLP_NOISE_FAN == type) ? __fan_sample() : __rain_sample();

        pcm[i] = (int16_t)__clamp16(s);
    }
}

/**
 * @brief 提交前处理：音量档缩放 + 头尾 24ms 淡入淡出（防爆音/掩送播间隙），
 *        int32 中间量 + 16bit 钳制
 *
 * gain0 -> gain1 块内线性插值（床头闭环渐弱收尾）：固定音量传同值走原路径
 * （无逐样本除法），渐弱时逐样本从 gain0 滑到 gain1，与下一块头增益连续，
 * 听感为 100ms 级平滑落音量。溢出安全：gain 定点 16.16 递推（步进预计算，
 * 循环内无除法），gain<=100，pcm*gain*fade <= 32767*100*256 < 2^31。
 */
static void __chunk_finish(uint32_t gain0_pct, uint32_t gain1_pct)
{
    int16_t *pcm = (int16_t *)s_chunk;

    if (gain0_pct == gain1_pct) {
        for (uint32_t i = 0; i < SLP_CHUNK_SAMPLES; i++) {
            uint32_t fade = 256;

            if (i < SLP_FADE_N) {
                fade = i * 256 / SLP_FADE_N;
            } else if (i + SLP_FADE_N > SLP_CHUNK_SAMPLES) {
                fade = (SLP_CHUNK_SAMPLES - i) * 256 / SLP_FADE_N;
            }
            pcm[i] = (int16_t)__clamp16((int32_t)pcm[i] * (int32_t)gain0_pct * (int32_t)fade / (100 * 256));
        }
        return;
    }

    /* 插值路径：g_fx 单位 1/65536 gain，步进 = (g1-g0)<<16/(N-1) 预计算；
     * 末样本累计舍入 <1%（无感），gain 上限 100 与单参路径同钳制域 */
    {
        int32_t step = ((int32_t)gain1_pct - (int32_t)gain0_pct) * 65536 /
                       (int32_t)(SLP_CHUNK_SAMPLES - 1);
        int32_t g_fx = (int32_t)gain0_pct * 65536;

        for (uint32_t i = 0; i < SLP_CHUNK_SAMPLES; i++) {
            uint32_t fade = 256;
            uint32_t gain = (uint32_t)(g_fx >> 16);

            if (i < SLP_FADE_N) {
                fade = i * 256 / SLP_FADE_N;
            } else if (i + SLP_FADE_N > SLP_CHUNK_SAMPLES) {
                fade = (SLP_CHUNK_SAMPLES - i) * 256 / SLP_FADE_N;
            }
            pcm[i] = (int16_t)__clamp16((int32_t)pcm[i] * (int32_t)gain * (int32_t)fade / (100 * 256));
            g_fx += step;
        }
    }
}

/* ---------- 闹钟铃 ---------- */

/**
 * @brief 开机合成 1s 双音铃母版（满幅）：E6(1318Hz) 0.22s + 隙 + B5(988Hz) 0.22s
 *        + 静音尾。12ms 起音防爆音；提交时按渐进档缩放。
 */
static void __bell_build(void)
{
    uint32_t ph = 0;

    s_bell = (uint8_t *)tal_psram_malloc(SLP_BELL_BYTES);
    s_bell_scr = (uint8_t *)tal_psram_malloc(SLP_BELL_BYTES);
    if (NULL == s_bell || NULL == s_bell_scr) {
        PR_ERR("SLP bell malloc failed (alarm silent, ramp only)");
        if (NULL != s_bell) {
            tal_psram_free(s_bell);
            s_bell = NULL;
        }
        if (NULL != s_bell_scr) {
            tal_psram_free(s_bell_scr);
            s_bell_scr = NULL;
        }
        return;
    }

    for (int i = 0; i < (int)SLP_BELL_SAMPLES; i++) {
        int f = 0;
        int k = 0;
        int dur = 1;
        int32_t s = 0;

        if (i < 3520) {                              /* 0 ~ 0.22s：E6 */
            f = 1318;
            k = i;
            dur = 3520;
        } else if (i >= 4000 && i < 7520) {          /* 0.25 ~ 0.47s：B5 */
            f = 988;
            k = i - 4000;
            dur = 3520;
        }

        if (0 != f) {
            int env = 10000 - 8300 * k / dur;        /* 10000 -> 1700 线性衰减 */

            if (k < 192) {
                env = env * k / 192;                 /* 12ms 起音防爆音 */
            }
            ph += (uint32_t)(f * 4096 / 1000);
            s = (int32_t)__sin_lut[(ph >> 8) & 0xFF] * env / 10000;
        }

        s_bell[2 * i] = (uint8_t)(s & 0xFF);
        s_bell[2 * i + 1] = (uint8_t)((s >> 8) & 0xFF);
    }

    PR_NOTICE("SLP bell built %d bytes", (int)SLP_BELL_BYTES);
}

/**
 * @brief 响一声（渐进音量）：经统一音频仲裁提交（ARB_PRIO_ALARM，最高优先级）。
 *        - 白噪音/响铃/媒体等更低优先级在播 → 仲裁器抢占并通知原 owner；
 *        - 录音/未落盘录音在播 → BUSY，节奏点重试。
 *        恢复靠 RING 态每 2.2s 一声的节拍（被停后自然重响），不在仲裁器里。
 * @return true 本声已提交；false 音频忙（节奏点重试）
 */
static bool __ring_submit(uint32_t gain_pct)
{
    const int16_t *src = (const int16_t *)s_bell;
    int16_t *dst = (int16_t *)s_bell_scr;
    int rt;

    if (NULL == s_bell || NULL == s_bell_scr || !audio_app_ready()) {
        return false;
    }

    /* 渐进音量：母版按本档 gain 缩放到暂存缓冲（sleepbox 侧自带三档，故传
     * gain=100 给仲裁器，缩放已在此完成） */
    for (uint32_t i = 0; i < SLP_BELL_SAMPLES; i++) {
        dst[i] = (int16_t)__clamp16((int32_t)src[i] * (int32_t)gain_pct / 100);
    }

    rt = arb_request(ARB_SRC_ALARM, ARB_PRIO_ALARM, (const uint8_t *)s_bell_scr, SLP_BELL_BYTES, 100,
                     NULL, NULL);
    if (ARB_OK != rt) {
        return false; /* 录音/等权在播：下拍重试即可 */
    }
    return true;
}

/* ---------- 停白噪音（线程内） ---------- */

static void __noise_halt(void)
{
    /* 只停"白噪音自己"占着的喇叭（仲裁器按 owner 精确释放，不误杀铃/闹钟） */
    arb_release(ARB_SRC_NOISE);
    s_noise_wanted = false;
    s_noise_blocked = false;
    s_noise_out = false;
}

/* ---------- 闹钟调度 ---------- */

/**
 * @brief 本地当日秒数（UTC + 时区偏移），未同步返回 -1
 */
static int32_t __local_day_s(void)
{
    TIME_T posix = tal_time_get_posix();

    /* 时间有效性：与 pomo __day_key 同判据（无 RTC 电池，开机为 1970） */
    {
        POSIX_TM_S tm;

        memset(&tm, 0, sizeof(tm));
        if (NULL == tal_time_gmtime_r(&posix, &tm) || tm.tm_year + 1900 < 2024) {
            return -1;
        }
    }
    int64_t t = (int64_t)posix + (int64_t)s_tz_off;

    return (int32_t)(t % 86400); /* 对过时后 posix > 2024 年，t 恒正，取模安全 */
}

/* UTC posix 有效性（同上判据，睡前会话起点/结算用）：未对时返回 false */
static bool __posix_ok(TIME_T t)
{
    POSIX_TM_S tm;

    return (NULL != tal_time_gmtime_r(&t, &tm) && tm.tm_year + 1900 >= 2024);
}

static void __goto_ring(void)
{
    /* 闹钟优先：白噪音从响铃起永久停止（醒来不再需要助眠声） */
    __noise_halt();

    /* 贪睡链到此为止：本次响铃（首响或贪睡到点）恢复原闹钟语义，下次贪睡
     * 由 RING 态的请求重新布目标 */
    s_snooze_on = false;
    s_snooze_target_s = -1;

    s_ring_done = 0;
    s_next_ring_ms = 0; /* 立即响第一声 */
    s_st = SLP_ST_ALARM_RING;
    s_armed = false; /* 撤防：响铃期间/停止后不再重复触发，diff>600 再布防 */
    /* 波 1：全局事件（v0.12 的 ui_app 心跳 sleepbox 专用弹回钩子迁入通用
     * 机制）。__goto_ring 是 RAMP→RING 翻转沿、仅工作线程状态机单点调用，
     * 响铃期不重复 post；心跳侧消费时亮屏 + 弹回睡眠页。此时 RING 态的
     * active 豁免（sleepbox_power_busy）已由心跳 __wake 拉满亮度，与事件
     * 亮屏语义一致，渐亮期（hold 豁免）不 post 不受影响 */
    ui_notify_post(UI_NOTIFY_ALARM, "闹钟到点", UI_APP_ID_SLEEP);
    PR_NOTICE("SLP alarm ring (progressive volume)");
}

/* ---------- 睡前会话结算（线程内，床头闭环） ---------- */

/**
 * @brief 结算"白噪音开了多久"：起点（睡前模式启动）到本刻，posix 差跨午夜
 *        天然正确。三个停点调用：响铃被停 / 手动结束 / 自然到点。
 *
 * 诚实口径：这是"白噪音开了多久"不是生理睡眠（弹层文案照此写）；会话早已
 * 自然结束（active=false）时保留上次结果——响铃停止不重算拉长；时间未同步
 * /无起点/时钟回拨不出数（valid=false，弹层不显示该行）。
 * KV slp_sess_start 仅留痕（断电可查），跨重启会话不恢复：重启后内存
 * active=false，断电段不会被算进任何一次时长。
 */
static void __sess_close(void)
{
    TIME_T now;

    if (!s_sess_active) {
        return;
    }
    s_sess_active = false;

    now = tal_time_get_posix();
    if (!__posix_ok(now) || s_sess_start <= 0 || (int64_t)now < s_sess_start) {
        return; /* 时钟异常：本次不出数（起点留到下会话覆盖） */
    }
    s_sess_min = (uint32_t)(((int64_t)now - s_sess_start) / 60);
    if (s_sess_min == 0 || s_sess_min > 24u * 60u) {
        /* 合理性钳制（P2-1）：未对时/时钟回拨/跨午夜错值会得到 0 或超大分钟，
         * 视为无效——诚实口径"未对时/无会话不显示"，不显示异常数字（弹层按
         * sess_valid=false 隐藏时长行）。valid 保持 false 不置位 */
        s_sess_valid = false;
        PR_NOTICE("SLP session duration out of range (%u min), hidden", (unsigned)s_sess_min);
        return;
    }
    s_sess_valid = true;
    PR_NOTICE("SLP session closed: %u min", (unsigned)s_sess_min);
}

/* ---------- 状态机 tick（仅工作线程） ---------- */

static void __tick_1s(void)
{
    /* 睡前模式倒计时：只在 SLP_ST_SLEEP 推进（RAMP 接管期间冻结，闹钟优先） */
    if (SLP_ST_SLEEP == s_st) {
        if (s_sleep_remain_s > 0) {
            s_sleep_remain_s--;
        }
        if (0 == s_sleep_remain_s) {
            /* 自然到点：停音、保持息屏（request_off），不亮屏。
             * 渐弱已在前 3 分钟把音量落到 0（见 __noise_feed），此处无声收尾 */
            __noise_halt();
            ui_power_request_off();
            s_st = SLP_ST_IDLE;
            __sess_close(); /* 床头闭环：自然睡满也算一次会话时长 */
            PR_NOTICE("SLP sleep session done, screen kept off");
        }
    }

    /* 渐亮步进（1Hz，100 档阶梯；底层 PWM 连续，档位=整型百分数） */
    if (SLP_ST_ALARM_RAMP == s_st) {
        s_ramp_elapsed++;
        if (s_ramp_elapsed > SLP_RAMP_S) {
            s_ramp_elapsed = SLP_RAMP_S;
        }
        /* 起点亮度 -> 100% 线性爬升；棘轮：触摸唤醒拉到 100 后不再回落 */
        {
            int32_t v = s_ramp0 + (100 - s_ramp0) * (int32_t)s_ramp_elapsed / SLP_RAMP_S;
            int32_t cur = (int32_t)ui_power_brightness();

            if (cur > v) {
                v = cur;
            }
            if (v < 0) {
                v = 0;
            }
            if (v > 100) {
                v = 100;
            }
            ui_power_set_bright_ext((uint8_t)v);
        }
    }
}

static void __tick(uint32_t now)
{
    /* 每 100ms 检查闹钟秒差：抓 diff==0 的实时秒沿（1s 分频有漂移，不能只查整秒） */
    if (SLP_ST_ALARM_RING != s_st) {
        int32_t local_s = __local_day_s();
        int32_t alarm_s = (int32_t)s_alarm_h * 3600 + (int32_t)s_alarm_m * 60;
        int32_t diff;

        s_time_ok = (local_s >= 0);
        if (local_s < 0 || !s_alarm_en) {
            diff = -1;
        } else {
            /* 贪睡中（床头闭环）：响铃目标临时改写为贪睡点——diff 回 300 内
             * 自动走既有渐亮入口/到点 __goto_ring/负窗撤防全套调度，原闹钟
             * 时间被顶替到 __goto_ring 清贪睡为止 */
            int32_t eff_s = s_snooze_on ? s_snooze_target_s : alarm_s;

            diff = eff_s - local_s;
            if (diff < 0) {
                diff += 86400;
            }
            /* diff 落在 [-600, -1]：刚过响铃点（本应触发但被错过）折算成负窗口。
             * 注意 diff 加了 86400 修正，这里把"刚刚过去"还原出来 */
            if (diff > 86400 - SLP_RAMP_S) {
                diff -= 86400; /* [80400, 86400) -> [-600, 0)：已过点 10 分钟内 */
            }
        }

        tal_mutex_lock(s_lock);
        s_alarm_diff = diff;
        tal_mutex_unlock(s_lock);

        /* 布防恢复：远离响铃点 10 分钟以上重新布防 */
        if (diff > SLP_RAMP_S) {
            s_armed = true;
        }

        /* RAMP 中途失效退出：闹钟被关/时间改到 10 分钟外/时间失同步。
         * 没有这条路径 RAMP 会卡死（渐亮到顶却永不 RING）。亮度交还状态机：
         * hold 豁免期 ui_power tick 不写亮度，这里由本模块显式按状态机当前
         * 态恢复名义亮度（清 OFF 态残留微亮；渐亮中触摸过则此处即 100） */
        if (SLP_ST_ALARM_RAMP == s_st &&
            (!s_time_ok || !s_alarm_en || diff > (int32_t)SLP_RAMP_S ||
             diff < -(int32_t)SLP_RAMP_S)) {
            s_st = SLP_ST_IDLE;
            ui_power_set_bright_ext(ui_power_state_bright());
            PR_NOTICE("SLP ramp abort (alarm changed or unsynced)");
        }

        if (s_time_ok && s_alarm_en && s_armed) {
            if (diff <= 0 && diff >= -(int32_t)SLP_RAMP_S) {
                /* 已过响铃点 10 分钟内：直接响（错过秒沿的迟到触发，开机恰逢
                 * 其时也走这里，见 SELF_REVIEW §闹钟） */
                __goto_ring();
            } else if (diff > 0 && diff <= (int32_t)SLP_RAMP_S &&
                       (SLP_ST_IDLE == s_st || SLP_ST_SLEEP == s_st)) {
                /* 渐亮入口（布防保持到 goto_ring 才撤：RAMP 期间 diff<=0 的
                 * RING 转换仍要放行）。起点 = 当前亮度（息屏 0 / 正常亮屏
                 * 100 时视觉无变化，闹钟照常）；棘轮保证不回落 */
                s_ramp0 = (int32_t)ui_power_brightness();
                s_ramp_elapsed = 0;
                s_st = SLP_ST_ALARM_RAMP;
                PR_NOTICE("SLP alarm ramp start, from %d%%", (int)s_ramp0);
            }
        }
    }

    /* 响铃节奏：每 2.2s 一声；每 3 声升一档（35% -> 65% -> 100%，之后满档） */
    if (SLP_ST_ALARM_RING == s_st) {
        if ((int32_t)(now - s_next_ring_ms) >= 0) {
            uint32_t idx = (s_ring_done / 3);
            uint32_t gain = (idx < SLP_RING_GAIN_N) ? RING_GAIN[idx] : RING_GAIN[SLP_RING_GAIN_N - 1];

            if (__ring_submit(gain)) {
                s_ring_done++;
            }
            s_next_ring_ms = now + SLP_RING_PERIOD_MS;
        }
    }
}

/* ---------- 噪音送播（仅工作线程，100ms 拍） ---------- */

/**
 * @brief 白噪音被更高优先级抢占的回调（在 AUDIO 播放线程调用）
 *
 * 只置"让路请求"标志（与 sleepbox_noise_yield 完全同款），由本模块 100ms
 * 节拍线程下一拍消化：s_noise_wanted=false，不自动恢复。不在回调里碰
 * 线程私有状态，避免跨线程竞态。
 */
static void __noise_preempted_cb(uint8_t src, ARB_WHY_E why, void *ud)
{
    (void)src;
    (void)ud;
    if (ARB_WHY_PREEMPTED == why) {
        s_req_noise_yield = true;
    }
}

static void __noise_feed(void)
{
    AUDIO_APP_STATE_E st;

    if (!s_noise_wanted || NULL == s_chunk) {
        s_noise_blocked = false;
        return;
    }

    st = audio_app_state();
    if (AUDIO_APP_PLAYING == st) {
        s_noise_blocked = false;
        return; /* 上一块还在播（不替换自己：4s 块要播完再续下一块） */
    }
    if (AUDIO_APP_RECORDING == st || audio_app_rec_pending()) {
        /* 被录音抢走，或缓冲里有未落盘录音（保存前白噪音持续让路）：
         * 暂停等待，不抢占不覆盖 */
        s_noise_blocked = true;
        return;
    }

    /* 现场生成原始幅度 -> 音量缩放+淡入淡出 -> 提交（同步 memcpy，返回即可再填） */
    __noise_fill(s_noise_type);
    {
        /* 渐弱收尾（床头闭环）：睡前模式剩 3 分钟起按剩余时间线性落 0——
         * g0=本块起点增益、g1=块尾（4s 后的剩余），块内逐样本插值 + 块间
         * 无缝衔接，100ms 拍级听感平滑；到点（remain==0）时已无声再 halt。
         * 手动停（noise_stop/sleep_end）与闹钟打断（__goto_ring）走
         * __noise_halt 立即停，不渐弱 */
        uint32_t base = VOL_GAIN[s_vol];
        uint32_t g0 = base;
        uint32_t g1 = base;

        if (SLP_ST_SLEEP == s_st && s_sleep_remain_s < SLP_FADEOUT_S) {
            uint32_t r = s_sleep_remain_s;

            g0 = base * r / SLP_FADEOUT_S;
            g1 = (r > SLP_CHUNK_SEC) ? base * (r - SLP_CHUNK_SEC) / SLP_FADEOUT_S : 0;
        }
        __chunk_finish(g0, g1);
    }

    /* 白噪音经仲裁提交（最低优先级 ARB_PRIO_NOISE）：永远给铃/闹钟/媒体让路。
     * 被更高优先级抢占时 on_done(PREEMPTED) 置让路请求，节拍线程下一拍消化
     * （与原 sleepbox_noise_yield 语义一致：不自动恢复）。 */
    if (ARB_OK != arb_request(ARB_SRC_NOISE, ARB_PRIO_NOISE, s_chunk, SLP_CHUNK_BYTES, 100,
                              __noise_preempted_cb, NULL)) {
        return; /* 竞态窗口：下一拍重试 */
    }
    s_noise_blocked = false;
    s_noise_out = true; /* 提交成功：通道归噪音，直到 halt / 外部 yield / 被抢占 */
}

/* ---------- 常驻线程 ---------- */

static void __slp_thread(void *arg)
{
    uint32_t sec_div = 0;

    (void)arg;

    /* 铁律：绝不 return（本 SDK 线程返回即僵尸），100ms 一拍常驻 */
    while (1) {
        uint32_t now = (uint32_t)tal_system_get_millisecond();

        /* 消化请求（单写者 UI / 单读者线程） */
        if (s_req_noise_start) {
            s_req_noise_start = false;
            if (SLP_ST_ALARM_RING != s_st) {
                s_noise_type = s_req_noise_start_v;
                s_noise_blocked = false;
                s_noise_wanted = true; /* IDLE 挂白噪音 / SLEEP、RAMP 中续用，不改状态机 */
            }
        }
        if (s_req_noise_stop) {
            s_req_noise_stop = false;
            __noise_halt();
        }
        if (s_req_noise_yield) {
            s_req_noise_yield = false;
            /* 外部让路（kitchen/pomo 铃、备忘录回放，wave3b 真机修复 §1/§5）：
             * 调用方已同步 stop_play 并紧接着提交短音——这里只断续播，
             * 绝不再调 stop_play（会掐掉调用方刚提交的铃/回放）。
             * 噪音停了就不自动恢复，与本模块闹钟 __goto_ring 的 halt 语义一致 */
            s_noise_wanted = false;
            s_noise_blocked = false;
            s_noise_out = false;
        }
        if (s_req_type) {
            s_req_type = false;
            s_noise_type = s_req_type_v;
        }
        if (s_req_vol) {
            s_req_vol = false;
            s_vol = s_req_vol_v;
        }
        if (s_req_sleep_start) {
            s_req_sleep_start = false;
            if (SLP_ST_ALARM_RING != s_st) {
                s_sleep_remain_s = s_req_sleep_min * 60u;
                s_noise_wanted = true; /* 睡前模式必带白噪音 */
                s_noise_blocked = false;
                ui_power_request_off(); /* 立即息屏（ui_power 补丁） */
                s_st = SLP_ST_SLEEP;
                /* 睡前会话起点（床头闭环）：时间可信才记（KV 留痕 + 内存结算
                 * 用）。KV 写放线程侧消化点——UI 置标志早至多 100ms，且 RING
                 * 拒收时不会误记；tal_kv 内部有锁，与其他线程写 KV 并发安全 */
                {
                    TIME_T now = tal_time_get_posix();

                    if (__posix_ok(now)) {
                        s_sess_start = (int64_t)now;
                        s_sess_active = true;
                        s_sess_valid = false; /* 新会话：旧结果作废，停点重算 */
                        __kv_save_u32(KV_SLP_SESS, (int32_t)now);
                    }
                }
                PR_NOTICE("SLP sleep start %u min", (unsigned)s_req_sleep_min);
            }
        }
        if (s_req_sleep_cont) {
            s_req_sleep_cont = false;
            if (SLP_ST_SLEEP == s_st) {
                ui_power_request_off(); /* 继续睡：重新息屏，剩余时间不变 */
            }
        }
        if (s_req_sleep_end) {
            s_req_sleep_end = false;
            if (SLP_ST_SLEEP == s_st || SLP_ST_ALARM_RAMP == s_st) {
                bool was_ramp = (SLP_ST_ALARM_RAMP == s_st);

                __noise_halt();
                s_sleep_remain_s = 0;
                s_st = SLP_ST_IDLE;
                __sess_close(); /* 床头闭环：手动结束结算时长 */
                if (was_ramp) {
                    /* 用户在渐亮中手动结束：亮度交还状态机（同 abort 路径，
                     * 此路径没有触摸事件，tick 还被 hold 按着，必须显式还） */
                    ui_power_set_bright_ext(ui_power_state_bright());
                }
                PR_NOTICE("SLP sleep end by user");
            }
        }
        if (s_req_alarm_stop) {
            s_req_alarm_stop = false;
            if (SLP_ST_ALARM_RING == s_st) {
                arb_release(ARB_SRC_ALARM); /* 只掐本闹钟自己正在响的这一声 */
                s_st = SLP_ST_IDLE;
                s_ring_done = 0;
                __sess_close(); /* 床头闭环："起床"停止结算时长（会话早自然结束
                                 * 则保留原结果，见 __sess_close 注释） */
                PR_NOTICE("SLP alarm stopped");
            }
        }
        if (s_req_alarm_snooze) {
            s_req_alarm_snooze = false;
            if (SLP_ST_ALARM_RING == s_st) {
                int32_t local_s = __local_day_s();

                arb_release(ARB_SRC_ALARM); /* 掐掉正在响的一声（按 owner，不误杀他声） */
                if (local_s < 0) {
                    /* 时间丢失（极端）：退化为普通停止，不贪睡 */
                    s_st = SLP_ST_IDLE;
                    s_ring_done = 0;
                    PR_WARN("SLP snooze fallback to stop (time unsynced)");
                } else {
                    /* 贪睡 = 停铃后重进渐亮：响铃目标改写 now+5min（diff 回 300
                     * 内走既有入口，到点 diff<=0 走 __goto_ring 需要布防）。
                     * 亮度从 0 重新爬——响铃期 active 豁免拉满的 100 先压回 0，
                     * 否则棘轮锁顶、5 分钟渐亮失效；白噪音不恢复（__goto_ring
                     * 已 halt，保持安静到下次渐亮）。
                     * P1：必须先压 0（ui_power_set_bright_ext 立即写 PWM + 置
                     * kill 让在跑动画让位）再置 RAMP，下一拍 __tick_1s 才从
                     * s_ramp0=0 重新起渐亮，与 ui_sleep 点按"再睡 5 分钟"路径
                     * 行为对齐 */
                    s_st = SLP_ST_ALARM_RAMP;
                    s_armed = true;
                    s_snooze_on = true;
                    s_snooze_target_s = local_s + SLP_SNOOZE_S;
                    if (s_snooze_target_s >= 86400) {
                        s_snooze_target_s -= 86400; /* 跨午夜折回当日秒 */
                    }
                    s_ramp0 = 0;
                    s_ramp_elapsed = 0;
                    s_ring_done = 0;
                    s_sleep_remain_s = 0;
                    ui_power_set_bright_ext(0);
                    PR_NOTICE("SLP snooze: re-ramp from 0%%, + %d s", SLP_SNOOZE_S);
                }
            }
        }

        __tick(now);        /* 闹钟调度 + 响铃节奏（100ms） */

        sec_div++;
        if (sec_div >= 10) { /* ~1s：倒计时 + 渐亮步进 */
            sec_div = 0;
            __tick_1s();
        }

        __noise_feed();     /* 白噪音送播 */

        tal_system_sleep(SLP_ALARM_TICK_MS);
    }
}

/* ---------- 对外 ---------- */

int sleepbox_init(void)
{
    THREAD_CFG_T cfg;
    OPERATE_RET rt = OPRT_OK;

    if (s_inited) {
        return OPRT_OK;
    }

    __cfg_load();

    rt = tal_mutex_create_init(&s_lock);
    if (OPRT_OK != rt) {
        return rt;
    }

    __bell_build(); /* 失败降级：闹钟只剩渐亮提示（无声），日志已打 */

    if (NULL == s_lock || NULL == s_bell || NULL == s_bell_scr) {
        PR_ERR("SLP init resource missing");
    }

    s_chunk = (uint8_t *)tal_psram_malloc(SLP_CHUNK_BYTES);
    if (NULL == s_chunk) {
        PR_ERR("SLP noise chunk malloc %d failed (noise disabled)", (int)SLP_CHUNK_BYTES);
    }

    s_rng = (uint32_t)tal_system_get_millisecond() | 1u;

    memset(&cfg, 0, sizeof(cfg));
    cfg.stackDepth = 8 * 1024; /* 项目铁律：8KB + PSRAM 栈（pomo 同款） */
    cfg.priority = THREAD_PRIO_2;
    cfg.thrdname = "sleepbox";
    cfg.psram_mode = 1;

    rt = tal_thread_create_and_start(&s_thrd, NULL, NULL, __slp_thread, NULL, &cfg);
    if (OPRT_OK != rt) {
        if (NULL != s_chunk) {
            tal_psram_free(s_chunk);
            s_chunk = NULL;
        }
        if (NULL != s_bell) {
            tal_psram_free(s_bell);
            s_bell = NULL;
        }
        if (NULL != s_bell_scr) {
            tal_psram_free(s_bell_scr);
            s_bell_scr = NULL;
        }
        tal_mutex_release(s_lock);
        s_lock = NULL;
        return rt;
    }

    /* 息屏豁免（wave2b 注册表 API + wave3b hold 扩展，LVGL 线程注册一次，
     * 幂等由 init 保证；表容量 4 见 INTEGRATION §3.1）：
     * - 渐亮期走 hold：tick 只冻结空闲计时，不 __wake、不写亮度，亮度控制权
     *   在渐亮步进——旧版共用 active 豁免时，豁免分支每拍 __wake 直拉 100%，
     *   10 分钟渐亮被击穿（严重项 1 的根因）；
     * - 响铃期走 active：__wake 拉满亮度并保持——响铃是"必须叫醒人"的场景。
     * 生效窗口由回调分态（hold=RAMP / busy=RING）圈定，等效于"RAMP 期以
     * hold 注册、退出注销"，又避开工作线程动注册表的加锁需求 */
    if (0 != ui_power_exempt_register(sleepbox_power_busy)) {
        PR_WARN("SLP exempt register failed (ring may be dimmed)");
    }
    if (0 != ui_power_exempt_register_hold(sleepbox_power_hold)) {
        PR_WARN("SLP hold register failed (ramp may fight idle-dim)");
    }

    s_inited = true;
    PR_NOTICE("SLP ready: chunk=%s bell=%s", (NULL != s_chunk) ? "ok" : "NA",
              (NULL != s_bell) ? "ok" : "NA");

    return OPRT_OK;
}

void sleepbox_deinit_audio(void)
{
    /* 显式停止钩子（P1-1 后 UI 不再调用）：页面销毁不得改变数据层播放态，
     * 白噪音跨页续播；停止只走 sleepbox_noise_stop / sleep_end / __goto_ring。
     * 只置请求标志，线程下一拍消化（PLAYING 才 stop_play，状态安全）。
     * 128KB 噪音 chunk 不 free：线程永不退出，chunk 归属本模块（进程级），
     * 跨线程 free 常驻线程在用的缓冲正是竞态源——见 sleepbox.h 注释与
     * INTEGRATION §4.3 */
    s_req_noise_stop = true;
}

void sleepbox_noise_start(SLP_NOISE_TYPE_E type)
{
    if (type >= SLP_NOISE_TYPE_N) {
        return;
    }
    s_req_noise_start_v = type;
    s_req_noise_start = true; /* 响铃期线程侧拒收（闹钟优先） */
    __kv_save_u32(KV_SLP_NOISE, (int32_t)type);
}

void sleepbox_noise_stop(void)
{
    s_req_noise_stop = true;
}

bool sleepbox_noise_playing(void)
{
    return s_noise_out && (AUDIO_APP_PLAYING == audio_app_state());
}

void sleepbox_noise_yield(void)
{
    s_req_noise_yield = true;
}

void sleepbox_set_noise_type(SLP_NOISE_TYPE_E type)
{
    if (type >= SLP_NOISE_TYPE_N) {
        return;
    }
    s_req_type_v = type;
    s_req_type = true;
    __kv_save_u32(KV_SLP_NOISE, (int32_t)type);
}

void sleepbox_set_vol(uint8_t level)
{
    if (level >= SLP_VOL_LEVELS) {
        return;
    }
    s_req_vol_v = level;
    s_req_vol = true;
    __kv_save_u32(KV_SLP_VOL, (int32_t)level);
}

void sleepbox_sleep_start(uint32_t minutes)
{
    if (!(30 == minutes || 60 == minutes || 90 == minutes)) {
        minutes = 30;
    }
    s_req_sleep_min = minutes;
    s_req_sleep_start = true;
}

void sleepbox_sleep_continue(void)
{
    s_req_sleep_cont = true;
}

void sleepbox_sleep_end(void)
{
    s_req_sleep_end = true;
}

void sleepbox_set_alarm(uint8_t h, uint8_t m, bool en)
{
    if (h > 23) {
        h = 0;
    }
    if (m > 59) {
        m = 0;
    }

    tal_mutex_lock(s_lock);
    s_alarm_h = h;
    s_alarm_m = m;
    s_alarm_en = en;
    tal_mutex_unlock(s_lock);

    /* 布防加窗下限（审查修复）：设置变更的重新布防只认"未来的闹钟"。新值
     * 落在负窗 [-600,0)（刚过点 10 分钟内）不布防——响铃中/响铃后把时间
     * 改到"几分钟前"不该立即重响，顺延到明天（约 10 分钟后 diff 折回 >600，
     * tick 会自动重新布防）。开机恰逢其时的立即响只发生在 s_armed 初值
     * true 的启动场景，不经此处，迟到触发语义不变 */
    {
        int32_t local_s = __local_day_s();
        int32_t diff = (local_s < 0)
                     ? 1 /* 时间未同步：先布防（触发仍被 s_time_ok 门控） */
                     : (((int32_t)h * 3600 + (int32_t)m * 60) - local_s);

        if (diff < 0) {
            diff += 86400;
        }
        if (diff > 86400 - (int32_t)SLP_RAMP_S) {
            diff -= 86400;
        }
        s_armed = (diff > 0);
    }
    __kv_save_u32(KV_SLP_ALARM_H, (int32_t)h);
    __kv_save_u32(KV_SLP_ALARM_M, (int32_t)m);
    __kv_save_u32(KV_SLP_ALARM_EN, en ? 1 : 0);

    PR_NOTICE("SLP alarm set %02u:%02u en=%d", (unsigned)h, (unsigned)m, en ? 1 : 0);
}

void sleepbox_alarm_stop(void)
{
    s_req_alarm_stop = true;
}

void sleepbox_alarm_snooze(void)
{
    s_req_alarm_snooze = true; /* 仅 RING 态受理（线程侧门控），次数不限 */
}

bool sleepbox_status(SLP_STATUS_T *out)
{
    if (NULL == out || NULL == s_lock) {
        return false;
    }

    memset(out, 0, sizeof(*out));

    tal_mutex_lock(s_lock);
    out->st = s_st;
    out->noise_on = s_noise_wanted;
    out->noise_blocked = s_noise_blocked;
    out->noise_type = s_noise_type;
    out->vol = s_vol;
    out->sleep_remain_s = s_sleep_remain_s;
    out->alarm_en = s_alarm_en;
    out->alarm_h = s_alarm_h;
    out->alarm_m = s_alarm_m;
    out->time_ok = s_time_ok;
    out->alarm_in_s = (s_alarm_diff > 0) ? (uint32_t)s_alarm_diff : 0;
    out->snooze = s_snooze_on;
    out->sess_valid = s_sess_valid;
    out->sess_min = s_sess_min;
    tal_mutex_unlock(s_lock);

    return true;
}

bool sleepbox_power_busy(void)
{
    /* 响铃期 active 豁免：ui_power tick 可 __wake 拉满亮度并挡 DIM/OFF */
    return (SLP_ST_ALARM_RING == s_st);
}

bool sleepbox_power_hold(void)
{
    /* 渐亮期 hold 豁免：ui_power tick 不碰亮度（亮度归 1Hz 渐亮步进） */
    return (SLP_ST_ALARM_RAMP == s_st);
}

bool sleepbox_alarm_ring_active(void)
{
    return (SLP_ST_ALARM_RING == s_st);
}
