/**
 * @file audio_app.c
 * @brief P3 录音/回放实现：16 kHz / 16 bit / 单声道，PSRAM 线性缓冲
 *
 * 录音回调里只做 memcpy；播放放在独立线程里分帧调用 tdl_audio_play，
 * 避免阻塞 LVGL 线程。
 */

#include "audio_app.h"
#include "audio_arbiter.h"
#include "fs_app.h"
#include "tal_api.h"
#include "fs_posix_shim.h"
#include "tdl_audio_manage.h"

#include <stdio.h>
#include <string.h>

#ifndef AUDIO_CODEC_NAME
#define AUDIO_CODEC_NAME "audio_codec"
#endif

#define AUDIO_APP_WAV_HEAD_LEN 44
#define AUDIO_APP_WRITE_CHUNK  (32 * 1024)

static TDL_AUDIO_HANDLE_T s_audio_hdl = NULL;
static TDL_AUDIO_INFO_T s_audio_info;
static uint8_t *s_pcm_buf = NULL;

static volatile AUDIO_APP_STATE_E s_state = AUDIO_APP_IDLE;
static volatile bool s_rec_active = false;
static volatile uint32_t s_rec_bytes = 0;
/* v0.10（wip_wave2 §4.1）：录音产生且尚未落盘。play_extern 的播放也会写
 * s_rec_bytes 做长度且播完不清零，bytes>0 ≠ 有未保存录音，故用专用标志。
 * start_rec 置位 / save_wav 成功路径清位；只读接口 audio_app_rec_pending() */
static volatile bool s_rec_pending = false; /* 跨线程读写（start_rec 写/pomo worker 与自测读），与同族 s_state 风格一致 */

static SEM_HANDLE s_play_sem = NULL;
static THREAD_HANDLE s_play_thrd = NULL;
static volatile bool s_play_abort = true;
/* 播放代号（v0.13 整改 2-C）：每次新提交（含仲裁器抢占替换）自增。播放线程
 * 进入一次播放时捕获代号，退出/收尾时若代号已变（被替换）则不回写状态、
 * 不关链路——避免旧循环把新播放的 PLAYING 状态覆盖成 READY。 */
static volatile uint32_t s_play_gen = 0;
static void (*s_play_end_hook)(void) = NULL;
static bool s_inited = false;
static bool s_audio_open = false;
static MUTEX_HANDLE s_audio_lock = NULL;

static void __audio_mic_cb(TDL_AUDIO_FRAME_FORMAT_E type, TDL_AUDIO_STATUS_E status, uint8_t *data,
                           uint32_t len);

/**
 * @brief 需要时才打开音频链路：常开会让麦克风回调持续占用 CPU（实测整屏刷新从 32fps 掉到 14fps）
 */
static int __audio_ensure_open(void)
{
    OPERATE_RET rt = OPRT_OK;

    if (s_audio_open) {
        return OPRT_OK;
    }

    rt = tdl_audio_open(s_audio_hdl, __audio_mic_cb);
    if (OPRT_OK != rt) {
        PR_ERR("audio open failed: %d", rt);
        return rt;
    }
    tdl_audio_volume_set(s_audio_hdl, 60);
    s_audio_open = true;

    return OPRT_OK;
}

static void __audio_close_idle(void)
{
    if (s_audio_open) {
        tdl_audio_close(s_audio_hdl);
        s_audio_open = false;
    }
}

/**
 * @brief 写一个 16 位小端值
 */
static void __put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

/**
 * @brief 写一个 32 位小端值
 */
static void __put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

/**
 * @brief 生成 44 字节标准 PCM WAV 头
 */
