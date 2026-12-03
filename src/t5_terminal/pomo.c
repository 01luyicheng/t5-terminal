/**
 * @file pomo.c
 * @brief 番茄钟专注盒核心实现：状态机线程 + 统计 JSON + 铃声合成
 *
 * 铃声方案：开机时用 256 点正弦表在 PSRAM 合成 1 秒双音提示音（C6->G5，
 * 16k/16bit/mono，正好 32000 字节），经 audio_app 的播放线程出声——不占
 * 播放帧缓冲以外的资源，合成失败降级为"静音 + 屏幕闪烁"，专注流程不中断。
 * 依赖集成的 audio_app_play_extern()（见 INTEGRATION.md，仅 ~15 行增量）。
 *
 * 统计方案：/sdcard/t5_term/pomo_stats.json，最多 7 天滚动。写入走
 * "临时文件 + fsync + rename"，断电最多丢最后一次统计，不会留半截 JSON。
 *
 * 线程模型：常驻工作线程 200ms 一拍（while(1)，绝不 return）；UI 线程只置
 * 请求标志；共享状态一把锁，UI 用 pomo_status() 取快照。
 */

#include "pomo.h"
#include "audio_app.h"
#include "sleepbox.h"
#include "ui_notify.h"   /* 波 1：段完成全局事件（事件区 + 亮屏弹回专注页） */
#include "ui_app.h"      /* UI_APP_ID_POMO（弹回目标） */
#include "ui_settings.h" /* v0.12.1：铃声音量三档（结束铃统一缩放入口） */

#include "cJSON.h"
#include "fs_posix_shim.h"

#include <stdio.h>
#include <string.h>

/* audio_app_play_extern / audio_app_rec_pending 已随 v0.10 集成落地到
 * audio_app.h/.c（wip_wave2 INTEGRATION §4 + §4.1 权威版），本文件经顶部
 * #include "audio_app.h" 获取声明，wip 阶段的本地 extern 声明删除，
 * 避免与头文件重复声明。 */

/* ---------- 铃声 ---------- */

/* 256 点正弦表，幅值 10000（int16 内），开机一次性的合成原料，留 Flash */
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
    -7071,  -6895,  -6716,  -6532,  -6344,  -6152,  -5957,  -5758,
    -5556,  -5350,  -5141,  -4929,  -4714,  -4496,  -4276,  -4052,
    -3827,  -3599,  -3369,  -3137,  -2903,  -2667,  -2430,  -2191,
    -1951,  -1710,  -1467,  -1224,   -980,   -736,   -491,   -245,
};

#define BELL_RATE       16000
#define BELL_SAMPLES    16000            /* 1.0 秒 */
#define BELL_BYTES      (BELL_SAMPLES * 2)

static uint8_t *s_bell = NULL;           /* PSRAM，开机合成一次 */

/* ---------- 状态 ---------- */

static MUTEX_HANDLE s_lock = NULL;       /* 保护 s_days 统计数组（非原子结构） */
static volatile POMO_ST_E s_st = POMO_ST_IDLE;
/* 标量状态只由工作线程写、UI 每秒快照读一次：volatile 32 位对齐访问在 M33 上
 * 原子，撕裂缝最坏是一帧内新旧混显，不引入锁（同 ui_vnc 计数器做法） */
static volatile POMO_PHASE_E s_phase = POMO_PHASE_FOCUS;
static volatile uint8_t s_round = 0;     /* 本周期完成的专注轮数 */
static volatile bool s_paused = false;
static volatile uint32_t s_total_s = 0;
static volatile uint32_t s_remain_s = 0; /* 暂停时冻结在这里 */
static uint32_t s_end_ms = 0;            /* 运行中到点时间（仅工作线程访问） */
static uint32_t s_group_ms = 0;          /* 当前铃组起点（仅工作线程访问） */
static uint32_t s_last_ring_ms = 0;      /* 上一声尝试时间（仅工作线程访问） */
static uint8_t s_ring_cnt = 0;           /* 本组已响声数（S4，仅工作线程访问） */
static bool s_stats_dirty = false;       /* 建议7：统计写盘失败未落盘（worker 写/UI 读） */
static volatile bool s_stats_mute = false; /* 建议5：自测探针置位，统计不记账不写盘 */

