/**
 * @file gw_test.c
 * @brief 网关纯逻辑主机测试：自动 ping 退避 + 错误码文案 + 端点比较 + WAV 头
 *
 * 不依赖 SDK/LVGL：只链接 gw_logic.c（真机 gateway_client/llm_client 用同一实现）。
 * 覆盖（与需求对应）：
 *   1. 自动 ping 退避：5s→15s→30s→60s 封顶；成功后排 5min；uint32 回绕安全
 *   2. 错误码文案：401/413/429/502/503/504 有文案，其余返回 NULL
 *   3. 端点比较：忽略 scheme/路径/大小写；端口不同不算同一端点
 *   4. WAV 头：44B 标准布局 + 各字段小端 + data_len 联动 RIFF 长度
 *
 * 用法：test/run_gw.sh（编译 + 运行一条命令跑完）
 */

#include "gw_logic.h"

#include <stdio.h>
#include <string.h>

static int s_fail = 0;
static int s_pass = 0;

#define CHECK(cond, ...)                                \
    do {                                                \
        if (cond) {                                     \
            s_pass++;                                   \
        } else {                                        \
            s_fail++;                                   \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
        }                                               \
    } while (0)

/* 1. 自动 ping 退避 */
static void t_ping_backoff(void)
{
    gw_ping_backoff_t b;
    uint32_t now = 10000u;

    printf("[1] 自动 ping 退避（5s→15s→30s→60s 封顶）\n");
    gw_ping_backoff_reset(&b);
    CHECK(gw_ping_backoff_allowed(&b, now), "复位后应立即允许");
    CHECK(0u == gw_ping_backoff_wait_ms(&b), "复位后档位 0");

    CHECK(5000u == gw_ping_backoff_on_error(&b, now), "首次失败应排 5s");
    CHECK(!gw_ping_backoff_allowed(&b, now + 4999), "4999ms 未到点");
    CHECK(gw_ping_backoff_allowed(&b, now + 5000), "5000ms 到点");
    now += 5000;
    CHECK(15000u == gw_ping_backoff_on_error(&b, now), "第二次应排 15s");
    now += 15000;
    CHECK(30000u == gw_ping_backoff_on_error(&b, now), "第三次应排 30s");
    now += 30000;
    CHECK(60000u == gw_ping_backoff_on_error(&b, now), "第四次应排 60s");
    now += 60000;
    CHECK(60000u == gw_ping_backoff_on_error(&b, now), "继续失败仍封顶 60s");

    gw_ping_backoff_on_ok(&b, now);
    CHECK(!gw_ping_backoff_allowed(&b, now), "成功后当前时刻不再允许（已排 5min 后）");
    CHECK(!gw_ping_backoff_allowed(&b, now + GW_AUTO_PING_OK_MS - 1), "成功排程未到点");
    CHECK(gw_ping_backoff_allowed(&b, now + GW_AUTO_PING_OK_MS), "成功排程到点");
    CHECK(0u == (unsigned)b.failures, "成功后失败计数清零");

    /* 回绕：now 接近 UINT32_MAX 时排程仍应正确 */
    gw_ping_backoff_reset(&b);
    {
        uint32_t near_end = 0xFFFFFF00u;

        (void)gw_ping_backoff_on_error(&b, near_end);
        CHECK(gw_ping_backoff_allowed(&b, near_end + 5000u), "回绕后仍按时到点");
        CHECK(!gw_ping_backoff_allowed(&b, near_end + 4999u), "回绕前未到点");
    }
}

/* 2. 错误码文案 */
static void t_err_text(void)
{
    printf("[2] 网关错误码 → 人话\n");
    CHECK(NULL != gw_err_text_for_http(401), "401 应有文案");
    CHECK(NULL != strstr(gw_err_text_for_http(401), "令牌"), "401 文案应提到令牌");
    CHECK(NULL != gw_err_text_for_http(429), "429 应有文案");
    CHECK(NULL != gw_err_text_for_http(413), "413 应有文案");
    CHECK(NULL != gw_err_text_for_http(502), "502 应有文案");
    CHECK(NULL != gw_err_text_for_http(503), "503 应有文案");
    CHECK(NULL != gw_err_text_for_http(504), "504 应有文案");
    CHECK(NULL == gw_err_text_for_http(400), "400 不在表里（沿用原文案）");
    CHECK(NULL == gw_err_text_for_http(404), "404 不在表里");
    CHECK(NULL == gw_err_text_for_http(0), "0（无状态码）不在表里");
    CHECK(NULL == gw_err_text_for_http(-1), "负错误码不在表里");

    CHECK(NULL != gw_err_text_for_code(11), "业务码 11（请求体过大）有文案");
    CHECK(NULL != gw_err_text_for_code(18), "业务码 18（录音过长）有文案");
    CHECK(NULL == gw_err_text_for_code(0), "业务码 0（成功）无文案");
}