static void __make_wav_head(uint8_t *head, uint32_t data_len, uint32_t rate, uint16_t ch, uint16_t bits)
{
    uint32_t byte_rate = rate * ch * (uint32_t)(bits / 8);
    uint16_t block_align = (uint16_t)(ch * (bits / 8));

    memset(head, 0, AUDIO_APP_WAV_HEAD_LEN);

    memcpy(head + 0, "RIFF", 4);
    __put_le32(head + 4, 36 + data_len);
    memcpy(head + 8, "WAVE", 4);
    memcpy(head + 12, "fmt ", 4);
    __put_le32(head + 16, 16); /* PCM fmt chunk 长度 */
    __put_le16(head + 20, 1);  /* PCM */
    __put_le16(head + 22, ch);
    __put_le32(head + 24, rate);
    __put_le32(head + 28, byte_rate);
    __put_le16(head + 32, block_align);
    __put_le16(head + 34, bits);
    memcpy(head + 36, "data", 4);
    __put_le32(head + 40, data_len);
}

/**
 * @brief 麦克风回调：仅 memcpy，不做 LVGL / 文件 IO
 */
static void __audio_mic_cb(TDL_AUDIO_FRAME_FORMAT_E type, TDL_AUDIO_STATUS_E status, uint8_t *data, uint32_t len)
{
    uint32_t used = 0;
    uint32_t room = 0;

    (void)status;

    if (TDL_AUDIO_FRAME_FORMAT_PCM != type || NULL == data || 0 == len) {
        return;
    }
    if (!s_rec_active || AUDIO_APP_RECORDING != s_state || NULL == s_pcm_buf) {
        return;
    }

    used = s_rec_bytes;
    if (used >= AUDIO_APP_MAX_BYTES) {
        s_rec_active = false;
        s_state = AUDIO_APP_READY;
        return;
    }

    room = AUDIO_APP_MAX_BYTES - used;
    if (len > room) {
        len = room;
    }

    memcpy(s_pcm_buf + used, data, len);
    s_rec_bytes = used + len;

    /* 录满自动停：只改状态，不在回调里开关设备 */
    if (s_rec_bytes >= AUDIO_APP_MAX_BYTES) {
        s_rec_active = false;
        s_state = AUDIO_APP_READY;
    }
}

/**
 * @brief 播放线程：分帧 tdl_audio_play，可被 s_play_abort 打断
 */
static void __audio_play_thread(void *arg)
{
    (void)arg;

    while (1) {
        uint32_t total = 0;
        uint32_t offset = 0;
        uint32_t frame = 0;
        uint32_t gen = 0;
        uint32_t token = 0;

        tal_semaphore_wait_forever(s_play_sem);

        if (NULL == s_audio_hdl || NULL == s_pcm_buf) {
            continue;
        }

        /* 捕获本次播放的时代号与长度（v0.13 2-C：抢占替换会自增 gen） */
        gen = s_play_gen;
        total = s_rec_bytes;
        frame = (0 != s_audio_info.frame_size) ? s_audio_info.frame_size : 640;
        offset = 0;

        while (!s_play_abort && s_play_gen == gen && offset < total) {
            uint32_t send = total - offset;

            if (send > frame) {
                send = frame;
            }

            if (OPRT_OK != tdl_audio_play(s_audio_hdl, s_pcm_buf + offset, send)) {
                break;
            }

            offset += send;
        }
        token = gen; /* 本段是否是"当前这一代"（未被替换） */

        /* 收尾（v0.13：状态回写放锁内，防与 start_rec 抢改 s_state；仅当
         * 本段仍是当前代号时才回写，被替换的旧段不得覆盖新播放） */
        {
            bool ended = false;

            if (NULL != s_audio_lock) {
                tal_mutex_lock(s_audio_lock);
                if (token == s_play_gen && AUDIO_APP_PLAYING == s_state) {
                    s_play_abort = true;
                    s_state = AUDIO_APP_READY;
                    ended = true;
                }
                /* 播完立刻关链路，避免扬声器/麦克风通道常开 */
                if (AUDIO_APP_RECORDING != s_state && AUDIO_APP_PLAYING != s_state) {
                    __audio_close_idle();
                }
                tal_mutex_unlock(s_audio_lock);
            }

            /* 自然结束/被停止（非被替换）→ 通知仲裁器清 owner 并派发 DONE。
             * 在释放 audio 锁之后调用，避免 audio→arbiter 与 arbiter→audio 成环 */
            if (ended && NULL != s_play_end_hook) {
                s_play_end_hook();
            }
        }
    }
}

