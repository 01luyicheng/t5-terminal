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
#define AUDIO_APP_MAX_SEC   10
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
