/**
 * @file audio_app.c
 * @brief P3 录音/回放实现：16 kHz / 16 bit / 单声道
 *
 * 内存模式（原逻辑）：麦克风回调 memcpy 进 PSRAM 线性缓冲，播放线程分帧
 * tdl_audio_play。
 * 文件模式（长录音，录音机页用）：回调把 PCM 拷进 16KB 环形缓冲（仍只 memcpy），
 * 独立写线程每 10ms 把环里数据按 4KB 写进 TF 文件；开始时先写 44 字节占位
 * WAV 头，停止时 tal_fseek 回 0 回写正确长度再 fsync/关闭。写路径不阻塞
 * 麦克风回调，也不占 LVGL 线程（页面隐藏也不会停写线程，只有停止录音才收尾）。
 * 文件回放：播放线程按 32KB 块从 WAV data 区续读进 s_pcm_buf 连续出声。
 */

#include "audio_app.h"
#include "audio_rec_stream.h"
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
/* 文件停止等待写线程收尾（排空 16KB 环 + 回写头 + fsync）的上限；正常 <200ms */
#define AUDIO_APP_STOP_WAIT_MS 3000
/* tal_fseek whence（POSIX 语义，同 voice_memo.c MEMO_SEEK_* 口径） */
#define AUDIO_APP_SEEK_SET 0
#define AUDIO_APP_SEEK_END 2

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

/* ---------- 文件模式录音状态 ---------- */
/* PSRAM 单块：环形缓冲(16K) + 写块(4K) + 回放首块暂存(32K)；init 时一次分配 */
static uint8_t *s_stream_base = NULL;
static AUDIO_RING_T s_rec_ring;      /* 麦克风回调(生产者) -> 写线程(消费者) */
static uint8_t *s_rec_wr_buf = NULL; /* 写线程出环缓冲 */
static uint8_t *s_stream_stage = NULL; /* 文件回放首块暂存（同时是 audio_app_play_file 提交标记） */
static THREAD_HANDLE s_rec_thrd = NULL; /* 文件录音写线程（常驻，空闲等信号量） */
static SEM_HANDLE s_rec_sem = NULL;

static volatile bool s_rec_file_mode = false; /* 当前/最近一次录音是文件模式 */
static char s_rec_path[128] = {0};            /* 文件模式录音路径（fs_app_new_path 产物） */
static volatile uint32_t s_rec_file_len = 0;  /* 文件模式有效片段的 PCM 字节数 */
static volatile uint16_t s_rec_peak = 0;      /* 文件模式峰值（写线程边写边统计） */
static volatile uint32_t s_rec_limit_bytes = 0; /* 本次文件录音字节上限（上限/卡余量取小） */
static volatile bool s_rec_stop_req = false;  /* 写线程：停止并收尾请求 */
static volatile AUDIO_APP_REC_STOP_E s_rec_stop_reason = AUDIO_APP_REC_STOP_NONE;
static volatile bool s_rec_session_done = true; /* stop_rec 轮询收尾完成用 */
static volatile bool s_rec_io_err = false;    /* 写卡失败（停止后保留已写部分） */
static TUYA_FILE s_rec_wr_file = NULL;        /* 写线程独占的文件句柄 */
static uint32_t s_rec_file_written = 0;       /* 写线程私有的已写 PCM 字节数 */

/* ---------- 文件流式回放状态（audio lock 内读写） ---------- */
/* play_file 提交前登记 pending；play_extern/play_replace 在锁内按 pcm==s_stream_stage
 * 识别并接管为本次播放代的流源（避免与其它声源并发提交混淆） */
static bool s_stream_pending = false;
static char s_stream_pending_path[128] = {0};
static uint32_t s_stream_pending_remain = 0;
static uint32_t s_stream_gen = 0;     /* 流源所属播放代号；0=非流源 */
static char s_stream_path[128] = {0}; /* 供播放线程段开始快照的路径 */
static uint32_t s_stream_remain = 0;   /* 首块之后文件数据区剩余字节 */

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
static bool __audio_dir_usable(const char *dir);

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
 * @brief 生成 44 字节标准 PCM WAV 头（实现在 audio_rec_stream.c，便于主机测试）
 */
static void __make_wav_head(uint8_t *head, uint32_t data_len, uint32_t rate, uint16_t ch, uint16_t bits)
{
    audio_wav_head_make(head, data_len, rate, ch, bits);
}

/**
 * @brief 麦克风回调：仅 memcpy / 环形索引更新，不做 LVGL / 文件 IO
 *
 * 内存模式：拷进 s_pcm_buf（原行为不变，满 20s 置 READY）。
 * 文件模式：拷进 s_rec_ring，由写线程异步落盘；超上限/环满只置停止请求与
 * 原因（由写线程排空、回写头后置 READY），回调里不碰文件/不开关设备。
 */