int audio_app_init(void)
{
    OPERATE_RET rt = OPRT_OK;
    THREAD_CFG_T thrd_cfg;

    if (s_inited) {
        return OPRT_OK;
    }

    rt = tdl_audio_find(AUDIO_CODEC_NAME, &s_audio_hdl);
    if (OPRT_OK != rt || NULL == s_audio_hdl) {
        PR_ERR("audio codec %s not found: %d", AUDIO_CODEC_NAME, rt);
        s_audio_hdl = NULL;
        return rt;
    }

    rt = tdl_audio_open(s_audio_hdl, __audio_mic_cb);
    if (OPRT_OK != rt) {
        PR_ERR("audio open failed: %d", rt);
        return rt;
    }

    memset(&s_audio_info, 0, sizeof(s_audio_info));
    rt = tdl_audio_get_info(s_audio_hdl, &s_audio_info);
    if (OPRT_OK != rt || 0 == s_audio_info.frame_size || 0 == s_audio_info.sample_tm_ms) {
        PR_ERR("audio get info failed: %d", rt);
        tdl_audio_close(s_audio_hdl);
        return OPRT_COM_ERROR;
    }

    /* 板级配置固定 16k/16bit/mono，不匹配则直接报错，避免写入错误格式的 WAV */
    if (AUDIO_APP_RATE != s_audio_info.sample_rate || 16 != s_audio_info.sample_bits ||
        1 != s_audio_info.sample_ch_num) {
        PR_ERR("audio format mismatch: rate=%u bits=%u ch=%u", (unsigned)s_audio_info.sample_rate,
               (unsigned)s_audio_info.sample_bits, (unsigned)s_audio_info.sample_ch_num);
        tdl_audio_close(s_audio_hdl);
        return OPRT_NOT_SUPPORTED;
    }

    /* 信息读完后立即关链路；真正录音/播放时再开，避免麦克风常开吃 CPU */
    tdl_audio_close(s_audio_hdl);
    s_audio_open = false;

    s_pcm_buf = (uint8_t *)tal_psram_malloc(AUDIO_APP_MAX_BYTES);
    if (NULL == s_pcm_buf) {
        PR_ERR("audio psram malloc %u failed", (unsigned)AUDIO_APP_MAX_BYTES);
        return OPRT_MALLOC_FAILED;
    }

    rt = tal_semaphore_create_init(&s_play_sem, 0, 1);
    if (OPRT_OK != rt) {
        tal_psram_free(s_pcm_buf);
        s_pcm_buf = NULL;
        return rt;
    }

    rt = tal_mutex_create_init(&s_audio_lock);
    if (OPRT_OK != rt) {
        tal_semaphore_release(s_play_sem);
        s_play_sem = NULL;
        tal_psram_free(s_pcm_buf);
        s_pcm_buf = NULL;
        return rt;
    }

    memset(&thrd_cfg, 0, sizeof(thrd_cfg));
    thrd_cfg.stackDepth = 1024 * 4;
    thrd_cfg.priority = THREAD_PRIO_2;
    thrd_cfg.thrdname = "audio_play";
    thrd_cfg.psram_mode = 1;

    rt = tal_thread_create_and_start(&s_play_thrd, NULL, NULL, __audio_play_thread, NULL, &thrd_cfg);
    if (OPRT_OK != rt) {
        PR_ERR("audio play thread create failed: %d", rt);
        tal_semaphore_release(s_play_sem);
        s_play_sem = NULL;
        tal_psram_free(s_pcm_buf);
        s_pcm_buf = NULL;
        return rt;
    }

    s_state = AUDIO_APP_IDLE;
    s_rec_bytes = 0;
    s_rec_active = false;
    s_inited = true;

    /* v0.13 整改 2-C：建立统一音频仲裁（幂等；须在播放线程就绪后、供各声源
     * 提交前完成）。失败不阻断音频基础能力，仅记录日志。 */
    if (ARB_OK != arb_init()) {
        PR_ERR("audio arbiter init failed (fallback: no arbitration)");
    }

    PR_NOTICE("audio ready: %u Hz, frame %u bytes / %u ms (opened on demand)",
              (unsigned)s_audio_info.sample_rate, (unsigned)s_audio_info.frame_size,
              (unsigned)s_audio_info.sample_tm_ms);

    return OPRT_OK;
}

