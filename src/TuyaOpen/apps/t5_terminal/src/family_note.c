/**
 * @file family_note.c
 * @brief 玄关语音留言机数据层实现：voice_memo 接口透传 + 目录上下文 + 未听标记 + 提示音
 *
 * 线程模型：零线程、零锁——全部入口只从 LVGL 线程调用（UI 事件回调 / 200ms
 * timer / on_show），与 voice_memo / ui_memo 同一约定；s_latest / s_heard /
 * s_chime 等状态单线程访问，无需同步。
 *
 * 目录上下文：voice_memo 的目录经 voice_memo_dir_set()（wave3 增量补丁，
 * 已落地到 wip_wave2b/voice_memo.c，设计见 INTEGRATION.md §3）在运行期
 * 切换。family_note 的每个对外入口都先 __ensure_dir() 防御性纠偏（dir_set
 * 对相同目录是 strcmp 快路径 no-op、录音中拒绝），防御 ui_memo 侧漏打
 * on_show 补丁时的目录串扰；ui_memo.c on_show 的纠偏同样已落地（连同
 * voice_memo_import_from_root 内部的自带纠偏，三层防御）。
 *
 * 未听标记：单 kv "family_heard_last"（值 = 最后已听文件名）+ 内存缓存
 * s_heard；红点判定 = 最新一条 s_latest != s_heard。tal_kv 读写只在
 * "收听成功 / 删除簿记 / init 恢复"三个低频时点发生（家人一天几条，写入
 * 频率对 kv 擦写寿命无压力）。kv 值是文件名（≤31 字节），读取按 wip_wave2b
 * SELF_REVIEW §12 S3 的惯例限幅 memcpy 补 NUL，绝不把 tal_kv_get 的返回值
 * 直接当字符串解析。
 */

#include "family_note.h"
#include "voice_memo.h"
#include "audio_app.h"
#include "audio_arbiter.h"
#include "ui_settings.h" /* v0.12.1：铃声音量三档（录完提示音统一缩放入口） */

#include "tal_kv.h"

#include <stdio.h>
#include <string.h>

/* 集成说明（v0.11）：audio_app_play_extern 已在 audio_app.h 正式声明（本文件
 * 已 include），wip 阶段的本地 extern 删除，以头文件声明为唯一权威。 */

#define NOTE_NAME_MAX 32 /* 与 voice_memo 的文件名上限一致（VOICE_MEMO_ITEM_T.name 同宽） */

/* 未听标记 kv：key 固定一个，值 = 最后已听文件名（≤31 字节 + NUL） */
#define NOTE_KV_HEARD "family_heard_last"

static bool s_inited = false;

/* 最新一条留言名（family_note_refresh / family_note_delete 后更新） */
static char s_latest[NOTE_NAME_MAX] = {0};

/* 最后已听文件名（init 从 kv 恢复；收听/删除簿记时更新并写回 kv） */
static char s_heard[NOTE_NAME_MAX] = {0};

/* ---------- 录完提示音 ---------- */

/* pomo.c 的铃声合成（256 点正弦表 + 定点相位累加 + 包络）是模块私有 static，
 * 无公开接口，且其 1s 双音（C6→G5）是番茄钟"响到有人确认"的结束铃，对
 * "录完确认"太长。本模块按同一思路合成一段 0.3s 单音：定点相位累加 + 包络
 * 不变，正弦原料不用大查表，改用 Bhaskara 整数近似（误差 <0.5%，提示音
 * 音质足够），不复制 pomo 的大段 LUT。若集成期决定把铃声合成提取为公共
 * 模块（建议 chime.c：chime_build(kind) / chime_play()），本段可整体迁走。 */

#define CHIME_RATE    16000
#define CHIME_SAMPLES 4800 /* 0.30s */
#define CHIME_BYTES   (CHIME_SAMPLES * 2)
#define CHIME_HZ      880  /* A5：清亮短音，老人听感明确 */

static uint8_t *s_chime = NULL; /* PSRAM，family_note_init 合成一次、deinit 释放 */

/* Bhaskara 正弦近似（全整数）：0..1024 映射 0..π，sin(x) ≈ 4·x·(π-x)/π²。
 * 峰值 4*512*512 = 2^20，int32 无溢出；输出 0..1024 标定 */
static int32_t __sin_approx(int32_t x1024)
{
    return (4 * x1024 * (1024 - x1024)) / 1024;
}