static void __audio_mic_cb(TDL_AUDIO_FRAME_FORMAT_E type, TDL_AUDIO_STATUS_E status, uint8_t *data, uint32_t len)
{
    uint32_t used = 0;
    uint32_t room = 0;

    (void)status;

    if (TDL_AUDIO_FRAME_FORMAT_PCM != type || NULL == data || 0 == len) {
        return;
    }
    if (!s_rec_active || AUDIO_APP_RECORDING != s_state) {
        return;
    }

    if (s_rec_file_mode) {
        uint32_t accept = len;
        uint32_t remain = 0;

        /* 文件上限（2 小时，230.4MB，或卡余量）裁剪；16bit 采样对齐到偶数字节 */
        if (s_rec_bytes >= s_rec_limit_bytes) {
            remain = 0;
        } else {
            remain = s_rec_limit_bytes - s_rec_bytes;
        }
        if (accept > remain) {
            accept = remain;
        }
        accept &= ~1u;
        if (0 == accept) {
            s_rec_active = false;
            s_rec_stop_req = true;
            if (AUDIO_APP_REC_STOP_NONE == s_rec_stop_reason) {
                s_rec_stop_reason = AUDIO_APP_REC_STOP_MAX_DUR;
            }
            return;
        }

        /* 环满：不丢最旧（会在 WAV 中间留空洞/错位），置错误停止并保留已写部分 */
        if (audio_ring_free(&s_rec_ring) < accept) {
            s_rec_active = false;
            s_rec_stop_req = true;
            if (AUDIO_APP_REC_STOP_NONE == s_rec_stop_reason) {
                s_rec_stop_reason = AUDIO_APP_REC_STOP_RING;
            }
            return;
        }
        (void)audio_ring_push(&s_rec_ring, data, accept);
        s_rec_bytes += accept;
        if (s_rec_bytes >= s_rec_limit_bytes) {
            s_rec_active = false;
            s_rec_stop_req = true;
            if (AUDIO_APP_REC_STOP_NONE == s_rec_stop_reason) {
                s_rec_stop_reason = AUDIO_APP_REC_STOP_MAX_DUR;
            }
        }
        return;
    }

    if (NULL == s_pcm_buf) {
        return;
    }

    used = s_rec_bytes;
    if (used >= AUDIO_APP_MAX_BYTES) {
        s_rec_active = false;
        s_state = AUDIO_APP_READY;
        if (AUDIO_APP_REC_STOP_NONE == s_rec_stop_reason) {
            s_rec_stop_reason = AUDIO_APP_REC_STOP_MAX_DUR;
        }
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
        if (AUDIO_APP_REC_STOP_NONE == s_rec_stop_reason) {
            s_rec_stop_reason = AUDIO_APP_REC_STOP_MAX_DUR;
        }
    }
}

/**
 * @brief 文件流式回放：在 audio 锁内挂接流源（仅当本次 PCM 就是 audio_app_play_file
 *        放进暂存缓冲的首块时接管，其它声源的 pcm 不会误接管）
 */
static void __stream_attach_locked(const uint8_t *pcm)
{
    s_stream_gen = 0;
    s_stream_path[0] = '\0';
    s_stream_remain = 0;
    if (s_stream_pending && NULL != s_stream_stage && pcm == s_stream_stage) {
        s_stream_gen = s_play_gen;
        snprintf(s_stream_path, sizeof(s_stream_path), "%s", s_stream_pending_path);
        s_stream_remain = s_stream_pending_remain;
        s_stream_pending = false;
    }
}

/**
 * @brief 把环形缓冲数据抽到写块并写入文件（写线程专用）
 *
 * 非停止态只在攒够 AUDIO_APP_STREAM_WRITE_CHUNK(4KB) 时写，减少 FAT 写次数
 * （4KB=128ms 音频，16KB 环留 4 倍余量）；停止请求时把剩余排空。
 * 写失败（拔卡/卡满/IO 错）置 IO 停止并保留已写部分。
 */