bool audio_app_ready(void)
{
    return s_inited && NULL != s_audio_hdl && NULL != s_pcm_buf;
}

AUDIO_APP_STATE_E audio_app_state(void)
{
    return s_state;
}

int audio_app_start_rec(void)
{
    int rt = OPRT_OK;

    if (!audio_app_ready()) {
        return OPRT_COM_ERROR;
    }

    tal_mutex_lock(s_audio_lock);

    /* 录音会覆盖缓冲，先停掉可能正在进行的播放 */
    if (AUDIO_APP_PLAYING == s_state) {
        s_play_abort = true;
        tdl_audio_play_stop(s_audio_hdl);
    }

    rt = __audio_ensure_open();
    if (OPRT_OK != rt) {
        tal_mutex_unlock(s_audio_lock);
        return rt;
    }

    s_play_abort = true;
    s_rec_bytes = 0;
    s_rec_pending = true; /* 录音开始：缓冲数据待落盘（save_wav 成功才清） */
    s_state = AUDIO_APP_RECORDING;
    s_rec_active = true;

    tal_mutex_unlock(s_audio_lock);

    /* 仲裁（v0.13 2-C）：在释放 audio 锁之后声明录音占用，把当前播放 owner
     * 清掉并通知 PREEMPTED（避免 audio→arbiter 与 arbiter→audio 成环） */
    arb_rec_begin();

    return OPRT_OK;
}

int audio_app_stop_rec(void)
{
    if (!audio_app_ready()) {
        return OPRT_COM_ERROR;
    }

    tal_mutex_lock(s_audio_lock);

    if (AUDIO_APP_RECORDING != s_state) {
        tal_mutex_unlock(s_audio_lock);
        if (AUDIO_APP_READY == s_state) {
            arb_rec_end(); /* 录满自动停（回调改 READY）后 UI 才调 stop_rec：补解除录音占用 */
            return OPRT_OK;
        }
        return OPRT_COM_ERROR;
    }

    s_rec_active = false;
    s_state = AUDIO_APP_READY;
    __audio_close_idle();

    tal_mutex_unlock(s_audio_lock);

    arb_rec_end(); /* 解除录音占用（锁外，避免与仲裁器锁序成环） */

    return OPRT_OK;
}

int audio_app_start_play(void)
{
    int rt = OPRT_OK;

    if (!audio_app_ready()) {
        return OPRT_COM_ERROR;
    }

    tal_mutex_lock(s_audio_lock);

    if (AUDIO_APP_READY != s_state || 0 == s_rec_bytes) {
        tal_mutex_unlock(s_audio_lock);
        return OPRT_COM_ERROR;
    }

    rt = __audio_ensure_open();
    if (OPRT_OK != rt) {
        tal_mutex_unlock(s_audio_lock);
        return rt;
    }

    s_play_abort = false;
    s_state = AUDIO_APP_PLAYING;
    tal_semaphore_post(s_play_sem);

    tal_mutex_unlock(s_audio_lock);

    return OPRT_OK;
}

