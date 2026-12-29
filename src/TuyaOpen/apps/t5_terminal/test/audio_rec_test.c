/**
 * @file audio_rec_test.c
 * @brief 流式录音纯逻辑主机测试（不依赖 SDK/文件系统/音频驱动）
 *
 * 覆盖：
 *   1. 标准 44 字节 WAV 头生成/解析回环，含 0 长度占位头与 2 小时 230.4MB 上限
 *   2. 环形缓冲：空/满/部分写入/跨回绕读写/数据完整性（顺序与字节不丢）
 *   3. 流式写状态模拟：逐帧 push、按块 pop 累计写盘、溢出判定、停止时头回写长度
 *   4. TF 空间限额计算：余量扣除、最小值下限、最大值封顶、u64 边界
 *
 * 用法：test/run_audio.sh（编译 + 运行一条命令跑完）
 */

#include "audio_rec_stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_fail = 0;
static int s_pass = 0;

#define CHECK(cond, ...)                                 \
    do {                                                 \
        if (cond) {                                      \
            s_pass++;                                    \
        } else {                                         \
            s_fail++;                                    \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                         \
            printf("\n");                                \
        }                                                \
    } while (0)

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

/* 1. WAV 头生成/解析回环 */
static void test_wav_head(void)
{
    uint8_t head[AUDIO_WAV_HEAD_LEN];
    uint32_t data_len = 0;
    uint32_t rate = 0;
    uint16_t ch = 0;
    uint16_t bits = 0;

    /* 16k/16bit/mono 占位头 */
    audio_wav_head_make(head, 0, 16000, 1, 16);
    CHECK(0 == memcmp(head, "RIFF", 4), "RIFF magic");
    CHECK(36 == rd_le32(head + 4), "RIFF size for 0 data = 36, got %u", (unsigned)rd_le32(head + 4));
    CHECK(0 == memcmp(head + 8, "WAVE", 4), "WAVE magic");
    CHECK(0 == memcmp(head + 12, "fmt ", 4), "fmt magic");
    CHECK(16 == rd_le32(head + 16), "fmt chunk len");
    CHECK(1 == rd_le16(head + 20), "PCM tag");
    CHECK(1 == rd_le16(head + 22), "channels");
    CHECK(16000 == rd_le32(head + 24), "rate");
    CHECK(32000 == rd_le32(head + 28), "byte rate");
    CHECK(2 == rd_le16(head + 32), "block align");
    CHECK(16 == rd_le16(head + 34), "bits");
    CHECK(0 == memcmp(head + 36, "data", 4), "data magic");
    CHECK(0 == rd_le32(head + 40), "data len 0");

    CHECK(audio_wav_head_parse(head, &data_len, &rate, &ch, &bits), "parse placeholder ok");
    CHECK(0 == data_len && 16000 == rate && 1 == ch && 16 == bits, "placeholder fields");

    /* 2 小时上限（230.4MB data）：RIFF/data 长度仍为 u32 小端 */
    audio_wav_head_make(head, AUDIO_REC_TEST_MAX_BYTES, 16000, 1, 16);
    CHECK((36 + AUDIO_REC_TEST_MAX_BYTES) == rd_le32(head + 4), "RIFF size 36+data");
    CHECK(AUDIO_REC_TEST_MAX_BYTES == rd_le32(head + 40), "data size 230.4MB");
    CHECK(audio_wav_head_parse(head, &data_len, &rate, &ch, &bits), "parse 230.4MB ok");
    CHECK(AUDIO_REC_TEST_MAX_BYTES == data_len, "parsed data len 230.4MB");

    /* 非法头必须拒绝 */
    {
        uint8_t bad[AUDIO_WAV_HEAD_LEN];

        memcpy(bad, head, sizeof(bad));
        bad[0] = 'X';
        CHECK(!audio_wav_head_parse(bad, NULL, NULL, NULL, NULL), "bad RIFF rejected");

        memcpy(bad, head, sizeof(bad));
        bad[20] = 3; /* 非 PCM */
        CHECK(!audio_wav_head_parse(bad, NULL, NULL, NULL, NULL), "non-PCM rejected");

        memcpy(bad, head, sizeof(bad));
        bad[24] = 0;
        bad[25] = 0;
        bad[26] = 0;
        bad[27] = 0; /* rate 0 */
        CHECK(!audio_wav_head_parse(bad, NULL, NULL, NULL, NULL), "rate 0 rejected");
    }
}

