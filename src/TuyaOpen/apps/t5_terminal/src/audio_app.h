/**
 * @file audio_app.h
 * @brief P3 录音/回放：16 kHz / 16 bit / 单声道
 *
 * 两种录音模式（按调用方选择）：
 *   - 内存模式（audio_app_start_rec）：录进 PSRAM 缓冲，上限 AUDIO_APP_MAX_SEC
 *     （20s），voice_memo/留言机/自测等既有链路沿用，行为不变；
 *   - 文件模式（audio_app_start_rec_file）：TF 卡可写时边录边写卡（环形缓冲 +
 *     写线程），上限 AUDIO_APP_FILE_MAX_SEC（2 小时，230.4MB），供录音机页长录音用；
 *     TF 不可写/空间不足时返回错误由调用方退回内存模式。
 */

#ifndef __AUDIO_APP_H__
#define __AUDIO_APP_H__

#include "tal_api.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_APP_RATE      16000
/* v0.13：上限从 10s 提到 20s（640KB）。录音逻辑自身限 10s 不受影响；
 * 放宽是为容纳 TTS 60 字约 15s PCM（约 480KB，设计 §6），原 320KB 会导致
 * play_extern 直接失败（audio_app.c bytes > MAX_BYTES 拒绝）。PSRAM 空闲
 * ~6.4MB，640KB 单缓冲（录音/播放互斥）无压力。 */
#define AUDIO_APP_MAX_SEC   20
#define AUDIO_APP_MAX_BYTES (AUDIO_APP_RATE * 2 * AUDIO_APP_MAX_SEC)

/* 文件模式（流式写卡）上限：2 小时（16k/16bit/mono = 230.4MB），可按需调整。
 * 改动后 UI 计时（分:秒.十分秒）与空间限额计算自动跟随，无需改其它文件。
 * 长度字段均用 uint32_t（230.4MB 远小于 4GB，WAV RIFF/data 长度不溢出）。 */
#define AUDIO_APP_FILE_MAX_SEC      7200
#define AUDIO_APP_FILE_MAX_BYTES    (AUDIO_APP_RATE * 2 * AUDIO_APP_FILE_MAX_SEC)

/* 录音环形缓冲：16KB = 512ms（32 字节/毫秒）。麦克风回调只 memcpy 进环，写线程
 * 每 10ms 抽 4KB 落盘（实测 4KB 写卡 ~30ms，128ms 产 4KB，余量充足）；只有写线程
 * 卡住 >512ms 才会满，满时按"置错误停止并保留已写部分"处理（不丢最旧，避免
 * WAV 中间出现断帧/错位）。 */
#define AUDIO_APP_STREAM_RING_BYTES  (16 * 1024)
#define AUDIO_APP_STREAM_WRITE_CHUNK (4 * 1024)

/* 文件回放单次读块：32KB = 1s。驱动播放队列仅 8 帧×20ms=160ms，块读太慢会在
 * 读卡期间把队列播空断音（实测顺序读 ~500KB/s，32KB 约 64ms，留 2.5x 余量）。 */
#define AUDIO_APP_FILE_PLAY_CHUNK    (32 * 1024)

/* TF 卡空间预留余量 1MB（FAT/日志/其它文件），可用空间不足 1MB 不开文件模式 */
#define AUDIO_APP_TF_RESERVE_BYTES   (1u * 1024 * 1024)
#define AUDIO_APP_FILE_MIN_BYTES     (1u * 1024 * 1024)

/* 文件模式录音停止原因：UI 据此提示"卡满/写入失败/已达上限"等 */
typedef enum {
    AUDIO_APP_REC_STOP_NONE = 0,
    AUDIO_APP_REC_STOP_USER,    /* 用户主动停止 / 页面隐藏 / 丢弃 */
    AUDIO_APP_REC_STOP_MAX_DUR, /* 达到时长/容量上限自动停 */
    AUDIO_APP_REC_STOP_SPACE,   /* TF 卡空间不足（低于预留余量）提前停 */
    AUDIO_APP_REC_STOP_IO,      /* 写卡失败（拔卡/错误）：保留已写部分 */
    AUDIO_APP_REC_STOP_RING,    /* 写线程跟不上，环形缓冲溢出：置错误并停止 */
} AUDIO_APP_REC_STOP_E;

typedef enum {
    AUDIO_APP_IDLE = 0,
    AUDIO_APP_RECORDING,
    AUDIO_APP_READY,   /* 录完，可回放/保存 */
    AUDIO_APP_PLAYING,
} AUDIO_APP_STATE_E;

int audio_app_init(void);
bool audio_app_ready(void);

AUDIO_APP_STATE_E audio_app_state(void);

int audio_app_start_rec(void);
int audio_app_stop_rec(void);

/**
 * @brief 开始文件模式录音（TF 流式写卡）
 *
 * 成功时在 dir 下用 fs_app_new_path(dir,"rec","wav") 新建文件、先写 44 字节
 * 占位 WAV 头，录音数据经环形缓冲由写线程落盘；停止时用 tal_fseek 回写正确
 * 长度。dir 必须位于 TF 根目录下（同 audio_app_save_wav 校验口径），且
 * fs_app_space 估算扣除 AUDIO_APP_TF_RESERVE_BYTES 后仍不少于
 * AUDIO_APP_FILE_MIN_BYTES；否则返回错误（调用方退回 audio_app_start_rec）。
 *
 * 停止（用户/页面隐藏/达到上限/卡满/写失败/缓冲溢出）由 audio_app_stop_rec()
 * 同步收尾：排空环形缓冲、回写头、关闭文件后才返回（文件已可直接回放）。
 * 自动停止（上限/卡满/写失败/溢出）由写线程自行收尾并把状态置 READY。
 * 文件模式下 audio_app_pcm() 返回 NULL（无整段缓冲），回放走
 * audio_app_play_file()。
 */