static void __chime_build(void)
{
    const int32_t amp = 12000; /* int16 上限 32767 内，与 pomo 铃声幅值同量级 */
    const uint32_t step = (uint32_t)CHIME_HZ * 65536u / CHIME_RATE; /* Q16 相位步进 */
    uint32_t ph = 0;

    if (NULL != s_chime) {
        return; /* init 幂等：已合成过就不重复 */
    }

    s_chime = (uint8_t *)tal_psram_malloc(CHIME_BYTES);
    if (NULL == s_chime) {
        PR_ERR("note chime malloc %d failed (silent mode)", CHIME_BYTES);
        return;
    }

    for (uint32_t i = 0; i < CHIME_SAMPLES; i++) {
        int32_t env;
        int32_t s;
        uint32_t q = (ph >> 14) & 3u; /* 象限号 = ph 的 bit15:bit14 两位（16384 相位一象限，全周期 65536） */
        uint32_t t = ph & 0x3FFFu;    /* 象限内相位 = ph 低 14 位（bit13:0，0..16383） */
        int32_t x = (0 != (q & 1u)) ? (int32_t)((16384u - t) >> 4) : (int32_t)(t >> 4);

        /* 包络：2ms（32 样本）线性起音防爆音，随后线性衰减到尾（自然收尾） */
        if (i < 32) {
            env = amp * (int32_t)i / 32;
        } else {
            env = amp * (int32_t)(CHIME_SAMPLES - i) / (int32_t)(CHIME_SAMPLES - 32);
        }

        s = __sin_approx(x); /* 0..1024 标定 */
        if (q >= 2u) {
            s = -s; /* 下半周期取负 */
        }
        s = s * env / 1024; /* 峰值 = 12000，int32 无溢出 */

        s_chime[2 * i] = (uint8_t)(s & 0xFF);
        s_chime[2 * i + 1] = (uint8_t)((s >> 8) & 0xFF);

        ph += step;
    }

    PR_NOTICE("note chime built %d bytes @%dHz", CHIME_BYTES, CHIME_RATE);
}

/**
 * @brief 录完提示音。只在保存成功后调用；经统一音频仲裁提交（ARB_PRIO_CHIME）：
 *        - 白噪音（最低优先级）在播 → 仲裁器抢占（修掉"白噪音下提示音静默
 *          丢失"的审计问题）；
 *        - 录音/更高或等权在播 → BUSY，放弃这一声（留言已落盘，提示音丢失无碍，
 *          不重试——与 pomo 的节拍重试语义不同）。
 *
 * 不检查"未保存录音"（pomo __ring_once 的 S3 场景）：本模块只在 rec_stop_save
 * 落盘成功后响，此刻缓冲里的录音已保存，覆盖它正是"录完即播"的合法路径。
 */
static void __chime_play(void)
{
    if (NULL == s_chime || !audio_app_ready()) {
        return; /* 合成失败降级静音：流程不中断 */
    }
    /* 铃声音量三档（惊艳包 B）：gain<100 时 audio_app 锁内统一缩放 PCM */
    (void)arb_request(ARB_SRC_CHIME, ARB_PRIO_CHIME, s_chime, CHIME_BYTES,
                      ui_settings_bell_gain_pct(), NULL, NULL);
}

/* ---------- 目录上下文 ---------- */

/**
 * @brief 防御性纠偏：把 voice_memo 的工作目录切回 family/
 *
 * dir_set 内部对相同目录 strcmp 快路径 no-op，入口处重复调用零成本。
 * 场景：ui_memo 与 ui_note 分属两个按需页，共用 voice_memo 单例的目录状态，
 * M1 下不同时活跃但目录状态跨页持久——ui_memo 的 on_show 一行补丁（切回
 * memo/）与这里的入口纠偏互为双保险。
 */
static void __ensure_dir(void)
{
    (void)voice_memo_dir_set(FAMILY_NOTE_DIR);
}

/* ---------- 未听标记 ---------- */

static void __heard_load(void)
{
    uint8_t *val = NULL;
    size_t len = 0;

    s_heard[0] = '\0';
    if (0 != tal_kv_get(NOTE_KV_HEARD, &val, &len) || NULL == val || 0 == len) {
        if (NULL != val) {
            tal_kv_free(val);
        }
        return; /* 首次使用无 kv：无已听记录 */
    }

    /* 限幅拷贝补 NUL（wip_wave2b SELF_REVIEW §12 S3 惯例：tal_kv_get 的返回
     * 值不保证 NUL 结尾，绝不直接当字符串解析） */
    len = (len >= NOTE_NAME_MAX) ? NOTE_NAME_MAX - 1 : len;
    memcpy(s_heard, val, len);
    s_heard[len] = '\0';
    tal_kv_free(val);

    PR_DEBUG("note heard restored: %s", s_heard);
}

static void __heard_save(const char *name)
{
    snprintf(s_heard, sizeof(s_heard), "%s", name);
    if (0 != tal_kv_set(NOTE_KV_HEARD, (const uint8_t *)s_heard, strlen(s_heard))) {
        PR_ERR("note kv save failed: %s", NOTE_KV_HEARD);
        /* 写失败只丢"已听"记账：下次收听会重写，最坏表现是多亮一次红点 */
    }
}

/* ---------- 对外 ---------- */

int family_note_init(void)
{
    int rt;

    if (s_inited) {
        return OPRT_OK;
    }

    (void)voice_memo_dir_set(FAMILY_NOTE_DIR);
    rt = voice_memo_init(); /* TF 在位则建 family/ 目录（tkl_fs_mkdir_r 多级一次建） */

    __chime_build(); /* 失败静音降级，不致命 */
    __heard_load();  /* 恢复未听标记（无卡也可用：kv 在内部 Flash） */

    s_inited = true;

    /* rt 语义 = voice_memo_init：0 正常（含无卡，无卡态由 refresh 的 -1 反馈）；
     * <0 仅建目录失败。UI 据此提示 */
    return rt;
}