static void __stream_drain(void)
{
    uint32_t used = audio_ring_used(&s_rec_ring);

    while (!s_rec_io_err && (used >= AUDIO_APP_STREAM_WRITE_CHUNK || (s_rec_stop_req && used > 0))) {
        uint32_t n = audio_ring_pop(&s_rec_ring, s_rec_wr_buf, AUDIO_APP_STREAM_WRITE_CHUNK);
        int w = 0;

        if (0 == n) {
            break;
        }
        if (NULL == s_rec_wr_file) {
            s_rec_io_err = true;
            s_rec_stop_req = true;
            if (AUDIO_APP_REC_STOP_NONE == s_rec_stop_reason) {
                s_rec_stop_reason = AUDIO_APP_REC_STOP_IO;
            }
            break;
        }
        /* 峰值统计放写线程（麦克风回调保持只 memcpy 的约定） */
        {
            const int16_t *pcm = (const int16_t *)s_rec_wr_buf;
            uint32_t samples = n / 2;
            uint16_t peak = s_rec_peak;

            for (uint32_t i = 0; i < samples; i++) {
                int32_t v = pcm[i];

                if (v < 0) {
                    v = -v;
                }
                if (v > (int32_t)peak) {
                    peak = (uint16_t)v;
                }
            }
            s_rec_peak = peak;
        }

        w = tal_fwrite(s_rec_wr_buf, (int)n, s_rec_wr_file);
        if (w > 0) {
            s_rec_file_written += (uint32_t)w;
        }
        if ((int)n != w) {
            PR_ERR("rec file write failed: %d/%u", w, (unsigned)n);
            s_rec_io_err = true;
            s_rec_active = false;
            s_rec_stop_req = true;
            if (AUDIO_APP_REC_STOP_NONE == s_rec_stop_reason) {
                s_rec_stop_reason = AUDIO_APP_REC_STOP_IO;
            }
            break;
        }
        used = audio_ring_used(&s_rec_ring);
    }
}

/**
 * @brief 文件录音收尾：回写 WAV 头长度、fsync、关闭文件、置 READY
 *
 * 只在写线程调用。空文件（0 数据，如刚开录立刻停或首块写就失败）删除并清路径
 * （不留 0 字节垃圾文件）；有数据则保留已写部分并回写头。
 */
static void __stream_finalize(void)
{
    uint8_t head[AUDIO_APP_WAV_HEAD_LEN];
    uint32_t written = s_rec_file_written;
    TUYA_FILE f = s_rec_wr_file;

    if (NULL != f) {
        if (written > 0) {
            /* 占位头在文件开头，回 0 回写最终长度后再回到末尾（POSIX 语义：
             * tal_fseek 返回 0 成功，同 camera_app/voice_memo 用法） */
            __make_wav_head(head, written, s_audio_info.sample_rate, s_audio_info.sample_ch_num,
                            s_audio_info.sample_bits);
            if (0 != tal_fseek(f, 0, AUDIO_APP_SEEK_SET)) {
                PR_ERR("rec file seek head failed");
            } else if (AUDIO_APP_WAV_HEAD_LEN != tal_fwrite(head, AUDIO_APP_WAV_HEAD_LEN, f)) {
                PR_ERR("rec file head rewrite failed");
            }
            (void)tal_fseek(f, 0, AUDIO_APP_SEEK_END);
            (void)tal_fsync(f);
        }
        tal_fclose(f);
        s_rec_wr_file = NULL;
    }

    if (0 == written && '\0' != s_rec_path[0]) {
        /* 0 字节无有效内容：删掉空文件，不当作可回放片段（保留 file_mode 标志
         * 让 UI 仍能识别这是文件模式录音并显示停止原因） */
        (void)tal_fs_remove(s_rec_path);
        s_rec_path[0] = '\0';
        PR_WARN("rec file removed: no data (reason=%d)", (int)s_rec_stop_reason);
    }

    tal_mutex_lock(s_audio_lock);
    s_rec_bytes = written;
    s_rec_file_len = written;
    s_rec_active = false;
    s_rec_session_done = true;
    if (AUDIO_APP_RECORDING == s_state) {
        s_state = AUDIO_APP_READY;
    }
    if (AUDIO_APP_RECORDING != s_state && AUDIO_APP_PLAYING != s_state) {
        __audio_close_idle();
    }
    tal_mutex_unlock(s_audio_lock);

    /* 录音占用解除（锁外，避免 audio->arbiter 锁序成环）；自动停止后 UI 未调
     * stop_rec 也能直接回放/被其它声源占用 */
    arb_rec_end();

    PR_NOTICE("rec file done: %s, %u bytes, reason=%d",
              ('\0' != s_rec_path[0]) ? s_rec_path : "(none)", (unsigned)written,
              (int)s_rec_stop_reason);
}

/**
 * @brief 文件录音写线程（常驻）：空闲等信号量，会话内每 10ms 抽环写卡
 *
 * 选独立写线程而不是录音机页的 100ms LVGL 定时器：写卡/fsync 最长可达百毫秒
 * 级，放 LVGL 线程会卡界面；且页面隐藏/切页后定时器即停，写线程归 audio_app
 * 管理，录音状态机收尾（排空环 + 回写头）与 UI 生命周期解耦。
 */
