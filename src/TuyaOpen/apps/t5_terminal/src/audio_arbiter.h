/**
 * @file audio_arbiter.h
 * @brief 统一音频仲裁：把"喇叭给谁用"的抢占/排队收口到唯一 owner
 *
 * 背景（审计 03/08）：全系统只有一条喇叭通道（audio_app 的单一 PSRAM 缓冲 +
 * 一个播放线程），却由 8 个声源各自手写"让路守卫"（5 种口径），互相覆盖——
 * 白噪音下留言提示音静默丢失、TTS 在噪音播放时几乎必被拒且不重试。
 *
 * 本模块只负责三件事：
 *   1) 登记当前占用者（owner）与优先级（prio）；
 *   2) 决定"新请求能否立刻拿到喇叭"：等权/更高在播 → 返回 ARB_BUSY 由调用方
 *      下一拍重试；更高优先级 → 停掉低优先级旧声（抢占）后立刻播新声；
 *   3) 把"被抢占/播完/被停"通过 on_done 回调通知原 owner，恢复逻辑仍留在
 *      各声源自身（例如闹钟/响铃本来就有节拍重试）。
 *
 * 不碰 DMA / I2S / codec：真正的出声仍是 audio_app（tdl_audio_play）。仲裁器
 * 只在"谁请求喇叭"这一层调度。
 *
 * ============================ 优先级（唯一权威定义） ============================
 * 数值越大越优先，同优先级互不抢占（等权在播 → ARB_BUSY，下拍重试）：
 *
 *   ARB_PRIO_ALARM  60   闹钟渐亮/响铃（sleepbox RING）——最高，最高打断一切，
 *                        任何来源都不打断它（录音因需独占缓冲而强制停止除外）
 *   ARB_PRIO_RING   50   响铃：番茄钟(pomo) / 厨房计时器(kitchen)
 *   ARB_PRIO_TTS    40   TTS 播报（ui_memo 朗读）
 *   ARB_PRIO_MEDIA  30   媒体回放：备忘录/留言回放(voice_memo) / 媒体页录音回放(ui_media)
 *   ARB_PRIO_CHIME  20   提示音：留言机录完提示音(family_note)
 *   ARB_PRIO_NOISE  10   白噪音（sleepbox 背景声）——最低，永远给上面的让路
 *
 * 录音不是"播放优先级"：录音要独占 audio_app 的单一 PSRAM 缓冲，录音期间
 * 所有播放请求一律 ARB_BUSY，录音开始时当前播放被停止并通知 PREEMPTED
 * （见 arb_rec_begin）。录音本身不由本模块排队。
 * ============================================================================
 *
 * 被抢占者如何恢复（恢复逻辑在各声源，不在仲裁器）：
 *   - 闹钟：RING 态每 2.2s 一声、每 3 声升档，被停后下一拍自然重响；
 *   - 番茄钟/厨房：按各自节拍重试，蜂鸣队列不丢；
 *   - TTS：一次性播报，被更高优先级打断即结束（用户可再点朗读）；
 *   - 媒体回放：被响铃/闹钟打断即停止（用户可再播放）；
 *   - 白噪音：被抢占后不自动恢复（与原 sleepbox_noise_yield 语义一致）。
 *
 * 回调约定：on_done 在 AUDIO 播放线程或提交方线程上被调用，必须短小、
 * 只置标志位；**不得**在回调内再调用 arb_request/arb_release（会自锁）。
 */

#ifndef __AUDIO_ARBITER_H__
#define __AUDIO_ARBITER_H__