int audio_app_start_rec_file(const char *dir);

/* 当前/最近一次录音是否为文件模式（供录音机页决定回放/保存路径） */
bool audio_app_rec_is_file_mode(void);
/* 文件模式录音当前路径；非文件模式或无有效文件返回 NULL */
const char *audio_app_rec_file(void);
/* 最近一次录音的停止原因（两模式共用；内存模式录满记 MAX_DUR） */
AUDIO_APP_REC_STOP_E audio_app_rec_stop_reason(void);
/* 文件模式上限时长 ms（供 UI 空闲态显示"最长 2 小时"） */
uint32_t audio_app_file_max_ms(void);

/**
 * @brief 文件流式回放（支持超过内存/播放缓冲 640KB 上限的长 WAV）
 *
 * 首块 32KB 经仲裁器 arb_request(ARB_SRC_RECPLAY, ARB_PRIO_MEDIA) 提交（占用/
 * 抢占/释放沿用统一仲裁），播放线程随后按 32KB 连续续读文件直至 EOF；被
 * 抢占/arb_release/audio_app_stop_play 均可打断（关闭文件、恢复 READY）。
 * @return 0 已提交；OPRT_COM_ERROR 音频忙/录音中；OPRT_FILE_OPEN_FAILED /
 *         OPRT_NOT_SUPPORTED 文件打不开或非本设备 44B 标准 WAV
 */
int audio_app_play_file(const char *path);

int audio_app_start_play(void);
int audio_app_stop_play(void);

/* 把一段现成 PCM（16k/16bit/mono）交给播放线程出声，bytes 不得大于
 * AUDIO_APP_MAX_BYTES。供番茄钟铃声等短提示音使用；音频忙（录音/播放中）
 * 返回错误，由调用方下一拍重试。复用 s_pcm_buf/播放线程/互斥，不动既有行为。
 * （v0.10 集成：wip_wave2 INTEGRATION §4 无 S3 分支版，四模块统一权威） */
int audio_app_play_extern(const uint8_t *pcm, uint32_t bytes);

/* 铃声通道带音量变体（v0.12.1 惊艳包 B，全局铃声音量三档的唯一缩放点）：
 * 语义同 play_extern，提交前在 audio_app 锁内、播放线程拿到信号量之前对
 * PCM 做 int16 缩放（gain_pct=100 时零拷贝开销直接走原路径），__clamp 防溢出。
 * 只给"铃声/提示音"调用方用（kitchen/pomo/family_note 提示音）；备忘录回放
 * 与白噪音（自带 sleepbox 侧三档）必须继续走 play_extern，不在此乘系数。
 * 例外：pcm == audio_app_pcm()（就地播录音缓冲）时跳过 memcpy。 */
int audio_app_play_extern_vol(const uint8_t *pcm, uint32_t bytes, uint32_t gain_pct);

/* v0.13 整改 2-C：仲裁器专用"抢占/换曲"提交——即使当前 PLAYING 也在锁内
 * 停掉旧播放、换上新 PCM 并重新起播，无 stop→play 竞态（用 s_play_gen 代号
 * 让旧播放线程退出时不覆盖新播放状态）。仅 audio_arbiter 调用；普通调用方
 * 继续用 play_extern_vol。录音中（RECORDING）返回错误。 */
int audio_app_play_replace(const uint8_t *pcm, uint32_t bytes, uint32_t gain_pct);

/* 取录音缓冲指针与当前长度（用于媒体页"就地回放已录音频"——不拷贝、不破坏
 * 未落盘录音）。未就绪返回 NULL。 */
const uint8_t *audio_app_pcm(uint32_t *len);

/* 注册播放线程"自然结束"回调（仲裁器清 owner 用）：一次只有一个监听者，
 * 传 NULL 取消。回调在 AUDIO 播放线程、且已释放 audio 锁后被调用。 */
void audio_app_set_play_end_hook(void (*hook)(void));

/* 缓冲里是否有"录音产生且尚未保存"的数据（铃声 S3 守卫专用：调用方在
 * play_extern 之前查询，命中则让路。play_extern 的播放残留不算——播放
 * 数据无需保存）。start_rec 置位、save_wav 成功清位。 */
bool audio_app_rec_pending(void);

/* 空闲时关闭音频链路（录满自动停后由 UI 周期调用，避免麦克风常开占 CPU） */
void audio_app_idle_close(void);

uint32_t audio_app_bytes(void);   /* 已录音字节数 */
uint32_t audio_app_ms(void);      /* 已录音时长 */
uint32_t audio_app_max_ms(void);  /* 缓冲上限对应时长 */
uint16_t audio_app_frame_ms(void);/* 音频帧时长 */
uint32_t audio_app_rate(void);
uint16_t audio_app_peak(void);    /* 已录音 PCM 峰值，用于确认麦克风有信号 */

/* 保存为 WAV：dir 为存储根目录，成功返回 0 并输出路径/字节数 */
int audio_app_save_wav(const char *dir, char *out_path, size_t out_len, uint32_t *out_size);

#ifdef __cplusplus
}
#endif

#endif /* __AUDIO_APP_H__ */