int audio_app_play_extern(const uint8_t *pcm, uint32_t bytes)
{
    return audio_app_play_extern_vol(pcm, bytes, 100); /* 原语义 = 满档直通 */
}

int audio_app_play_extern_vol(const uint8_t *pcm, uint32_t bytes, uint32_t gain_pct)
{
    int rt = OPRT_OK;

    if (!audio_app_ready() || NULL == pcm || 0 == bytes || bytes > AUDIO_APP_MAX_BYTES) {
        return OPRT_INVALID_PARM;
    }
    if (gain_pct > 100) {
        gain_pct = 100; /* 三档最大即原声：不提供软件放大（防削波失真） */
    }

    tal_mutex_lock(s_audio_lock);

    if (AUDIO_APP_RECORDING == s_state) {
        rt = OPRT_COM_ERROR;          /* 麦克风在用：不抢占 */
    } else if (AUDIO_APP_PLAYING == s_state) {
        rt = OPRT_COM_ERROR;          /* 上一声没播完：调用方下一拍再试 */
    } else {
        rt = __audio_ensure_open();
        if (OPRT_OK == rt) {
            /* pcm == 本缓冲（媒体页就地回放已录音频）时不 memcpy，避免自拷贝 */
            if (pcm != s_pcm_buf) {
                memcpy(s_pcm_buf, pcm, bytes);   /* 复用 PSRAM 缓冲 */
            }
            if (gain_pct < 100) {
                /* 铃声音量缩放（惊艳包 B，B10）：锁内、semaphore post 之前做——
                 * 播放线程还没拿到信号量，与工作线程调用方（pomo/sleepbox 等）
                 * 无竞态。int16 逐样本乘系数 + 钳制防溢出 */
                int16_t *sp = (int16_t *)s_pcm_buf;
                uint32_t n = bytes / 2;

                for (uint32_t i = 0; i < n; i++) {
                    int32_t v = ((int32_t)sp[i] * (int32_t)gain_pct) / 100;

                    if (v > 32767) {
                        v = 32767;
                    } else if (v < -32768) {
                        v = -32768;
                    }
                    sp[i] = (int16_t)v;
                }
            }
            s_rec_bytes = bytes;             /* 播放长度：播放线程按它分帧发送 */
            s_play_gen++;                    /* 新播放代号（旧循环退出不覆盖状态） */
            s_play_abort = false;
            s_state = AUDIO_APP_PLAYING;
            tal_semaphore_post(s_play_sem);  /* 交给现成播放线程 */
        }
    }

    tal_mutex_unlock(s_audio_lock);

    return rt;
}

/**
 * @brief 仲裁器专用：抢占/换曲（v0.13 整改 2-C）
 *
 * 与 play_extern_vol 的差别：允许当前正在 PLAYING 时在锁内 tdl_audio_play_stop
 * 排空旧帧、换上新 PCM、自增代号后重新起播，全程持 audio 锁，无 stop→play 竞态。
 * 旧播放线程被代号变化识别为"已替换"，退出时不会回写状态。
 * 录音中（RECORDING）拒绝——录音独占缓冲，交给仲裁器按录音占用阻塞。
 */