#include "tal_api.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 声源 id（8 个声源 + 录音占用） ---------- */
typedef enum {
    ARB_SRC_NONE = 0, /* 无占用 */
    ARB_SRC_ALARM = 1,   /* sleepbox 闹钟渐亮/响铃 */
    ARB_SRC_POMO = 2,    /* 番茄钟响铃 */
    ARB_SRC_KITCHEN = 3, /* 厨房计时器响铃 */
    ARB_SRC_TTS = 4,     /* ui_memo TTS 播报 */
    ARB_SRC_MEDIA = 5,   /* voice_memo 备忘录/留言回放 */
    ARB_SRC_RECPLAY = 6, /* ui_media 媒体录音回放（就地播 audio_app 录音缓冲） */
    ARB_SRC_CHIME = 7,   /* family_note 录完提示音 */
    ARB_SRC_NOISE = 8,   /* sleepbox 白噪音（背景） */
    ARB_SRC_REC = 9,     /* 录音占用（麦/缓冲，阻塞所有播放；不作为播放 owner） */
    ARB_SRC_MAX
} ARB_SRC_E;

/* ---------- 优先级（唯一权威定义，见文件头注释） ---------- */
#define ARB_PRIO_NONE   0
#define ARB_PRIO_ALARM  60
#define ARB_PRIO_RING   50
#define ARB_PRIO_TTS    40
#define ARB_PRIO_MEDIA  30
#define ARB_PRIO_CHIME  20
#define ARB_PRIO_NOISE  10

/* ---------- 返回码 ---------- */
#define ARB_OK    0   /* 已受理并交给 audio_app 出声（可能刚抢占了更低优先级） */
#define ARB_BUSY (-1) /* 等权/更高在播，或录音/有未落盘录音：调用方下一拍重试 */
#define ARB_ERR  (-2) /* 参数或底层失败 */

/* ---------- 结束原因 ---------- */
typedef enum {
    ARB_WHY_DONE = 0,    /* 正常播完 */
    ARB_WHY_PREEMPTED,   /* 被更高优先级抢占 */
    ARB_WHY_STOPPED,     /* owner 主动 arb_release 停止 */
} ARB_WHY_E;

/* on_done：src=原声源，why=结束原因，ud=提交时透传 */
typedef void (*ARB_DONE_CB)(uint8_t src, ARB_WHY_E why, void *ud);

/* ---------- 生命周期与查询 ---------- */
int arb_init(void); /* 幂等；audio_app_init 内调用一次 */
bool arb_playing(void);
int arb_owner(void); /* 当前播放 owner 的 src；无则 ARB_SRC_NONE */

/* ---------- 核心：提交一段 PCM 播放请求 ----------
 * src   : ARB_SRC_E
 * prio  : ARB_PRIO_*（按文件头表格显式传入）
 * pcm/bytes : 16k/16bit/mono 裸 PCM；若 pcm == audio_app_pcm()（就地播录音
 *             缓冲）则不做拷贝、也不因"有未落盘录音"拒绝（不会破坏录音数据）
 * gain_pct : 铃声音量三档系数（100=原声；仅铃/提示音使用）
 * on_done/ud: 结束/被抢占/被停通知（可 NULL）
 *
 * 受理成功时 owner 立即切到 src；若期间发生抢占，旧 owner 的 on_done 会在
 * 本函数返回前（解锁后）以 ARB_WHY_PREEMPTED 被回调一次。
 */
int arb_request(uint8_t src, uint8_t prio, const uint8_t *pcm, uint32_t bytes, uint32_t gain_pct,
                ARB_DONE_CB on_done, void *ud);

/* owner 主动放弃：仅当当前播放 owner 就是 src 时停止并清 owner（避免误杀他声）。
 * 停止后该 owner 的 on_done 以 ARB_WHY_STOPPED 回调（若有）。 */
void arb_release(uint8_t src);

/* ---------- 录音占用（音频采样/单一缓冲） ----------
 * audio_app_start_rec 成功后调用（必须在释放 audio_app 锁之后），
 * audio_app_stop_rec 后调用。录音开始会抢占当前播放并通知 PREEMPTED。 */
void arb_rec_begin(void);
void arb_rec_end(void);
bool arb_rec_active(void);

#ifdef __cplusplus
}
#endif

#endif /* __AUDIO_ARBITER_H__ */