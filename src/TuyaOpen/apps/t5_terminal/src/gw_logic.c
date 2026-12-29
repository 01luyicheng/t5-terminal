/**
 * @file gw_logic.c
 * @brief 网关纯逻辑实现（不依赖 SDK，见 gw_logic.h）
 */

#include "gw_logic.h"

#include <stdlib.h> /* atoi（端点比较里解析端口） */
#include <string.h>

/* ---------- 自动 ping 退避 ---------- */

/* 退避档位表（设计口径 5s→15s→30s→60s，之后固定 60s） */
static const uint32_t k_ping_wait_ms[] = {5000u, 15000u, 30000u, GW_AUTO_PING_MAX_MS};

void gw_ping_backoff_reset(gw_ping_backoff_t *b)
{
    if (NULL == b) {
        return;
    }
    memset(b, 0, sizeof(*b));
    b->next_ms = 0; /* 0=立即允许 */
    b->wait_ms = GW_AUTO_PING_FIRST_MS;
    b->failures = 0;
}

uint32_t gw_ping_backoff_wait_ms(const gw_ping_backoff_t *b)
{
    return (NULL != b) ? b->wait_ms : 0;
}

bool gw_ping_backoff_allowed(const gw_ping_backoff_t *b, uint32_t now_ms)
{
    if (NULL == b) {
        return false;
    }
    if (0 == b->next_ms) {
        return true; /* 未排程/复位态：立即 */
    }
    /* 有符号差值：uint32 回绕时仍正确 */
    return ((int32_t)(now_ms - b->next_ms)) >= 0;
}

uint32_t gw_ping_backoff_on_error(gw_ping_backoff_t *b, uint32_t now_ms)
{
    size_t idx = 0;

    if (NULL == b) {
        return 0;
    }
    if (b->failures < (uint8_t)sizeof(k_ping_wait_ms)) {
        b->failures++;
    }
    idx = (size_t)b->failures - 1;
    if (idx >= sizeof(k_ping_wait_ms) / sizeof(k_ping_wait_ms[0])) {
        idx = sizeof(k_ping_wait_ms) / sizeof(k_ping_wait_ms[0]) - 1;
    }
    b->wait_ms = k_ping_wait_ms[idx];
    b->next_ms = now_ms + b->wait_ms;
    if (0 == b->next_ms) {
        b->next_ms = 1; /* 避开 0 的"立即允许"含义 */
    }
    return b->wait_ms;
}

void gw_ping_backoff_on_ok(gw_ping_backoff_t *b, uint32_t now_ms)
{
    if (NULL == b) {
        return;
    }
    b->failures = 0;
    b->wait_ms = GW_AUTO_PING_OK_MS;
    b->next_ms = now_ms + GW_AUTO_PING_OK_MS;
    if (0 == b->next_ms) {
        b->next_ms = 1;
    }
}

/* ---------- 错误码 → 人话 ---------- */

const char *gw_err_text_for_http(int status)
{
    switch (status) {
    case 401:
        return "网关令牌无效，请在设置页检查服务网关令牌";
    case 413:
        return "请求内容过大";
    case 429:
        return "请求过于频繁，请稍后再试";
    case 502:
    case 503:
    case 504:
        return "网关暂时不可用，请稍后再试";
    default:
        return NULL;
    }
}

const char *gw_err_text_for_code(int code)
{
    switch (code) {
    case 11:
        return "录音文件过大（超过 700KB）";
    case 18:
        return "录音过长（最长 20 秒）";
    default:
        return NULL;
    }
}

/* ---------- 端点比较（LLM 是否指向网关） ---------- */

/* 抽出 host[:port] 与默认端口：成功 true；cfg 为 NULL/空/过长返回 false */
static bool __split_host_port(const char *cfg, char *host, size_t host_cap, uint16_t *port)
{
    const char *p = cfg;
    const char *slash = NULL;
    const char *colon = NULL;
    size_t n = 0;

    if (NULL == cfg || '\0' == cfg[0] || NULL == host || NULL == port) {
        return false;
    }
    if (0 == strncmp(p, "https://", 8)) {
        p += 8;
        *port = 443;
    } else if (0 == strncmp(p, "http://", 7)) {
        p += 7;
        *port = 80;
    } else {
        *port = 443; /* 无 scheme 按 https 口径（与两侧 __ep_parse 一致） */
    }
    slash = strchr(p, '/');
    colon = memchr(p, ':', (NULL != slash) ? (size_t)(slash - p) : strlen(p));
    n = (size_t)(((NULL != colon) ? colon : ((NULL != slash) ? slash : p + strlen(p))) - p);
    if (0 == n || n > host_cap - 1) {
        return false;
    }
    memcpy(host, p, n);
    host[n] = '\0';
    if (NULL != colon) {
        int v = atoi(colon + 1);

        if (v < 1 || v > 65535) {
            return false;
        }
        *port = (uint16_t)v;
    }
    return true;
}

bool gw_same_endpoint(const char *llm_host, const char *gw_host)
{
    char lh[96];
    char gh[96];
    uint16_t lp = 0;
    uint16_t gp = 0;

    if (!__split_host_port(llm_host, lh, sizeof(lh), &lp) ||
        !__split_host_port(gw_host, gh, sizeof(gh), &gp)) {
        return false;
    }
    /* host 相同且端口相同即同一端点（大小写按 ASCII 处理：host 不区分大小写） */
    if (lp != gp) {
        return false;
    }
    {
        size_t i = 0;

        for (i = 0; lh[i] != '\0' || gh[i] != '\0'; i++) {
            char a = lh[i];
            char b = gh[i];

            if (a >= 'A' && a <= 'Z') {
                a = (char)(a + 32);
            }
            if (b >= 'A' && b <= 'Z') {
                b = (char)(b + 32);
            }
            if (a != b) {
                return false;
            }
        }
    }
    return true;
}

/* ---------- WAV 头 ---------- */

static void __put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void __put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

size_t gw_wav_head_make(uint8_t *head, uint32_t data_len, uint32_t rate, uint16_t ch, uint16_t bits)
{
    uint32_t byte_rate = 0;
    uint16_t block_align = 0;

    if (NULL == head) {
        return 0;
    }
    if (0 == bits) {
        bits = 16;
    }
    if (0 == ch) {
        ch = 1;
    }
    if (0 == rate) {
        rate = 16000;
    }
    byte_rate = rate * (uint32_t)ch * (uint32_t)(bits / 8);
    block_align = (uint16_t)((uint32_t)ch * (uint32_t)(bits / 8));

    memset(head, 0, GW_WAV_HEAD_LEN);
    memcpy(head + 0, "RIFF", 4);
    __put_le32(head + 4, 36u + data_len);
    memcpy(head + 8, "WAVE", 4);
    memcpy(head + 12, "fmt ", 4);
    __put_le32(head + 16, 16u); /* PCM fmt chunk 长度 */
    __put_le16(head + 20, 1u);  /* 格式=1(PCM) */
    __put_le16(head + 22, ch);
    __put_le32(head + 24, rate);
    __put_le32(head + 28, byte_rate);
    __put_le16(head + 32, block_align);
    __put_le16(head + 34, bits);
    memcpy(head + 36, "data", 4);
    __put_le32(head + 40, data_len);
    return GW_WAV_HEAD_LEN;
}
