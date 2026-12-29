/**
 * @file audio_rec_stream.c
 * @brief 流式录音纯逻辑实现（不依赖 SDK，见 audio_rec_stream.h）
 */

#include "audio_rec_stream.h"

#include <string.h>

/* 单生产者单消费者环：volatile 只保证索引访问本身不被优化掉，memcpy 与索引
 * 发布的先后顺序用编译器内存屏障钉住（GCC/Clang 下不依赖重排） */
#if defined(__GNUC__) || defined(__clang__)
#define AUDIO_RING_BARRIER() __asm__ __volatile__("" ::: "memory")
#else
#define AUDIO_RING_BARRIER() do { } while (0)
#endif

static void __put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void __put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint16_t __get_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t __get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void audio_wav_head_make(uint8_t *head, uint32_t data_len, uint32_t rate, uint16_t ch, uint16_t bits)
{
    uint32_t byte_rate = 0;
    uint16_t block_align = 0;

    if (NULL == head) {
        return;
    }
    if (0 == bits) {
        bits = 16;
    }
    byte_rate = rate * ch * (uint32_t)(bits / 8);
    block_align = (uint16_t)(ch * (bits / 8));

    memset(head, 0, AUDIO_WAV_HEAD_LEN);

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

bool audio_wav_head_parse(const uint8_t *head, uint32_t *data_len, uint32_t *rate, uint16_t *ch,
                          uint16_t *bits)
{
    uint16_t fmt = 0;
    uint16_t c = 0;
    uint16_t b = 0;
    uint32_t r = 0;
    uint32_t len = 0;

    if (NULL == head) {
        return false;
    }
    if (0 != memcmp(head + 0, "RIFF", 4) || 0 != memcmp(head + 8, "WAVE", 4) ||
        0 != memcmp(head + 12, "fmt ", 4) || 0 != memcmp(head + 36, "data", 4)) {
        return false;
    }

    fmt = __get_le16(head + 20);
    c = __get_le16(head + 22);
    r = __get_le32(head + 24);
    b = __get_le16(head + 34);
    len = __get_le32(head + 40);

    if (1 != fmt) { /* 只接受 PCM */
        return false;
    }
    if (0 == r || 0 == c || (8 != b && 16 != b && 24 != b && 32 != b)) {
        return false;
    }

    if (NULL != data_len) {
        *data_len = len;
    }
    if (NULL != rate) {
        *rate = r;
    }
    if (NULL != ch) {
        *ch = c;
    }
    if (NULL != bits) {
        *bits = b;
    }
    return true;
}

void audio_ring_init(AUDIO_RING_T *r, uint8_t *buf, uint32_t size)
{
    if (NULL == r) {
        return;
    }
    r->buf = buf;
    r->size = size;
    r->head = 0;
    r->tail = 0;
}

uint32_t audio_ring_used(const AUDIO_RING_T *r)
{
    if (NULL == r || NULL == r->buf) {
        return 0;
    }
    return (uint32_t)(r->head - r->tail);
}

uint32_t audio_ring_free(const AUDIO_RING_T *r)
{
    if (NULL == r || NULL == r->buf) {
        return 0;
    }
    return r->size - audio_ring_used(r);
}

uint32_t audio_ring_push(AUDIO_RING_T *r, const uint8_t *data, uint32_t len)
{
    uint32_t free_bytes = 0;
    uint32_t n = 0;
    uint32_t head = 0;
    uint32_t pos = 0;
    uint32_t first = 0;

    if (NULL == r || NULL == r->buf || NULL == data || 0 == len) {
        return 0;
    }
    free_bytes = audio_ring_free(r);
    n = (len < free_bytes) ? len : free_bytes;
    if (0 == n) {
        return 0;
    }

    head = r->head;
    pos = head & (r->size - 1);
    first = r->size - pos;
    if (first > n) {
        first = n;
    }
    memcpy(r->buf + pos, data, first);
    if (n > first) {
        memcpy(r->buf, data + first, n - first);
    }
    /* 数据写完再发布 head：消费者看到 head 前进时数据已就绪 */
    AUDIO_RING_BARRIER();
    r->head = head + n;

    return n;
}

uint32_t audio_ring_pop(AUDIO_RING_T *r, uint8_t *out, uint32_t max)
{
    uint32_t used = 0;
    uint32_t n = 0;
    uint32_t tail = 0;
    uint32_t pos = 0;
    uint32_t first = 0;

    if (NULL == r || NULL == r->buf || NULL == out || 0 == max) {
        return 0;
    }
    used = audio_ring_used(r);
    n = (max < used) ? max : used;
    if (0 == n) {
        return 0;
    }

    AUDIO_RING_BARRIER();
    tail = r->tail;
    pos = tail & (r->size - 1);
    first = r->size - pos;
    if (first > n) {
        first = n;
    }
    memcpy(out, r->buf + pos, first);
    if (n > first) {
        memcpy(out + first, r->buf, n - first);
    }
    /* 数据读走后再推进 tail：生产者看到空间是安全的可覆盖区 */
    AUDIO_RING_BARRIER();
    r->tail = tail + n;

    return n;
}

uint32_t audio_rec_plan_limit(uint32_t max_bytes, uint64_t free_bytes, uint64_t reserve_bytes,
                              uint32_t min_bytes)
{
    uint64_t usable = 0;

    if (free_bytes <= reserve_bytes) {
        return 0;
    }
    usable = free_bytes - reserve_bytes;
    if (usable < (uint64_t)min_bytes) {
        return 0;
    }
    if (usable > (uint64_t)max_bytes) {
        usable = (uint64_t)max_bytes;
    }
    return (uint32_t)usable;
}
