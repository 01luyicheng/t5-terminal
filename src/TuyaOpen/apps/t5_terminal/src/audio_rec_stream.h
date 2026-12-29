/**
 * @file audio_rec_stream.h
 * @brief 流式录音纯逻辑：标准 WAV 头生成/解析、SPSC 环形缓冲、卡空间限额
 *
 * 单独抽出的原因：这些逻辑（字节计数、回绕、上限/余量计算、长度回写）最
 * 容易在边界出错，又不依赖 SDK/文件系统，可以在开发机上直接编译测试
 * （见 test/run_audio.sh）；audio_app.c 只负责线程/文件/音频链路编排。
 */

#ifndef __AUDIO_REC_STREAM_H__
#define __AUDIO_REC_STREAM_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 标准 PCM WAV 头固定 44 字节（RIFF 12 + fmt 24 + data 8） */
#define AUDIO_WAV_HEAD_LEN 44

/**
 * @brief 生成 44 字节标准 PCM WAV 头（小端）
 *
 * RIFF 块长 = 36 + data_len，data 块长 = data_len；data_len 为 0 时可作
 * 占位头先写入文件，停止时回写最终值（流式录音先写占位头，崩溃/拔卡时
 * 文件虽不可完整播放但数据区仍是连续 PCM）。
 */
void audio_wav_head_make(uint8_t *head, uint32_t data_len, uint32_t rate, uint16_t ch, uint16_t bits);

/**
 * @brief 解析并校验 44 字节标准 WAV 头（只认 audio_wav_head_make 的布局）
 * @param[out] data_len 可 NULL；data 块声称长度
 * @param[out] rate     可 NULL；采样率
 * @param[out] ch       可 NULL；声道数
 * @param[out] bits     可 NULL；位深
 * @return true 合法（RIFF/WAVE/fmt /data 标记 + PCM 格式）；false 非法
 */
bool audio_wav_head_parse(const uint8_t *head, uint32_t *data_len, uint32_t *rate, uint16_t *ch,
                          uint16_t *bits);

/**
 * @brief 环形缓冲（单生产者单消费者，无锁）
 *
 * 生产者 = 麦克风回调（只 push），消费者 = 写线程（只 pop）；head/tail 是
 * 单调递增的字节计数，取模用 & (size-1)，避免"head == tail 分不清空/满"。
 * size 必须是 2 的幂。head/tail 用 volatile 保证跨线程可见（同 audio_app
 * 现有 volatile 状态风格）；两方各自只写自己的计数器。
 */
typedef struct {
    uint8_t *buf;
    uint32_t size;
    volatile uint32_t head; /* 生产者写：已写入总字节（含回绕计数） */
    volatile uint32_t tail; /* 消费者写：已取出总字节 */
} AUDIO_RING_T;

void audio_ring_init(AUDIO_RING_T *r, uint8_t *buf, uint32_t size);

uint32_t audio_ring_free(const AUDIO_RING_T *r); /* 还能写入多少字节 */
uint32_t audio_ring_used(const AUDIO_RING_T *r); /* 还有多少字节可读 */

/**
 * @brief 生产者写入：最多写入 free 字节，返回实际写入数（< len 表示满）
 */
uint32_t audio_ring_push(AUDIO_RING_T *r, const uint8_t *data, uint32_t len);

/**
 * @brief 消费者取出：最多取 max 字节到 out，返回实际取出数
 */
uint32_t audio_ring_pop(AUDIO_RING_T *r, uint8_t *out, uint32_t max);

/**
 * @brief 计算文件模式可录字节上限
 *
 * 可用空间 = free_bytes - reserve_bytes（保留余量给 FAT/日志/其它文件）；
 * 与 max_bytes 取小。可用空间不足 min_bytes 时返回 0（调用方退回内存模式，
 * 不要用一个极小上限开录然后立刻停）。
 */
uint32_t audio_rec_plan_limit(uint32_t max_bytes, uint64_t free_bytes, uint64_t reserve_bytes,
                              uint32_t min_bytes);

#ifdef __cplusplus
}
#endif

#endif /* __AUDIO_REC_STREAM_H__ */