static void __audio_rec_thread(void *arg)
{
    (void)arg;

    while (1) {
        uint32_t last_space_ms = 0;

        tal_semaphore_wait_forever(s_rec_sem);
        last_space_ms = (uint32_t)tal_system_get_millisecond();

        while (!s_rec_stop_req) {
            uint32_t now = 0;
            uint64_t total = 0;
            uint64_t free_bytes = 0;

            __stream_drain();
            if (s_rec_stop_req) {
                break;
            }
            now = (uint32_t)tal_system_get_millisecond();
            if ((uint32_t)(now - last_space_ms) >= 1000) {
                /* 每 1s 复核卡余量：低于预留余量提前停（卡被其它写入占满也兜住） */
                last_space_ms = now;
                if (0 == fs_app_space(&total, &free_bytes) &&
                    free_bytes < (uint64_t)AUDIO_APP_TF_RESERVE_BYTES) {
                    s_rec_active = false;
                    s_rec_stop_req = true;
                    if (AUDIO_APP_REC_STOP_NONE == s_rec_stop_reason) {
                        s_rec_stop_reason = AUDIO_APP_REC_STOP_SPACE;
                    }
                    break;
                }
            }
            tal_system_sleep(10);
        }

        /* 收尾：把环里剩余数据写完，再回写 WAV 头/fsync/关闭/置 READY */
        __stream_drain();
        __stream_finalize();
    }
}