int audio_app_play_replace(const uint8_t *pcm, uint32_t bytes, uint32_t gain_pct)
{
    int rt = OPRT_OK;

    if (!audio_app_ready() || NULL == pcm || 0 == bytes || bytes > AUDIO_APP_MAX_BYTES) {
        return OPRT_INVALID_PARM;
    }
    if (gain_pct > 100) {
        gain_pct = 100;
    }

    tal_mutex_lock(s_audio_lock);

    if (AUDIO_APP_RECORDING == s_state) {
        tal_mutex_unlock(s_audio_lock);
        return OPRT_COM_ERROR; /* 录音中不抢占（缓冲被录音占用） */
    }

    /* 排空旧播放：置 abort + 驱动停帧。旧播放线程随后会因代号不变？
     * ——不，下面自增代号，旧线程以 gen 不等识别为已替换，静默退出 */
    s_play_abort = true;
    tdl_audio_play_stop(s_audio_hdl);

    rt = __audio_ensure_open();
    if (OPRT_OK != rt) {
        tal_mutex_unlock(s_audio_lock);
        return rt;
    }

    if (pcm != s_pcm_buf) {
        memcpy(s_pcm_buf, pcm, bytes);
    }
    if (gain_pct < 100) {
        int16_t *sp = (int16_t *)s_pcm_buf;
        uint32_t n = bytes / 2;

        for (uint32_t i = 0; i < n; i++) {
            int32_t v = ((int32_t)sp[i] * (int32_t)gain_pct) / 100;

            if (v > 32767) {
                v = 32767;
            } else if (v < -32768) {
                v = -32768;
            }
            sp[i] = (int16_t)v;
        }
    }

    s_rec_bytes = bytes;
    s_play_gen++;          /* 新代号：旧播放线程退出时不覆盖本次状态 */
    s_play_abort = false;
    s_state = AUDIO_APP_PLAYING;
    tal_semaphore_post(s_play_sem);

    tal_mutex_unlock(s_audio_lock);

    return OPRT_OK;
}

const uint8_t *audio_app_pcm(uint32_t *len)
{
    if (!audio_app_ready()) {
        if (NULL != len) {
            *len = 0;
        }
        return NULL;
    }
    if (NULL != len) {
        *len = s_rec_bytes;
    }
    return s_pcm_buf;
}

void audio_app_set_play_end_hook(void (*hook)(void))
{
    s_play_end_hook = hook;
}

bool audio_app_rec_pending(void)
{
    AUDIO_APP_STATE_E st = s_state;

    if (AUDIO_APP_RECORDING == st) {
        return true;                                /* 录音中 */
    }
    return (AUDIO_APP_READY == st && s_rec_pending && s_rec_bytes > 0);
}

void audio_app_idle_close(void)
{
    if (!s_inited || NULL == s_audio_lock) {
        return;
    }

    tal_mutex_lock(s_audio_lock);
    if (AUDIO_APP_RECORDING != s_state && AUDIO_APP_PLAYING != s_state) {
        __audio_close_idle();
    }
    tal_mutex_unlock(s_audio_lock);
}

int audio_app_stop_play(void)
{
    if (!audio_app_ready()) {
        return OPRT_COM_ERROR;
    }

    /* 套锁（wave3b INTEGRATION §2.3）：pomo/sleepbox 的工作线程与本函数
     * 并发调停播放，abort 写/驱动停/状态写三步需与锁内改状态的
     * start_rec/start_play/play_extern 互斥，最坏防掐掉刚提交的播放 */
    tal_mutex_lock(s_audio_lock);
    s_play_abort = true;
    tdl_audio_play_stop(s_audio_hdl);

    if (AUDIO_APP_PLAYING == s_state) {
        s_state = AUDIO_APP_READY;
    }
    tal_mutex_unlock(s_audio_lock);

    return OPRT_OK;
}

uint32_t audio_app_bytes(void)
{
    return s_rec_bytes;
}

uint32_t audio_app_ms(void)
{
    if (0 == s_audio_info.sample_rate || 0 == s_audio_info.sample_bits || 0 == s_audio_info.sample_ch_num) {
        return 0;
    }

    /* 每毫秒字节数 = rate * ch * bits/8 / 1000 */
    return s_rec_bytes / (s_audio_info.sample_rate * s_audio_info.sample_ch_num * (s_audio_info.sample_bits / 8) / 1000);
}

uint32_t audio_app_max_ms(void)
{
    return AUDIO_APP_MAX_SEC * 1000;
}