/* 2. 环形缓冲 */
static void test_ring(void)
{
    static uint8_t buf[1024];
    AUDIO_RING_T r;
    uint8_t in[300];
    uint8_t out[1024];
    uint32_t i = 0;
    uint32_t n = 0;

    audio_ring_init(&r, buf, sizeof(buf));
    CHECK(0 == audio_ring_used(&r), "init used 0");
    CHECK(sizeof(buf) == audio_ring_free(&r), "init free size");
    CHECK(0 == audio_ring_pop(&r, out, sizeof(out)), "pop empty = 0");

    for (i = 0; i < sizeof(in); i++) {
        in[i] = (uint8_t)(i * 7 + 3);
    }
    CHECK(sizeof(in) == audio_ring_push(&r, in, sizeof(in)), "push full len");
    CHECK(sizeof(in) == audio_ring_used(&r), "used after push");
    CHECK((sizeof(buf) - sizeof(in)) == audio_ring_free(&r), "free after push");

    /* 回绕前先取走一部分，使后续 push 跨过缓冲区末尾 */
    CHECK(200 == audio_ring_pop(&r, out, 200), "pop 200");
    CHECK(0 == memcmp(out, in, 200), "pop 200 content");

    uint8_t in2[1000];
    for (i = 0; i < sizeof(in2); i++) {
        in2[i] = (uint8_t)(i ^ 0xA5);
    }
    /* 剩 100 字节旧数据 + 可写 924 字节，push 1000 只能写 924（跨回绕 + 截断） */
    n = audio_ring_push(&r, in2, sizeof(in2));
    CHECK(924 == n, "push wraps and clips to free(924), got %u", (unsigned)n);
    CHECK(1024 == audio_ring_used(&r), "used after wrapped push");
    CHECK(0 == audio_ring_free(&r), "free after wrapped push");

    /* 取出全部 1024：前 100 是 in[200..300)，接着 924 是 in2[0..924) */
    n = audio_ring_pop(&r, out, sizeof(out));
    CHECK(1024 == n, "pop all 1024, got %u", (unsigned)n);
    CHECK(0 == memcmp(out, in + 200, 100), "tail of in preserved");
    CHECK(0 == memcmp(out + 100, in2, 924), "wrapped in2 content");
    CHECK(0 == audio_ring_used(&r), "empty after pop all");

    /* 生产者空/消费者空 边界 */
    CHECK(0 == audio_ring_push(&r, in, 0), "push 0");
    CHECK(0 == audio_ring_push(&r, NULL, 10), "push NULL");
    CHECK(0 == audio_ring_pop(&r, out, 0), "pop 0");

    /* 连续多轮回绕后计数仍正确（不要求处理 4GB 回绕，2 小时仅 230.4MB） */
    for (i = 0; i < 100; i++) {
        uint8_t f[640];

        memset(f, (int)(i & 0xFF), sizeof(f));
        CHECK(sizeof(f) == audio_ring_push(&r, f, sizeof(f)), "loop push frame");
        CHECK(sizeof(f) == audio_ring_pop(&r, out, sizeof(out)), "loop pop frame");
        CHECK(0 == memcmp(out, f, sizeof(f)), "loop frame content");
    }
    CHECK(0 == audio_ring_used(&r), "loop empty");
}

