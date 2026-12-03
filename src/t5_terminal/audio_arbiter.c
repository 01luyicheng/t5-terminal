/**
 * @file audio_arbiter.c
 * @brief 统一音频仲裁实现：单一 owner + 显式优先级 + 抢占/通知
 *
 * 依赖 audio_app 的三个新增（调度层，不碰驱动）：
 *   - audio_app_pcm(&len)            取录音缓冲指针/长度（媒体页就地回放）
 *   - audio_app_play_replace(...)    抢占/换曲：无 stop→play 竞态地替换缓冲
 *   - audio_app_set_play_end_hook()  播放线程自然结束回调（用于清 owner + DONE）
 *
 * 锁序：本模块持 s_lock 时会调用 audio_app_*（其内部取 audio 锁）；
 * 反向 audio_app 绝不在持 audio 锁时调本模块（rec_begin / end hook 均在释放
 * audio 锁之后）。因此不存在 arbiter→audio 与 audio→arbiter 的环形等待。
 */

#include "audio_arbiter.h"
#include "audio_app.h"

#include "tal_api.h"

#include <stddef.h>

/* ---------- 状态 ---------- */
static MUTEX_HANDLE s_lock = NULL;
static bool s_inited = false;

/* 当前"逻辑"播放 owner。仅当 audio_app 正 PLAYING 时可信；state 变为
 * READY/IDLE 后由 hook 或下一次提交清理。全部在 s_lock 内读写。 */
static uint8_t s_owner_src = ARB_SRC_NONE;
static uint8_t s_owner_prio = ARB_PRIO_NONE;
static ARB_DONE_CB s_owner_cb = NULL;
static void *s_owner_ud = NULL;

/* 录音占用（音频采样 + 单一 PSRAM 缓冲） */
static volatile bool s_rec_active = false;

/* ---------- 内部：播放线程自然结束 → 清 owner 并通知 DONE ---------- */
static void __on_play_end(void)
{
    uint8_t src = ARB_SRC_NONE;
    ARB_DONE_CB cb = NULL;
    void *ud = NULL;

    if (NULL == s_lock) {
        return;
    }

    tal_mutex_lock(s_lock);
    /* 代际竞态防护：旧播放刚结束、新播放已被受理（state=PLAYING）时，这次
     * "结束"通知属于旧声，绝不能把新 owner 清掉——否则会误发 DONE 并丢所有权 */
    if (AUDIO_APP_PLAYING == audio_app_state()) {
        tal_mutex_unlock(s_lock);
        return;
    }
    src = s_owner_src;
    cb = s_owner_cb;
    ud = s_owner_ud;
    s_owner_src = ARB_SRC_NONE;
    s_owner_prio = ARB_PRIO_NONE;
    s_owner_cb = NULL;
    s_owner_ud = NULL;
    tal_mutex_unlock(s_lock);

    if (ARB_SRC_NONE != src && NULL != cb) {
        cb(src, ARB_WHY_DONE, ud); /* 回调在 AUDIO 播放线程，须短小 */
    }
}

int arb_init(void)
{
    OPERATE_RET rt = OPRT_OK;

    if (s_inited) {
        return ARB_OK;
    }

    rt = tal_mutex_create_init(&s_lock);
    if (OPRT_OK != rt) {
        PR_ERR("arb mutex init failed: %d", rt);
        return ARB_ERR;
    }

    s_owner_src = ARB_SRC_NONE;
    s_owner_prio = ARB_PRIO_NONE;
    s_owner_cb = NULL;
    s_owner_ud = NULL;
    s_rec_active = false;

    audio_app_set_play_end_hook(__on_play_end);
    s_inited = true;

    PR_NOTICE("audio arbiter ready (single owner, 6-level priority)");
    return ARB_OK;
}

bool arb_playing(void)
{
    return ARB_SRC_NONE != arb_owner();
}

int arb_owner(void)
{
    int src = ARB_SRC_NONE;

    if (NULL == s_lock) {
        return ARB_SRC_NONE;
    }
    tal_mutex_lock(s_lock);
    src = (AUDIO_APP_PLAYING == audio_app_state()) ? (int)s_owner_src : (int)ARB_SRC_NONE;
    tal_mutex_unlock(s_lock);

    return src;
}

bool arb_rec_active(void)
{
    return s_rec_active;
}