/* 3. 端点比较 */
static void t_same_endpoint(void)
{
    printf("[3] 服务地址是否指向网关\n");
    CHECK(gw_same_endpoint("https://192.0.2.10:8444", "192.0.2.10:8444"),
          "https:// 前缀应等价");
    CHECK(gw_same_endpoint("http://192.0.2.10:8444/v1/chat/completions", "192.0.2.10:8444"),
          "带路径应等价");
    CHECK(gw_same_endpoint("192.0.2.10:8444", "https://192.0.2.10:8444"),
          "反向也应等价");
    CHECK(gw_same_endpoint("https://GW.Example.com:8444", "https://gw.example.com:8444"),
          "host 不区分大小写");
    CHECK(!gw_same_endpoint("https://192.0.2.10:8445", "192.0.2.10:8444"),
          "端口不同不算同一端点");
    CHECK(!gw_same_endpoint("https://api.openai.com", "192.0.2.10:8444"),
          "完全不同的 host");
    CHECK(!gw_same_endpoint(NULL, "192.0.2.10:8444"), "NULL 安全");
    CHECK(!gw_same_endpoint("", ""), "空串不算");
}

/* 4. WAV 头 */
static void t_wav_head(void)
{
    uint8_t h[GW_WAV_HEAD_LEN];
    uint32_t data_len = 32000u; /* 1 秒 16k/16bit/mono */

    printf("[4] WAV 头拼装\n");
    memset(h, 0xAA, sizeof(h));
    CHECK(GW_WAV_HEAD_LEN == gw_wav_head_make(h, data_len, 16000, 1, 16), "应返回 44");
    CHECK(0 == memcmp(h, "RIFF", 4), "RIFF 标记");
    CHECK(0 == memcmp(h + 8, "WAVE", 4), "WAVE 标记");
    CHECK(0 == memcmp(h + 12, "fmt ", 4), "fmt 标记");
    CHECK(0 == memcmp(h + 36, "data", 4), "data 标记");
    /* 小端字段 */
    CHECK(0x01 == h[20] && 0x00 == h[21], "PCM 格式=1");
    CHECK(0x01 == h[22] && 0x00 == h[23], "声道=1");
    CHECK(0x80 == h[24] && 0x3E == h[25] && 0x00 == h[26] && 0x00 == h[27],
          "采样率=16000（小端）");
    CHECK(0x00 == h[28] && 0x7D == h[29], "byte_rate=32000（小端）");
    CHECK(0x02 == h[32] && 0x00 == h[33], "block_align=2");
    CHECK(0x10 == h[34] && 0x00 == h[35], "位深=16");
    {
        uint32_t riff = (uint32_t)h[4] | ((uint32_t)h[5] << 8) | ((uint32_t)h[6] << 16) |
                        ((uint32_t)h[7] << 24);
        uint32_t dl = (uint32_t)h[40] | ((uint32_t)h[41] << 8) | ((uint32_t)h[42] << 16) |
                      ((uint32_t)h[43] << 24);

        CHECK(36u + data_len == riff, "RIFF 长度 = 36 + data_len");
        CHECK(data_len == dl, "data 长度字段");
    }
    /* 零参数兜底：rate/ch/bits 给 0 时用 16k/1/16 */
    CHECK(GW_WAV_HEAD_LEN == gw_wav_head_make(h, 0, 0, 0, 0), "0 参数也应成功");
    CHECK(0x80 == h[24] && 0x3E == h[25], "0 参数兜底采样率 16000");
    CHECK(0 == gw_wav_head_make(NULL, 0, 16000, 1, 16), "NULL 头返回 0");
}

int main(void)
{
    t_ping_backoff();
    t_err_text();
    t_same_endpoint();
    t_wav_head();
    printf("\n网关纯逻辑测试：%d 通过 / %d 失败\n", s_pass, s_fail);
    return (s_fail > 0) ? 1 : 0;
}