/* 3. 流式写状态模拟：逐帧 push、按 4KB pop 写盘、头回写 */
static void test_stream_sim(void)
{
    enum { RING_SIZE = 16384, CHUNK = 4096, FRAME = 640, FRAMES = 300 }; /* 300 帧 = 6s */
    static uint8_t ring_buf[RING_SIZE];
    static uint8_t written[FRAMES * FRAME];
    AUDIO_RING_T r;
    uint8_t out[CHUNK];
    uint8_t head[AUDIO_WAV_HEAD_LEN];
    uint32_t written_total = 0;
    uint32_t i = 0;
    bool overflow = false;

    audio_ring_init(&r, ring_buf, RING_SIZE);

    /* 模拟：帧进来就 push，缓冲够 4KB 就写盘（写盘在另一线程） */
    for (i = 0; i < FRAMES; i++) {
        uint8_t frame[FRAME];
        uint32_t j = 0;

        for (j = 0; j < FRAME; j++) {
            frame[j] = (uint8_t)((i * FRAME + j) & 0xFF);
        }
        if (audio_ring_free(&r) < FRAME) {
            overflow = true;
            break;
        }
        CHECK(FRAME == audio_ring_push(&r, frame, FRAME), "push frame %u", (unsigned)i);

        while (audio_ring_used(&r) >= CHUNK) {
            uint32_t got = audio_ring_pop(&r, out, CHUNK);

            CHECK(got == CHUNK, "pop chunk");
            memcpy(written + written_total, out, got);
            written_total += got;
        }
    }
    CHECK(!overflow, "no overflow with 16KB ring");
    /* 收尾：停止时把剩余排空 */
    while (audio_ring_used(&r) > 0) {
        uint32_t got = audio_ring_pop(&r, out, CHUNK);

        CHECK(got > 0, "final drain");
        memcpy(written + written_total, out, got);
        written_total += got;
    }
    CHECK(FRAMES * FRAME == written_total, "all bytes written, got %u", (unsigned)written_total);

    /* 内容逐字节一致（跨回绕不丢不错位） */
    for (i = 0; i < FRAMES * FRAME; i++) {
        uint8_t expect = (uint8_t)(i & 0xFF);

        if (written[i] != expect) {
            CHECK(0, "content mismatch at %u: %02x != %02x", (unsigned)i, written[i], expect);
            break;
        }
    }
    if (i == FRAMES * FRAME) {
        s_pass++;
    }

    /* 停止后回写头：data_len = written_total，文件总长 = 44 + written_total */
    audio_wav_head_make(head, written_total, 16000, 1, 16);
    {
        uint32_t parsed = 0;

        CHECK(audio_wav_head_parse(head, &parsed, NULL, NULL, NULL), "final head parse");
        CHECK(parsed == written_total, "final header data len = %u", (unsigned)written_total);
        CHECK(rd_le32(head + 4) == 36 + written_total, "RIFF size = 36+data");
        /* 文件总长 = RIFF(8) + RIFF 块长(36+data) = 44 + data，与 WAV 头长一致 */
        CHECK((8 + rd_le32(head + 4)) == (uint32_t)AUDIO_WAV_HEAD_LEN + written_total,
              "total file size = 44 + data");
    }

    /* 溢出策略模拟：不 pop，push 到满后剩余字节 < 一帧 → 置错误并停止 */
    {
        uint8_t big[RING_SIZE];

        audio_ring_init(&r, ring_buf, RING_SIZE);
        memset(big, 0x5A, sizeof(big));
        CHECK(sizeof(big) == audio_ring_push(&r, big, sizeof(big)), "fill ring exactly");
        CHECK(0 == audio_ring_free(&r), "ring full free=0");
        CHECK(0 == audio_ring_push(&r, big, FRAME), "push on full rejected (overflow)");
        CHECK(0 == audio_ring_used(&r) - sizeof(big), "ring intact after rejected push");
    }
}

/* 4. 空间限额 */
static void test_plan_limit(void)
{
    enum { MAX_B = 16000 * 2 * 7200, MIN_B = 1024 * 1024, RES_B = 1024 * 1024 };

    CHECK(0 == audio_rec_plan_limit(MAX_B, 0, RES_B, MIN_B), "free 0 -> 0");
    CHECK(0 == audio_rec_plan_limit(MAX_B, RES_B, RES_B, MIN_B), "free == reserve -> 0");
    CHECK(0 == audio_rec_plan_limit(MAX_B, RES_B + MIN_B - 1, RES_B, MIN_B), "below min -> 0");
    CHECK(MIN_B == audio_rec_plan_limit(MAX_B, RES_B + MIN_B, RES_B, MIN_B), "exact min");
    /* 卡空间足够放下整个 2 小时：封顶在 MAX_B（256MB free -> 255MB usable > MAX_B） */
    CHECK(MAX_B == audio_rec_plan_limit(MAX_B, (uint64_t)256 * 1024 * 1024, RES_B, MIN_B),
          "plenty space -> max");
    /* 卡只剩 5MB：可用 4MB */
    CHECK(4u * 1024 * 1024 == audio_rec_plan_limit(MAX_B, 5u * 1024 * 1024, RES_B, MIN_B),
          "5MB free -> 4MB usable");
    /* 卡余量不足 2 小时：按余量裁剪（100MB free -> 99MB usable） */
    CHECK(99u * 1024 * 1024 == audio_rec_plan_limit(MAX_B, (uint64_t)100 * 1024 * 1024, RES_B, MIN_B),
          "100MB free -> 99MB usable");
    /* u64 大值不截断/溢出 */
    CHECK(MAX_B == audio_rec_plan_limit(MAX_B, (uint64_t)1 << 40, RES_B, MIN_B), "huge free u64");

    /* 2 小时上限自检：16000 Hz * 2 B * 7200 s */
    CHECK(230400000u == MAX_B, "AUDIO_APP_FILE_MAX_BYTES = 230.4MB");
}

int main(void)
{
    printf("audio_rec_stream host test\n");
    test_wav_head();
    test_ring();
    test_stream_sim();
    test_plan_limit();
    printf("\n%d passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}