int family_note_refresh(VOICE_MEMO_ITEM_T *out, int max, int *out_count, uint32_t *out_bytes)
{
    int rt;
    int n = 0;

    __ensure_dir();
    rt = voice_memo_refresh(out, max, out_count, out_bytes);

    if (NULL != out_count) {
        n = *out_count;
    }

    /* 刷新成功且非空时记下最新一条（倒序排列的 out[0]）；失败/空则清空，
     * 红点判定由 family_note_has_unheard 的 s_latest 空短路兜住 */
    if (OPRT_OK == rt && n > 0 && NULL != out) {
        snprintf(s_latest, sizeof(s_latest), "%s", out[0].name);
    } else {
        s_latest[0] = '\0';
    }

    return rt;
}

bool family_note_latest(char *out, size_t n)
{
    if (NULL == out || 0 == n || '\0' == s_latest[0]) {
        return false;
    }
    snprintf(out, n, "%s", s_latest);
    return true;
}

bool family_note_has_unheard(void)
{
    return ('\0' != s_latest[0] && 0 != strcmp(s_latest, s_heard));
}

int family_note_rec_start(void)
{
    __ensure_dir();
    return voice_memo_rec_start();
}

int family_note_rec_stop_save(char *out_name, size_t out_len)
{
    int rt;

    __ensure_dir();
    rt = voice_memo_rec_stop_save(out_name, out_len);
    if (OPRT_OK == rt) {
        __chime_play(); /* 录完一声短提示音：只认保存成功（失败静默，不打断 UI 反馈） */
    }
    return rt;
}

bool family_note_recording(void)
{
    return voice_memo_recording();
}

uint32_t family_note_rec_ms(void)
{
    return voice_memo_rec_ms();
}

int family_note_play_open(const char *name)
{
    int rt;

    __ensure_dir();
    rt = voice_memo_play_open(name);
    if (OPRT_OK == rt) {
        /* 无条件记账"播过谁 = last heard"：听旧的一条把 kv 写成旧名后，
         * "最新 != last-heard" 的红点判定对未听的最新一条仍然成立——
         * 不需要"是否最新"的索引比较，规则唯一且列表重建（timer 保存落盘
         * 重建等场景）不影响正确性 */
        __heard_save(name);
    }
    return rt;
}

void family_note_play_stop(void)
{
    voice_memo_play_stop();
}

bool family_note_play_active(void)
{
    return voice_memo_play_active();
}

bool family_note_play_progress(uint32_t *elapsed_ms, uint32_t *total_ms)
{
    return voice_memo_play_progress(elapsed_ms, total_ms);
}

int family_note_delete(const char *name)
{
    int rt;

    if (NULL == name || '\0' == name[0]) {
        return OPRT_INVALID_PARM;
    }

    __ensure_dir();
    rt = voice_memo_delete(name);
    if (OPRT_OK != rt) {
        return rt;
    }

    /* 未听标记簿记：目录内容已变，重取最新一条刷新 s_latest（被删的可能
     * 就是最新一条）。kv 不改指（审查修复）：原先"删的是 last-heard 时把
     * kv 改指删除后的最新一条"会漏报红点——最新一条往往未听（如听过的
     * B 被删、未听的 A 成最新），改指后 s_latest==s_heard 红点被错误清掉，
     * 新留言永远没有提示。保留 kv 指向已删文件名后，红点判定"最新 != heard"：
     * 剩未听条目则正确亮起；只剩听过的条目会误报一次（kv 指向不存在的
     * 文件），与 §5 已接受的"PC 端删除/改名误报一次"同语义，听一次即清——
     * 误报代价远小于漏报。目录空仍清 kv（红点此时由 s_latest 空短路，清掉
     * 防"换卡后旧 kv 命中"的混淆）。删除路径本就是重文件 IO，多一次目录
     * 遍历（几十 ms）可接受 */
    {
        VOICE_MEMO_ITEM_T it;
        int n = 0;

        if (OPRT_OK == voice_memo_refresh(&it, 1, &n, NULL) && n > 0) {
            snprintf(s_latest, sizeof(s_latest), "%s", it.name);
        } else {
            s_latest[0] = '\0';
            if (0 == strcmp(name, s_heard)) {
                s_heard[0] = '\0';
                (void)tal_kv_del(NOTE_KV_HEARD);
            }
        }
    }

    return rt;
}

void family_note_deinit(void)
{
    voice_memo_deinit(); /* 停播 + 释放回放 PCM 装载缓冲 */

    if (NULL != s_chime) {
        tal_psram_free(s_chime); /* P8 往返内存断言要求 destroy 后 free 干净 */
        s_chime = NULL;
    }

    s_latest[0] = '\0';
    s_heard[0] = '\0';
    s_inited = false;
}