uint16_t audio_app_frame_ms(void)
{
    return (0 != s_audio_info.sample_tm_ms) ? s_audio_info.sample_tm_ms : 20;
}

uint32_t audio_app_rate(void)
{
    return (0 != s_audio_info.sample_rate) ? s_audio_info.sample_rate : AUDIO_APP_RATE;
}

uint16_t audio_app_peak(void)
{
    const int16_t *pcm = (const int16_t *)s_pcm_buf;
    uint32_t samples = s_rec_bytes / 2;
    uint16_t peak = 0;

    if (NULL == pcm) {
        return 0;
    }

    for (uint32_t i = 0; i < samples; i++) {
        int32_t v = pcm[i];

        if (v < 0) {
            v = -v;
        }
        if (v > (int32_t)peak) {
            peak = (uint16_t)v;
        }
    }

    return peak;
}

/**
 * @brief 媒体文件只允许写 TF 卡，内部 LittleFS 仅 8 KB，绝不下发
 */
static bool __audio_dir_usable(const char *dir)
{
    const char *root = fs_app_root();

    if (NULL == dir || '\0' == dir[0] || NULL == root) {
        return false;
    }
    if (FS_APP_STORAGE_TF != fs_app_storage()) {
        return false;
    }

    return (0 == strncmp(dir, root, strlen(root)));
}

int audio_app_save_wav(const char *dir, char *out_path, size_t out_len, uint32_t *out_size)
{
    uint8_t head[AUDIO_APP_WAV_HEAD_LEN];
    TUYA_FILE file = NULL;
    char path[128];
    uint32_t data_len = 0;
    uint32_t offset = 0;
    int rt = OPRT_OK;

    if (!audio_app_ready()) {
        return OPRT_COM_ERROR;
    }
    if (AUDIO_APP_RECORDING == s_state) {
        return OPRT_COM_ERROR;
    }
    if (!__audio_dir_usable(dir)) {
        return OPRT_INVALID_PARM;
    }

    data_len = s_rec_bytes;
    if (0 == data_len) {
        return OPRT_COM_ERROR;
    }

    rt = fs_app_new_path(dir, "rec", "wav", path, sizeof(path));
    if (OPRT_OK != rt) {
        return rt;
    }

    file = tal_fopen(path, "w");
    if (NULL == file) {
        return OPRT_FILE_OPEN_FAILED;
    }

    __make_wav_head(head, data_len, s_audio_info.sample_rate, s_audio_info.sample_ch_num,
                    s_audio_info.sample_bits);

    if (AUDIO_APP_WAV_HEAD_LEN != tal_fwrite(head, AUDIO_APP_WAV_HEAD_LEN, file)) {
        rt = OPRT_COM_ERROR;
        goto __EXIT;
    }

    /* 分块写，避免一次性 640 KB 写入卡住文件系统 */
    while (offset < data_len) {
        uint32_t chunk = data_len - offset;
        int wrote = 0;

        if (chunk > AUDIO_APP_WRITE_CHUNK) {
            chunk = AUDIO_APP_WRITE_CHUNK;
        }

        wrote = tal_fwrite(s_pcm_buf + offset, (int)chunk, file);
        if ((uint32_t)wrote != chunk) {
            rt = OPRT_COM_ERROR;
            goto __EXIT;
        }

        offset += chunk;
    }

__EXIT:
    tal_fclose(file);

    if (OPRT_OK != rt) {
        tal_fs_remove(path);
        return rt;
    }

    if (NULL != out_path && out_len > 0) {
        snprintf(out_path, out_len, "%s", path);
    }
    if (NULL != out_size) {
        *out_size = data_len + AUDIO_APP_WAV_HEAD_LEN;
    }

    /* 成功落盘才清位（失败路径保持 true：数据仍在缓冲，铃声继续让路，
     * 见 wip_wave2 INTEGRATION §4.1 残余场景核查） */
    s_rec_pending = false;

    return OPRT_OK;
}