/**
 * @brief 播放线程：分帧 tdl_audio_play，可被 s_play_abort 打断
 *
 * 文件回放：段开始时若代号匹配流源（s_stream_gen == gen），首块播完后按
 * AUDIO_APP_FILE_PLAY_CHUNK 从 WAV data 区续读，直到文件 EOF；读块持 audio
 * 锁，与 play_replace/play_extern 的 memcpy 串行，避免旧段读覆盖新段 PCM。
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
        bool stream = false;
        uint32_t stream_remain = 0;
        char stream_path[128] = {0};
        TUYA_FILE sf = NULL;

        tal_semaphore_wait_forever(s_play_sem);

        /* 段开始：在锁内快照本次播放参数（代号/长度及文件流信息）。流源只在
         * 代号匹配时采用——被替换的旧段拿不到新段的路径/剩余量 */
        if (NULL == s_audio_lock) {
            continue;
        }
        tal_mutex_lock(s_audio_lock);
        if (NULL == s_audio_hdl || NULL == s_pcm_buf) {
            tal_mutex_unlock(s_audio_lock);
            continue;
        }
        gen = s_play_gen;
        total = s_rec_bytes;
        frame = (0 != s_audio_info.frame_size) ? s_audio_info.frame_size : 640;
        if (s_stream_gen == gen && '\0' != s_stream_path[0]) {
            stream = true;
            snprintf(stream_path, sizeof(stream_path), "%s", s_stream_path);
            stream_remain = s_stream_remain;
        }
        tal_mutex_unlock(s_audio_lock);

        offset = 0;

        if (stream) {
            /* 首块已在 s_pcm_buf（total 字节），续读从 44+total 处接上 */
            sf = tal_fopen(stream_path, "r");
            if (NULL == sf ||
                0 != tal_fseek(sf, (int64_t)AUDIO_APP_WAV_HEAD_LEN + (int64_t)total, AUDIO_APP_SEEK_SET)) {
                if (NULL != sf) {
                    tal_fclose(sf);
                    sf = NULL;
                }
                stream_remain = 0; /* 文件打不开/定位失败：只播首块 */
            }
        }

        while (!s_play_abort && s_play_gen == gen) {
            if (offset >= total) {
                uint32_t want = stream_remain;
                int got = 0;

                if (!stream || NULL == sf || 0 == stream_remain) {
                    break; /* 本段播完（文件到 EOF） */
                }
                if (want > AUDIO_APP_FILE_PLAY_CHUNK) {
                    want = AUDIO_APP_FILE_PLAY_CHUNK;
                }
                tal_mutex_lock(s_audio_lock);
                if (s_play_abort || s_play_gen != gen) {
                    tal_mutex_unlock(s_audio_lock);
                    break;
                }
                got = tal_fread(s_pcm_buf, (int)want, sf);
                tal_mutex_unlock(s_audio_lock);
                if (got <= 0) {
                    break; /* 读失败/拔卡：以已播部分结束 */
                }
                stream_remain -= (uint32_t)got;
                total = (uint32_t)got;
                offset = 0;
                continue;
            }
            {
                uint32_t send = total - offset;

                if (send > frame) {
                    send = frame;
                }
                if (OPRT_OK != tdl_audio_play(s_audio_hdl, s_pcm_buf + offset, send)) {
                    break;
                }
                offset += send;
            }
        }

        if (NULL != sf) {
            tal_fclose(sf);
            sf = NULL;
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
                if (token == s_play_gen && s_stream_gen == token) {
                    /* 当前代流源结束/被停：清掉流状态，下次播放重新判定 */
                    s_stream_gen = 0;
                    s_stream_path[0] = '\0';
                    s_stream_remain = 0;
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

    /* 流式录音/文件回放用的 PSRAM 单块：环形缓冲(16K) + 写块(4K) + 回放首块(32K) */
    s_stream_base = (uint8_t *)tal_psram_malloc(AUDIO_APP_STREAM_RING_BYTES +
                                                AUDIO_APP_STREAM_WRITE_CHUNK +
                                                AUDIO_APP_FILE_PLAY_CHUNK);
    if (NULL == s_stream_base) {
        PR_ERR("audio stream psram malloc failed");
        tal_psram_free(s_pcm_buf);
        s_pcm_buf = NULL;
        return OPRT_MALLOC_FAILED;
    }
    s_rec_wr_buf = s_stream_base + AUDIO_APP_STREAM_RING_BYTES;
    s_stream_stage = s_rec_wr_buf + AUDIO_APP_STREAM_WRITE_CHUNK;

    rt = tal_semaphore_create_init(&s_play_sem, 0, 1);
    if (OPRT_OK != rt) {
        tal_psram_free(s_stream_base);
        s_stream_base = NULL;
        tal_psram_free(s_pcm_buf);
        s_pcm_buf = NULL;
        return rt;
    }

    rt = tal_semaphore_create_init(&s_rec_sem, 0, 1);
    if (OPRT_OK != rt) {
        tal_semaphore_release(s_play_sem);
        s_play_sem = NULL;
        tal_psram_free(s_stream_base);
        s_stream_base = NULL;
        tal_psram_free(s_pcm_buf);
        s_pcm_buf = NULL;
        return rt;
    }

    rt = tal_mutex_create_init(&s_audio_lock);
    if (OPRT_OK != rt) {
        tal_semaphore_release(s_rec_sem);
        s_rec_sem = NULL;
        tal_semaphore_release(s_play_sem);
        s_play_sem = NULL;
        tal_psram_free(s_stream_base);
        s_stream_base = NULL;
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
        tal_semaphore_release(s_rec_sem);
        s_rec_sem = NULL;
        tal_semaphore_release(s_play_sem);
        s_play_sem = NULL;
        tal_psram_free(s_stream_base);
        s_stream_base = NULL;
        tal_psram_free(s_pcm_buf);
        s_pcm_buf = NULL;
        return rt;
    }

    /* 文件录音写线程：常驻等信号量，空闲不占 CPU */
    memset(&thrd_cfg, 0, sizeof(thrd_cfg));
    thrd_cfg.stackDepth = 1024 * 4;
    thrd_cfg.priority = THREAD_PRIO_2;
    thrd_cfg.thrdname = "audio_rec";
    thrd_cfg.psram_mode = 1;

    rt = tal_thread_create_and_start(&s_rec_thrd, NULL, NULL, __audio_rec_thread, NULL, &thrd_cfg);
    if (OPRT_OK != rt) {
        PR_ERR("audio rec thread create failed: %d", rt);
        tal_semaphore_release(s_rec_sem);
        s_rec_sem = NULL;
        tal_semaphore_release(s_play_sem);
        s_play_sem = NULL;
        tal_psram_free(s_stream_base);
        s_stream_base = NULL;
        tal_psram_free(s_pcm_buf);
        s_pcm_buf = NULL;
        return rt;
    }

    s_state = AUDIO_APP_IDLE;
    s_rec_bytes = 0;
    s_rec_active = false;
    s_rec_session_done = true;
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

    /* 文件模式录音进行中不允许被内存模式顶掉（写线程还在收尾/写卡） */
    if (s_rec_file_mode && NULL != s_rec_wr_file) {
        tal_mutex_unlock(s_audio_lock);
        return OPRT_COM_ERROR;
    }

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
    /* 清掉上一次文件模式片段信息（内存模式数据在 s_pcm_buf，不走文件） */
    s_rec_file_mode = false;
    s_rec_path[0] = '\0';
    s_rec_file_len = 0;
    s_rec_peak = 0;
    s_rec_stop_req = false;
    s_rec_stop_reason = AUDIO_APP_REC_STOP_NONE;
    s_stream_pending = false;
    s_stream_gen = 0;
    s_stream_path[0] = '\0';
    s_stream_remain = 0;
    s_state = AUDIO_APP_RECORDING;
    s_rec_active = true;

    tal_mutex_unlock(s_audio_lock);

    /* 仲裁（v0.13 2-C）：在释放 audio 锁之后声明录音占用，把当前播放 owner
     * 清掉并通知 PREEMPTED（避免 audio→arbiter 与 arbiter→audio 成环） */
    arb_rec_begin();

    return OPRT_OK;
}

int audio_app_start_rec_file(const char *dir)
{
    uint8_t head[AUDIO_APP_WAV_HEAD_LEN];
    char path[128] = {0};
    TUYA_FILE f = NULL;
    uint64_t total = 0;
    uint64_t free_bytes = 0;
    uint32_t limit = AUDIO_APP_FILE_MAX_BYTES;
    int rt = OPRT_OK;

    if (!audio_app_ready()) {
        return OPRT_COM_ERROR;
    }
    if (!__audio_dir_usable(dir)) {
        return OPRT_INVALID_PARM; /* 非 TF 根目录下：调用方退回内存模式 */
    }
    if (AUDIO_APP_RECORDING == s_state || NULL != s_rec_wr_file) {
        return OPRT_COM_ERROR;
    }

    /* 空间估算：扣除预留余量后不足最小可录值则不开文件模式（退内存 20s） */
    if (0 == fs_app_space(&total, &free_bytes)) {
        limit = audio_rec_plan_limit(AUDIO_APP_FILE_MAX_BYTES, free_bytes, AUDIO_APP_TF_RESERVE_BYTES,
                                     AUDIO_APP_FILE_MIN_BYTES);
        if (0 == limit) {
            PR_WARN("tf space too low (free=%llu), fallback to memory mode",
                    (unsigned long long)free_bytes);
            return OPRT_COM_ERROR;
        }
    }

    rt = fs_app_new_path(dir, "rec", "wav", path, sizeof(path));
    if (OPRT_OK != rt) {
        return rt;
    }

    f = tal_fopen(path, "w");
    if (NULL == f) {
        return OPRT_FILE_OPEN_FAILED;
    }

    /* 先写占位头（data 长度 0），停止时回写最终长度（见 __stream_finalize） */
    __make_wav_head(head, 0, s_audio_info.sample_rate, s_audio_info.sample_ch_num,
                    s_audio_info.sample_bits);
    if (AUDIO_APP_WAV_HEAD_LEN != tal_fwrite(head, AUDIO_APP_WAV_HEAD_LEN, f)) {
        tal_fclose(f);
        (void)tal_fs_remove(path);
        return OPRT_COM_ERROR;
    }

    tal_mutex_lock(s_audio_lock);

    if (AUDIO_APP_PLAYING == s_state) {
        s_play_abort = true;
        tdl_audio_play_stop(s_audio_hdl);
    }

    rt = __audio_ensure_open();
    if (OPRT_OK != rt) {
        tal_mutex_unlock(s_audio_lock);
        tal_fclose(f);
        (void)tal_fs_remove(path);
        return rt;
    }

    s_play_abort = true;
    s_rec_wr_file = f;
    s_rec_file_written = 0;
    s_rec_io_err = false;
    s_rec_limit_bytes = limit;
    s_rec_stop_req = false;
    s_rec_stop_reason = AUDIO_APP_REC_STOP_NONE;
    s_rec_session_done = false;
    s_rec_bytes = 0;
    s_rec_file_len = 0;
    s_rec_peak = 0;
    s_rec_file_mode = true;
    s_rec_pending = false; /* 文件模式边录边落盘，无需 save_wav 待保存位 */
    snprintf(s_rec_path, sizeof(s_rec_path), "%s", path);
    audio_ring_init(&s_rec_ring, s_stream_base, AUDIO_APP_STREAM_RING_BYTES);
    s_stream_pending = false;
    s_stream_gen = 0;
    s_stream_path[0] = '\0';
    s_stream_remain = 0;
    s_state = AUDIO_APP_RECORDING;
    s_rec_active = true; /* 所有状态就绪后才放行麦克风回调写入 */

    tal_mutex_unlock(s_audio_lock);

    /* 唤醒写线程；锁外声明录音占用（同 start_rec 口径） */
    tal_semaphore_post(s_rec_sem);
    arb_rec_begin();

    PR_NOTICE("rec file start: %s (limit=%u bytes)", path, (unsigned)limit);
    return OPRT_OK;
}

int audio_app_stop_rec(void)
{
    bool wait_file = false;

    if (!audio_app_ready()) {
        return OPRT_COM_ERROR;
    }

    tal_mutex_lock(s_audio_lock);

    if (AUDIO_APP_RECORDING != s_state) {
        bool was_ready = (AUDIO_APP_READY == s_state);

        tal_mutex_unlock(s_audio_lock);
        if (was_ready) {
            arb_rec_end(); /* 录满/自动停（回调或写线程改 READY）后 UI 才调 stop_rec：补解除录音占用 */
            return OPRT_OK;
        }
        return OPRT_COM_ERROR;
    }

    s_rec_active = false;
    if (s_rec_file_mode) {
        /* 文件模式：置停止请求，写线程负责排空环/回写头/关文件/置 READY；
         * 这里先停麦克风链路省资源，随后锁外等收尾完成（文件已可回放） */
        if (AUDIO_APP_REC_STOP_NONE == s_rec_stop_reason) {
            s_rec_stop_reason = AUDIO_APP_REC_STOP_USER;
        }
        s_rec_stop_req = true;
        wait_file = true;
        __audio_close_idle();
    } else {
        s_state = AUDIO_APP_READY;
        __audio_close_idle();
    }

    tal_mutex_unlock(s_audio_lock);

    if (wait_file) {
        uint32_t t0 = (uint32_t)tal_system_get_millisecond();

        /* 轮询写线程收尾完成（正常 <200ms；上限 3s 防御卡死） */
        while (!s_rec_session_done &&
               (uint32_t)(tal_system_get_millisecond() - t0) < AUDIO_APP_STOP_WAIT_MS) {
            tal_system_sleep(5);
        }
        if (!s_rec_session_done) {
            PR_ERR("rec file finalize wait timeout (%ums)", (unsigned)(tal_system_get_millisecond() - t0));
            return OPRT_COM_ERROR;
        }
    }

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

    if (AUDIO_APP_READY != s_state || 0 == s_rec_bytes || s_rec_file_mode) {
        /* 文件模式片段不在 s_pcm_buf（无整段缓冲），必须走 audio_app_play_file */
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
            __stream_attach_locked(pcm);     /* 文件回放首块：挂接流源（仅暂存块命中才接管） */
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
    __stream_attach_locked(pcm); /* 文件回放首块：挂接流源；其它声源提交则清掉旧流源 */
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
    if (s_rec_file_mode) {
        /* 文件模式没有整段缓冲（数据在卡上），调用方必须走 audio_app_play_file；
         * 返回 NULL/0 避免把 s_pcm_buf 里的播放残留当录音播出去（arbiter 的
         * same_buf 判定也靠 NULL 识别为"非就地录音"） */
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
    if (s_rec_file_mode) {
        /* 文件模式边录边落盘，停止后文件即最终产物：无需 save_wav 待保存位，
         * 其它声源/铃声可直接占用（不会破坏卡上文件） */
        return false;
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
    /* 文件模式已停片段：播放线程/其它声源 play_extern 会用 s_rec_bytes 记播放
     * 长度，故文件片段长度单存 s_rec_file_len，片段 READY/PLAYING 期间仍准确 */
    if (s_rec_file_mode && s_rec_file_len > 0) {
        return s_rec_file_len;
    }
    return s_rec_bytes;
}

uint32_t audio_app_ms(void)
{
    uint32_t bytes = audio_app_bytes();

    if (0 == s_audio_info.sample_rate || 0 == s_audio_info.sample_bits || 0 == s_audio_info.sample_ch_num) {
        return 0;
    }

    /* 每毫秒字节数 = rate * ch * bits/8 / 1000 */
    return bytes / (s_audio_info.sample_rate * s_audio_info.sample_ch_num * (s_audio_info.sample_bits / 8) / 1000);
}

uint32_t audio_app_max_ms(void)
{
    return AUDIO_APP_MAX_SEC * 1000;
}

uint32_t audio_app_file_max_ms(void)
{
    return AUDIO_APP_FILE_MAX_SEC * 1000;
}

bool audio_app_rec_is_file_mode(void)
{
    return s_rec_file_mode;
}

const char *audio_app_rec_file(void)
{
    if (!s_rec_file_mode || '\0' == s_rec_path[0]) {
        return NULL;
    }
    return s_rec_path;
}

AUDIO_APP_REC_STOP_E audio_app_rec_stop_reason(void)
{
    return s_rec_stop_reason;
}

int audio_app_play_file(const char *path)
{
    uint8_t head[AUDIO_APP_WAV_HEAD_LEN];
    TUYA_FILE f = NULL;
    uint32_t data_len = 0;
    uint32_t rate = 0;
    uint16_t ch = 0;
    uint16_t bits = 0;
    uint32_t first = 0;
    int64_t end = 0;
    int rt = 0;

    if (!audio_app_ready() || NULL == path || '\0' == path[0] || NULL == s_stream_stage) {
        return OPRT_INVALID_PARM;
    }
    if (AUDIO_APP_RECORDING == s_state) {
        return OPRT_COM_ERROR; /* 录音中不抢（与 play_extern 口径一致） */
    }

    f = tal_fopen(path, "r");
    if (NULL == f) {
        return OPRT_FILE_OPEN_FAILED;
    }
    if (AUDIO_APP_WAV_HEAD_LEN != tal_fread(head, AUDIO_APP_WAV_HEAD_LEN, f) ||
        !audio_wav_head_parse(head, &data_len, &rate, &ch, &bits) || AUDIO_APP_RATE != rate ||
        1 != ch || 16 != bits) {
        tal_fclose(f);
        return OPRT_NOT_SUPPORTED; /* 非本设备 44B 标准 WAV（同 voice_memo 校验口径） */
    }

    /* data 声称长度与实际文件大小对账取小者：外部截断/写卡失败的半截文件
     * 不越界读，按可读部分播 */
    if (0 != tal_fseek(f, 0, AUDIO_APP_SEEK_END)) {
        tal_fclose(f);
        return OPRT_COM_ERROR;
    }
    end = tal_ftell(f);
    if (end < (int64_t)AUDIO_APP_WAV_HEAD_LEN) {
        tal_fclose(f);
        return OPRT_NOT_SUPPORTED;
    }
    if (data_len > (uint32_t)(end - AUDIO_APP_WAV_HEAD_LEN)) {
        data_len = (uint32_t)(end - AUDIO_APP_WAV_HEAD_LEN);
    }
    data_len &= ~1u; /* 16bit 采样对齐 */
    if (0 == data_len) {
        tal_fclose(f);
        return OPRT_COM_ERROR;
    }
    if (0 != tal_fseek(f, AUDIO_APP_WAV_HEAD_LEN, AUDIO_APP_SEEK_SET)) {
        tal_fclose(f);
        return OPRT_COM_ERROR;
    }

    /* 首块读进暂存缓冲（它同时是"本次提交属于文件流"的识别标记） */
    first = data_len;
    if (first > AUDIO_APP_FILE_PLAY_CHUNK) {
        first = AUDIO_APP_FILE_PLAY_CHUNK;
    }
    if ((int)first != tal_fread(s_stream_stage, (int)first, f)) {
        tal_fclose(f);
        return OPRT_COM_ERROR;
    }
    tal_fclose(f);
    f = NULL;

    tal_mutex_lock(s_audio_lock);
    if (AUDIO_APP_RECORDING == s_state) {
        tal_mutex_unlock(s_audio_lock);
        return OPRT_COM_ERROR;
    }
    s_stream_pending = true;
    snprintf(s_stream_pending_path, sizeof(s_stream_pending_path), "%s", path);
    s_stream_pending_remain = data_len - first;
    tal_mutex_unlock(s_audio_lock);

    /* 经统一仲裁提交：owner=ARB_SRC_RECPLAY(prio MEDIA)，占用/抢占/释放
     * 沿用既有机制（arb_release/play_replace 都能打断，播放线程自行关文件） */
    rt = arb_request(ARB_SRC_RECPLAY, ARB_PRIO_MEDIA, s_stream_stage, first, 100, NULL, NULL);
    if (ARB_OK != rt) {
        tal_mutex_lock(s_audio_lock);
        s_stream_pending = false;
        tal_mutex_unlock(s_audio_lock);
        PR_ERR("play file submit failed: %d (%s)", rt, path);
        return (ARB_BUSY == rt) ? OPRT_COM_ERROR : OPRT_INVALID_PARM;
    }

    PR_NOTICE("play file %s: %u bytes", path, (unsigned)data_len);
    return OPRT_OK;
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

    if (s_rec_file_mode) {
        /* 文件模式数据不在 s_pcm_buf：峰值由写线程边写边统计（s_rec_peak） */
        return s_rec_peak;
    }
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
    if (s_rec_file_mode) {
        /* 文件模式录音已直接落盘（无 s_pcm_buf 副本）：save_wav 只服务内存
         * 模式调用方（voice_memo/tf_check/录音机页无卡分支），文件模式走
         * audio_app_rec_file()/audio_app_play_file() */
        return OPRT_NOT_SUPPORTED;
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
