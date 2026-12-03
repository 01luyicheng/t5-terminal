/**
 * @file audio_app.h
 * @brief P3 录音/回放：16 kHz / 16 bit / 单声道，PSRAM 缓冲，最长 10 秒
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
 * 与白噪音（自带 sleepbox 侧三档）必须继续走 play_extern，不在此乘系数 */
int audio_app_play_extern_vol(const uint8_t *pcm, uint32_t bytes, uint32_t gain_pct);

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