/* 用户请求标志：UI 线程只写这些字节，工作线程每拍消化（项目惯用的标志交接法） */
static volatile bool s_req_start = false;
static volatile bool s_req_pause = false;
static volatile bool s_req_giveup = false;
static volatile bool s_req_ack = false;

static THREAD_HANDLE s_thrd = NULL;
static volatile bool s_inited = false;

/* ---------- 统计 ---------- */

typedef struct {
    char d[12];   /* 20261128；时间未同步时为 "bootNN" */
    uint32_t ok;
    uint32_t fail;
    uint32_t sec; /* 累计专注秒数 */
} POMO_DAY_T;

#define POMO_DAY_MAX 7

static POMO_DAY_T s_days[POMO_DAY_MAX];
static int s_day_n = 0;

static void __stats_save(void);

#define POMO_STATS_TMP "/sdcard/t5_term/pomo_stats.json.tmp"

/**
 * @brief 当天 key：系统时间已同步用 YYYYMMDD，未同步用开机第 N 天
 *
 * 设备无 RTC 电池，开机 00:00:00（见 FINAL_FORM.md §7.1）；未联网对时前
 * 统计按"开机以来的第 N 天"滚动，联网后自动切真实日期。
 */
static void __day_key(char *out, int len)
{
    TIME_T posix = tal_time_get_posix();
    POSIX_TM_S tm;

    memset(&tm, 0, sizeof(tm));
    if (NULL != tal_time_gmtime_r(&posix, &tm) && tm.tm_year + 1900 >= 2024) {
        snprintf(out, len, "%04d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    } else {
        uint32_t days = (uint32_t)tal_system_get_millisecond() / 86400000u;

        if (days > 99) {
            days = 99;
        }
        snprintf(out, len, "boot%02u", (unsigned)days);
    }
}

static int __day_find(const char *key)
{
    for (int i = 0; i < s_day_n; i++) {
        if (0 == strcmp(s_days[i].d, key)) {
            return i;
        }
    }
    return -1;
}

/**
 * @brief 记一笔：完成（ok）或放弃（fail）。满 7 天淘汰最旧的一天
 */
static void __stats_add(bool ok, uint32_t sec)
{
    char key[12];

    /* 建议5：自测探针（INTEGRATION §7）置 mute 后不记账不写盘，
     * 探针跑完真实统计数据一个字节都不变 */
    if (s_stats_mute) {
        return;
    }

    __day_key(key, sizeof(key));

    /* 数组结构体不是原子量，变更段持锁；写盘的文件 IO 放锁外做 */
    tal_mutex_lock(s_lock);
    {
        int idx = __day_find(key);

        if (idx < 0) {
            if (s_day_n >= POMO_DAY_MAX) {
                /* 挤掉最旧：memmove 前移一位 */
                for (int i = 1; i < s_day_n; i++) {
                    s_days[i - 1] = s_days[i];
                }
                s_day_n--;
            }
            idx = s_day_n++;
            memset(&s_days[idx], 0, sizeof(s_days[idx]));
            snprintf(s_days[idx].d, sizeof(s_days[idx].d), "%s", key);
        }
        if (ok) {
            s_days[idx].ok++;
            s_days[idx].sec += sec;
        } else {
            s_days[idx].fail++;
        }
    }
    tal_mutex_unlock(s_lock);

    __stats_save();
}

/**
 * @brief 手工拼 JSON 写盘：临时文件 + fsync + rename
 *
 * 为什么不用 cJSON 序列化写：结构固定且 <400B，手工拼零分配零失败路径。
 * FATFS 的 rename 目标已存在时会失败，所以先 remove 旧文件再 rename；
 * remove~rename 之间断电的窗口只有毫秒级，最坏丢统计文件（空表重建），
 * 不会出现写了一半的 JSON 被读走。
 */
static void __stats_save(void)
{
    char buf[768];
    int used = 0;
    TUYA_FILE f = NULL;

    used += snprintf(buf + used, sizeof(buf) - used, "{\"v\":1,\"days\":[");
    /* 序列化段持锁：避免与 __stats_add/pomo_status 的并发读写交错 */
    tal_mutex_lock(s_lock);
    for (int i = 0; i < s_day_n && used < (int)sizeof(buf) - 80; i++) {
        used += snprintf(buf + used, sizeof(buf) - used, "%s{\"d\":\"%s\",\"ok\":%u,\"fail\":%u,\"sec\":%u}",
                         (0 == i) ? "" : ",", s_days[i].d, (unsigned)s_days[i].ok,
                         (unsigned)s_days[i].fail, (unsigned)s_days[i].sec);
    }
    tal_mutex_unlock(s_lock);
    used += snprintf(buf + used, sizeof(buf) - used, "]}");

    /* 建议7：写盘失败置 dirty，pomo_status 暴露给 UI，专注页状态行提示
     * "统计未落盘"——否则拔卡期间的轮数丢失完全无感，回卡后数据已不在 */
    f = tal_fopen(POMO_STATS_TMP, "w");
    if (NULL == f) {
        PR_ERR("pomo stats tmp open failed");
        s_stats_dirty = true;
        return;
    }
    if ((int)strlen(buf) != tal_fwrite(buf, (int)strlen(buf), f)) {
        PR_ERR("pomo stats write failed");
        tal_fclose(f);
        s_stats_dirty = true;
        return;
    }
    tal_fsync(f);
    tal_fclose(f);

    tal_fs_remove(POMO_STATS_PATH);
    if (0 != tal_fs_rename(POMO_STATS_TMP, POMO_STATS_PATH)) {
        PR_ERR("pomo stats rename failed");
        s_stats_dirty = true;
    } else {
        s_stats_dirty = false;
        PR_DEBUG("pomo stats saved: %s", buf);
    }
}

static void __stats_load(void)
{
    char buf[1024];
    TUYA_FILE f = tal_fopen(POMO_STATS_PATH, "r");
    int n = 0;

    s_day_n = 0;
    if (NULL == f) {
        return; /* 首次使用没有文件：空表 */
    }
    n = tal_fread(buf, sizeof(buf) - 1, f);
    tal_fclose(f);
    if (n <= 0) {
        return;
    }
    buf[n] = '\0';

    {
        cJSON *root = cJSON_Parse(buf);

        if (NULL != root) {
            cJSON *days = cJSON_GetObjectItem(root, "days");

            if (NULL != days && cJSON_IsArray(days)) {
                int cnt = cJSON_GetArraySize(days);

                if (cnt > POMO_DAY_MAX) {
                    cnt = POMO_DAY_MAX;
                }
                for (int i = 0; i < cnt; i++) {
                    cJSON *it = cJSON_GetArrayItem(days, i);
                    cJSON *d = cJSON_GetObjectItem(it, "d");
                    cJSON *ok = cJSON_GetObjectItem(it, "ok");
                    cJSON *fail = cJSON_GetObjectItem(it, "fail");
                    cJSON *sec = cJSON_GetObjectItem(it, "sec");

                    if (NULL != d && cJSON_IsString(d)) {
                        int idx = s_day_n++;

                        memset(&s_days[idx], 0, sizeof(s_days[idx]));
                        snprintf(s_days[idx].d, sizeof(s_days[idx].d), "%s", d->valuestring);
                        s_days[idx].ok = (cJSON_IsNumber(ok)) ? (uint32_t)ok->valuedouble : 0;
                        s_days[idx].fail = (cJSON_IsNumber(fail)) ? (uint32_t)fail->valuedouble : 0;
                        s_days[idx].sec = (cJSON_IsNumber(sec)) ? (uint32_t)sec->valuedouble : 0;
                    }
                }
            }
            cJSON_Delete(root);
        }
    }
}

/* ---------- 铃声 ---------- */

/**
 * @brief 开机合成 1 秒双音：C6(1046Hz) 0.35s + 静 0.1s + G5(784Hz) 0.55s
 *
 * 每音符线性起音 + 线性衰减，相位累加器定点化，不用任何浮点/库函数。
 */
static void __bell_build(void)
{
    uint32_t ph = 0;

    s_bell = (uint8_t *)tal_psram_malloc(BELL_BYTES);
    if (NULL == s_bell) {
        PR_ERR("pomo bell malloc %d failed (silent mode)", BELL_BYTES);
        return;
    }

    for (int i = 0; i < BELL_SAMPLES; i++) {
        int f = 0;
        int k = 0;
        int dur = 1;
        int32_t s = 0;

        if (i < 5600) {
            f = 1046; /* C6 */
            k = i;
            dur = 5600;
        } else if (i >= 7200) {
            f = 784; /* G5 */
            k = i - 7200;
            dur = BELL_SAMPLES - 7200;
        }

        if (0 != f) {
            int env = 10000 - 8200 * k / dur; /* 10000 -> 1800 线性衰减 */

            if (k < 200) {
                env = env * k / 200; /* 12.5ms 起音防爆音 */
            }
            /* 相位步进 = f * 65536 / 16000，全整数 */
            ph += (uint32_t)(f * 4096 / 1000);
            s = (int32_t)__sin_lut[(ph >> 8) & 0xFF] * env / 10000;
        }

        s_bell[2 * i] = (uint8_t)(s & 0xFF);
        s_bell[2 * i + 1] = (uint8_t)((s >> 8) & 0xFF);
    }

    PR_NOTICE("pomo bell built %d bytes @%dHz", BELL_BYTES, BELL_RATE);
}

/**
 * @brief 响一声。音频被占用或有未保存录音就放弃这一拍，下个节拍点再试；
 *        例外：占通道的是睡眠盒白噪音（4s 块 ~97% 占空比的无缝续播）时
 *        抢停后本拍直接提交——铃优先于背景声（wave3b §1，kitchen 同款）
 */
static void __ring_once(void)
{
    AUDIO_APP_STATE_E st;

    if (NULL == s_bell || !audio_app_ready()) {
        return; /* 无铃声资源：UI 靠 RING 状态闪烁提示，流程不中断 */
    }
    st = audio_app_state();
    if (AUDIO_APP_RECORDING == st) {
        return; /* 录音中不抢占 */
    }
    if (AUDIO_APP_PLAYING == st && !sleepbox_noise_playing()) {
        return; /* 别人的播放（备忘录/媒体回放等）：下个节拍点再试 */
    }
    /* 断噪音续播（含铃在 4s 块间隙插队的场景）。未开噪音时空操作；线程侧
     * 只断续播不调 stop，本模块下面同步停音。铃播完后噪音不自动恢复 */
    sleepbox_noise_yield();
    if (AUDIO_APP_PLAYING == st) {
        (void)audio_app_stop_play(); /* 停掉在播的噪音块，立即给铃让通道 */
    }
    if (audio_app_rec_pending()) {
        /* S3：缓冲里有未保存录音（媒体页录了还没点保存），play_extern 一响
         * 就会覆盖它。本声降级为屏幕闪烁（RING 态 UI 本就有 250ms 闪烁），
         * 录音被保存/清除后自动恢复。
         * wave3 审查修复：不再用 READY && audio_app_bytes()>0 反推——
         * play_extern 播放也要写 s_rec_bytes 当长度（audio_app.c:175 播放
         * 线程 total=s_rec_bytes）且播完回 READY 不清零（只有 start_rec
         * 清，:336），备忘录/留言机每播一条就残留一次，旧守卫会把"刚播完
         * 一条留言"永久误判成"有未保存录音"，铃声静默到下一次录音为止。
         * 改读 audio_app_rec_pending()（录音链路的专用标志），播放残留
         * bytes 不再影响铃声 */
        return;
    }
    /* 铃声音量三档（惊艳包 B）：gain<100 时 audio_app 锁内统一缩放 PCM。
     * 本函数在工作线程（pomo 线程）调用：getter lazy 读 KV 后只读内存 */
    (void)audio_app_play_extern_vol(s_bell, BELL_BYTES, ui_settings_bell_gain_pct());
}

/* ---------- 状态机 ---------- */

static uint32_t __phase_len_s(POMO_PHASE_E ph)
{
    switch (ph) {
    case POMO_PHASE_FOCUS:
        return POMO_FOCUS_MIN * 60u;
    case POMO_PHASE_BREAK:
        return POMO_BREAK_MIN * 60u;
    default:
        return POMO_LBREAK_MIN * 60u;
    }
}

static const char *__phase_name(POMO_PHASE_E ph)
{
    return (POMO_PHASE_FOCUS == ph) ? "focus" : ((POMO_PHASE_BREAK == ph) ? "break" : "long-break");
}

/**
 * @brief 一段倒计时到点：切下一段 + 进 RING（响铃等确认）
 *
 * 统计只在专注完成这一刻记（ok++），与是否有人确认无关——专注已完成。
 */
static void __phase_complete(uint32_t now)
{
    POMO_PHASE_E done_ph = s_phase; /* 波 1：记刚完成的一段（切换前），供事件文案 */

    if (POMO_PHASE_FOCUS == s_phase) {
        s_round++;
        __stats_add(true, POMO_FOCUS_MIN * 60u);
        PR_NOTICE("pomo focus done, round=%u", s_round);
        s_phase = (0 == s_round % POMO_ROUNDS) ? POMO_PHASE_LBREAK : POMO_PHASE_BREAK;
    } else {
        s_phase = POMO_PHASE_FOCUS;
    }

    s_total_s = __phase_len_s(s_phase);
    s_end_ms = now + s_total_s * 1000u;
    s_remain_s = s_total_s;
    s_st = POMO_ST_RING;
    s_group_ms = now;         /* 立即响第一声 */
    s_last_ring_ms = now - 5000u;
    s_ring_cnt = 0;           /* S4：新一组从 0 计数 */
    /* 波 1：全局事件（段完成翻转沿才进本函数，RING 持续期不重入）。
     * 本函数跑在 pomo 工作线程：post 只锁内写队列+代数号，LVGL 侧由
     * 1s 心跳消费（亮屏 + 弹回专注页），线程规矩见 ui_notify.h */
    ui_notify_post(UI_NOTIFY_RING,
                   (POMO_PHASE_FOCUS == done_ph) ? "专注完成" : "休息完成",
                   UI_APP_ID_POMO);
    PR_NOTICE("pomo -> %s %us, ring for ack", __phase_name(s_phase), (unsigned)s_total_s);
}

static void __tick(uint32_t now)
{
    switch (s_st) {
    case POMO_ST_RUN:
        if (s_paused) {
            break; /* 暂停时 remain 冻结，end_ms 由"继续"重排 */
        }
        if ((int32_t)(now - s_end_ms) >= 0) {
            __phase_complete(now);
        } else {
            s_remain_s = (s_end_ms - now + 999u) / 1000u;
        }
        break;

    case POMO_ST_RING:
        /* 新段在背后已就绪：显示其剩余，但不动表，等人确认 */
        s_remain_s = ((int32_t)(s_end_ms - now) > 0) ? (s_end_ms - now + 999u) / 1000u : 0;

        /* S4 响铃节奏：一组 3 声（0/5/10s）→ 组间静默到 30s → 下一组，循环到确认。
         * 原实现只重锚时间戳，实际每 5s 连响不停（"3 声一组"形同虚设）；
         * 现在加组内计数，响满 3 声后到 30s 静默期满才开下一组 */
        if (now - s_group_ms >= 30000u) {
            s_group_ms = now;
            s_last_ring_ms = now - 5000u; /* 新组第一声立即响 */
            s_ring_cnt = 0;
        }
        if (s_ring_cnt < 3 && now - s_last_ring_ms >= 5000u) {
            s_last_ring_ms = now;
            s_ring_cnt++;
            __ring_once();
        }
        break;

    default:
        break;
    }
}

static void __on_start(uint32_t now)
{
    if (POMO_ST_IDLE != s_st) {
        return;
    }
    s_round = 0;
    s_phase = POMO_PHASE_FOCUS;
    s_total_s = __phase_len_s(POMO_PHASE_FOCUS);
    s_end_ms = now + s_total_s * 1000u;
    s_remain_s = s_total_s;
    s_paused = false;
    s_st = POMO_ST_RUN;
    PR_NOTICE("pomo start focus %us", (unsigned)s_total_s);
}

static void __on_pause(uint32_t now)
{
    if (POMO_ST_RUN != s_st) {
        return; /* RING 态不允许暂停：先确认 */
    }
    if (!s_paused) {
        s_remain_s = ((int32_t)(s_end_ms - now) > 0) ? (s_end_ms - now + 999u) / 1000u : 0;
        s_paused = true;
        PR_NOTICE("pomo pause at %us", (unsigned)s_remain_s);
    } else {
        s_end_ms = now + s_remain_s * 1000u;
        s_paused = false;
        PR_NOTICE("pomo resume, %us left", (unsigned)s_remain_s);
    }
}

static void __on_giveup(void)
{
    if (POMO_ST_IDLE == s_st) {
        return;
    }
    /* 只有专注段算"未完成"（含暂停中放弃）；休息/响铃放弃不记账 */
    if (POMO_PHASE_FOCUS == s_phase && POMO_ST_RING != s_st) {
        __stats_add(false, 0);
        PR_NOTICE("pomo giveup -> fail recorded");
    } else {
        PR_NOTICE("pomo giveup (no record, phase=%s)", __phase_name(s_phase));
    }
    /* G7：audio_app_stop_play 内部会无条件 tdl_audio_play_stop + 置 abort，
     * 先确认 PLAYING 再调，避免对录音/空闲态误发停止 */
    if (AUDIO_APP_PLAYING == audio_app_state()) {
        (void)audio_app_stop_play(); /* 若有一声还在播，掐掉 */
    }
    s_st = POMO_ST_IDLE;
    s_phase = POMO_PHASE_FOCUS;
    s_round = 0;
    s_paused = false;
    s_remain_s = 0;
    s_total_s = 0;
}

static void __on_ack(uint32_t now)
{
    if (POMO_ST_RING != s_st) {
        return;
    }
    /* G7：先确认 PLAYING 再停（理由同 __on_giveup） */
    if (AUDIO_APP_PLAYING == audio_app_state()) {
        (void)audio_app_stop_play(); /* 正在响的这一声掐掉 */
    }
    s_st = POMO_ST_RUN;
    /* 响铃太久导致新段也耗尽：确认即推进，下一段立刻开始并重新进入 RING 提示 */
    if ((int32_t)(now - s_end_ms) >= 0) {
        __phase_complete(now);
    }
}

/* ---------- 常驻线程 ---------- */

static void __pomo_thread(void *arg)
{
    (void)arg;

    /* 铁律：线程函数绝不 return（返回即僵尸线程），常驻 200ms 一拍 */
    while (1) {
        uint32_t now = (uint32_t)tal_system_get_millisecond();

        /* 消化用户请求：单写者（UI）单读者（本线程），volatile 字节写原子 */
        if (s_req_start) {
            s_req_start = false;
            __on_start(now);
        }
        if (s_req_ack) {
            s_req_ack = false;
            __on_ack(now);
        }
        if (s_req_pause) {
            s_req_pause = false;
            __on_pause(now);
        }
        if (s_req_giveup) {
            s_req_giveup = false;
            __on_giveup();
        }

        __tick(now);

        tal_system_sleep(200);
    }
}

/* ---------- 对外 ---------- */

int pomo_init(void)
{
    THREAD_CFG_T cfg;
    OPERATE_RET rt = OPRT_OK;

    if (s_inited) {
        return OPRT_OK;
    }

    rt = tal_mutex_create_init(&s_lock);
    if (OPRT_OK != rt) {
        return rt;
    }

    __stats_load();
    __bell_build();

    memset(&cfg, 0, sizeof(cfg));
    cfg.stackDepth = 8 * 1024; /* 项目铁律：8KB + PSRAM 栈 */
    cfg.priority = THREAD_PRIO_2;
    cfg.thrdname = "pomo";
    cfg.psram_mode = 1;

    rt = tal_thread_create_and_start(&s_thrd, NULL, NULL, __pomo_thread, NULL, &cfg);
    if (OPRT_OK != rt) {
        tal_mutex_release(s_lock);
        s_lock = NULL;
        if (NULL != s_bell) {
            tal_psram_free(s_bell);
            s_bell = NULL;
        }
        return rt;
    }

    s_inited = true;
    PR_NOTICE("pomo ready: %u/%u/%u min, stats=%s (%d days)", POMO_FOCUS_MIN, POMO_BREAK_MIN,
              POMO_LBREAK_MIN, POMO_STATS_PATH, s_day_n);

    return OPRT_OK;
}

void pomo_start(void)
{
    s_req_start = true;
}

void pomo_pause_resume(void)
{
    s_req_pause = true;
}

void pomo_giveup(void)
{
    s_req_giveup = true;
}

void pomo_ack(void)
{
    s_req_ack = true;
}

void pomo_stats_mute(bool mute)
{
    s_stats_mute = mute;
}

bool pomo_status(POMO_STATUS_T *out)
{
    if (NULL == out || NULL == s_lock) {
        return false;
    }

    memset(out, 0, sizeof(*out));

    tal_mutex_lock(s_lock);
    out->st = s_st;
    out->phase = s_phase;
    out->round = s_round;
    out->paused = s_paused;
    out->remain_s = s_remain_s;
    out->total_s = s_total_s;
    out->stats_dirty = s_stats_dirty; /* 建议7：未落盘提示给 UI */

    /* 统计快照：今天 + 最近 7 天柱图（旧 -> 新，不足 7 天前面补零） */
    {
        char key[12];

        __day_key(key, sizeof(key));
        {
            int idx = __day_find(key);

            if (idx >= 0) {
                out->today_ok = s_days[idx].ok;
                out->today_fail = s_days[idx].fail;
            }
        }
        for (int i = 0; i < s_day_n; i++) {
            out->week_ok += s_days[i].ok;
        }
        {
            int base = POMO_DAY_MAX - s_day_n;

            for (int i = 0; i < s_day_n; i++) {
                out->bars[base + i] = s_days[i].ok;
                /* 标签取日期后 4 位（MMDD；bootNN 则是天序号） */
                snprintf(out->bars_lbl[base + i], sizeof(out->bars_lbl[base + i]), "%s",
                         &s_days[i].d[4]);
            }
        }
    }
    tal_mutex_unlock(s_lock);

    return true;
}

bool pomo_hold_screen(void)
{
    return (POMO_ST_IDLE != s_st);
}

bool pomo_busy(void)
{
    return (POMO_ST_IDLE != s_st);
}