int arb_request(uint8_t src, uint8_t prio, const uint8_t *pcm, uint32_t bytes, uint32_t gain_pct,
                ARB_DONE_CB on_done, void *ud)
{
    int rt = ARB_OK;
    AUDIO_APP_STATE_E st;
    uint32_t rec_len = 0;
    const uint8_t *rec_buf = NULL;
    bool same_buf = false;
    bool replace = false;
    bool will_preempt = false;
    uint8_t prev_src = ARB_SRC_NONE;
    ARB_DONE_CB prev_cb = NULL;
    void *prev_ud = NULL;

    if (!s_inited || NULL == pcm || 0 == bytes) {
        return ARB_ERR;
    }

    rec_buf = audio_app_pcm(&rec_len);
    same_buf = (NULL != rec_buf && pcm == rec_buf);

    tal_mutex_lock(s_lock);

    /* 录音占用 / 有未落盘录音：除"就地播录音缓冲"外一律不覆盖 */
    if (s_rec_active || (audio_app_rec_pending() && !same_buf)) {
        tal_mutex_unlock(s_lock);
        return ARB_BUSY;
    }

    st = audio_app_state();
    if (AUDIO_APP_RECORDING == st) {
        tal_mutex_unlock(s_lock);
        return ARB_BUSY;
    }

    if (AUDIO_APP_PLAYING == st) {
        uint8_t cur = s_owner_src;

        if (ARB_SRC_NONE == cur) {
            /* 无 owner 但仍在 PLAYING：多为"刚 arb_release 后旧帧尚在排空"或
             * 遗留 audio_app_start_play 自测路径。无人声明所有权，直接替换即可
             * （不产生 PREEMPTED 通知），避免"换一条立刻点"被误判为忙。 */
            replace = true;
        } else if (cur == src) {
            replace = true; /* 同一来源换内容：等价替换，不算抢占 */
        } else if (prio > s_owner_prio) {
            replace = true;
            will_preempt = true;
            prev_src = cur;
            prev_cb = s_owner_cb;
            prev_ud = s_owner_ud;
        } else {
            /* 等权或更高在播：下拍重试（不打断） */
            tal_mutex_unlock(s_lock);
            return ARB_BUSY;
        }
    } else {
        /* READY / IDLE：通道空闲，清理可能的陈旧 owner（已被外部 stop） */
        s_owner_src = ARB_SRC_NONE;
        s_owner_prio = ARB_PRIO_NONE;
        s_owner_cb = NULL;
        s_owner_ud = NULL;
    }

    if (replace) {
        rt = audio_app_play_replace(pcm, bytes, gain_pct);
    } else {
        rt = audio_app_play_extern_vol(pcm, bytes, gain_pct);
    }

    if (OPRT_OK != rt) {
        /* 抢占路径 play_replace 理论上无竞态；走到这里多为参数/底层错。
         * 仅"仍在 PLAYING"这类竞态按忙处理让调用方重试；参数错/超长为永久错 */
        tal_mutex_unlock(s_lock);
        return (OPRT_COM_ERROR == rt) ? ARB_BUSY : ARB_ERR;
    }

    s_owner_src = src;
    s_owner_prio = prio;
    s_owner_cb = on_done;
    s_owner_ud = ud;

    tal_mutex_unlock(s_lock);

    /* 解锁后通知被抢占者，避免回调再进本模块自锁 */
    if (will_preempt && ARB_SRC_NONE != prev_src && NULL != prev_cb) {
        prev_cb(prev_src, ARB_WHY_PREEMPTED, prev_ud);
    }

    return ARB_OK;
}

void arb_release(uint8_t src)
{
    ARB_DONE_CB cb = NULL;
    void *ud = NULL;
    bool hit = false;

    if (!s_inited) {
        return;
    }

    tal_mutex_lock(s_lock);
    if (s_owner_src == src) {
        cb = s_owner_cb;
        ud = s_owner_ud;
        s_owner_src = ARB_SRC_NONE;
        s_owner_prio = ARB_PRIO_NONE;
        s_owner_cb = NULL;
        s_owner_ud = NULL;
        hit = true;
    }
    tal_mutex_unlock(s_lock);

    if (!hit) {
        return; /* 不是自己占着喇叭：绝不误杀别的声音 */
    }

    (void)audio_app_stop_play();

    if (NULL != cb) {
        cb(src, ARB_WHY_STOPPED, ud);
    }
}

void arb_rec_begin(void)
{
    uint8_t prev_src = ARB_SRC_NONE;
    ARB_DONE_CB prev_cb = NULL;
    void *prev_ud = NULL;

    if (!s_inited) {
        return;
    }

    tal_mutex_lock(s_lock);
    if (!s_rec_active) {
        s_rec_active = true;
        /* audio_app_start_rec 已停止播放；这里只清逻辑 owner 并留待通知 */
        prev_src = s_owner_src;
        prev_cb = s_owner_cb;
        prev_ud = s_owner_ud;
        s_owner_src = ARB_SRC_NONE;
        s_owner_prio = ARB_PRIO_NONE;
        s_owner_cb = NULL;
        s_owner_ud = NULL;
    }
    tal_mutex_unlock(s_lock);

    if (ARB_SRC_NONE != prev_src && NULL != prev_cb) {
        prev_cb(prev_src, ARB_WHY_PREEMPTED, prev_ud);
    }
}

void arb_rec_end(void)
{
    if (NULL == s_lock) {
        return;
    }
    tal_mutex_lock(s_lock);
    s_rec_active = false;
    tal_mutex_unlock(s_lock);
}