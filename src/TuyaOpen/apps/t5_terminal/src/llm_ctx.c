/**
 * @file llm_ctx.c
 * @brief 会话内多轮上下文与请求体拼接（纯逻辑，不依赖 SDK）
 *
 * 与 llm_client.c 的分工：这里只管"历史怎么裁剪、messages 怎么拼"，不碰锁、
 * socket、TLS、KV。这样历史裁剪/JSON 拼接这些最容易出错的规则可以在开发机上
 * 直接单测（test/），不用上板。
 *
 * 裁剪口径（与需求一致）：
 * - 条数与总字节两个上限同时生效，超了从最旧丢；
 * - 丢了之后若数组以 assistant 开头（把它的 user 提问丢了），再丢一条，
 *   保证发出去的第一条非 system 消息是 user（OpenAI 兼容接口的硬要求）；
 * - 当前本轮 user 消息由 llm_build_body 单独拼在末尾，不参与裁剪。
 */

#include "llm_ctx.h"

#include <string.h>

/* ---------- 小工具 ---------- */

/* 把一段字符串 JSON 转义后直接追加到 out。逐字符判断容量，装不下返回 false
 * （调用方按"超缓冲"整体报错，绝不截断后发送）。
 * 直接往 out 写而不先转义到中间缓冲：设备侧工作线程栈只有 8KB，单条 220 字
 * 最坏膨胀到 ×6 = 1320 字节，若再叠一份中间缓冲会吃紧。 */
static bool __put_escaped(char *out, size_t cap, size_t *o, const char *src)
{
    while (NULL != src && '\0' != *src) {
        char ch = *src++;
        char tmp[6];
        size_t n = 1;

        /* 控制字符也转成 \u00XX：SSE/JSON 双保险，且宽度可预期 */
        if ('"' == ch || '\\' == ch) {
            tmp[0] = '\\';
            tmp[1] = ch;
            n = 2;
        } else if ('\n' == ch) {
            tmp[0] = '\\';
            tmp[1] = 'n';
            n = 2;
        } else if ('\r' == ch) {
            tmp[0] = '\\';
            tmp[1] = 'r';
            n = 2;
        } else if ('\t' == ch) {
            tmp[0] = '\\';
            tmp[1] = 't';
            n = 2;
        } else if ((unsigned char)ch < 0x20) {
            static const char hex[] = "0123456789abcdef";

            tmp[0] = '\\';
            tmp[1] = 'u';
            tmp[2] = '0';
            tmp[3] = '0';
            tmp[4] = hex[((unsigned char)ch >> 4) & 0xF];
            tmp[5] = hex[(unsigned char)ch & 0xF];
            n = 6;
        } else {
            tmp[0] = ch;
        }
        if (*o + n >= cap) {
            out[*o] = '\0'; /* 失败也保证字符串终止，便于诊断打印 */
            return false;
        }
        memcpy(out + *o, tmp, n);
        *o += n;
    }
    out[*o] = '\0';

    return true;
}

/* 把一段字面量追加到 out（容量校验由调用方 __put 统一做） */
static bool __put(char *out, size_t cap, size_t *o, const char *s, size_t n)
{
    if (*o + n >= cap) {
        return false;
    }
    memcpy(out + *o, s, n);
    *o += n;
    out[*o] = '\0';

    return true;
}

static bool __puts(char *out, size_t cap, size_t *o, const char *s)
{
    return __put(out, cap, o, s, strlen(s));
}

/* 追加一个 {"role":"x","content":"<转义>"}。返回 false 表示 out 装不下。 */
static bool __put_msg(char *out, size_t cap, size_t *o, const char *role, const char *content)
{
    if (!__puts(out, cap, o, ",{\"role\":\"") || !__puts(out, cap, o, role) ||
        !__puts(out, cap, o, "\",\"content\":\"") || !__put_escaped(out, cap, o, content) ||
        !__puts(out, cap, o, "\"}")) {
        return false;
    }

    return true;
}

/* 丢掉最旧的一条（memmove 收尾），返回是否真的丢了 */
static bool __drop_oldest(llm_ctx_t *h)
{
    if (0 == h->n) {
        return false;
    }
    if (h->n > 1) {
        memmove(&h->role[0], &h->role[1], (size_t)(h->n - 1));
        memmove(&h->text[0][0], &h->text[1][0],
                (size_t)(h->n - 1) * sizeof(h->text[0]));
    }
    h->n--;
    h->role[h->n] = 0;
    h->text[h->n][0] = '\0';

    return true;
}

/* 首条非 system 消息必须是 user：以 assistant 开头就继续丢，直到首条是 user
 * （或空）。返回是否丢过。 */
static bool __fix_lead(llm_ctx_t *h)
{
    bool any = false;

    while (h->n > 0 && LLM_ROLE_USER != h->role[0]) {
        (void)__drop_oldest(h);
        any = true;
    }

    return any;
}

/* 按双上限裁剪（不改角色合法性，由调用方再 __fix_lead） */
static bool __trim(llm_ctx_t *h)
{
    bool any = false;

    while (h->n > LLM_HIST_MAX_MSGS) {
        (void)__drop_oldest(h);
        any = true;
    }
    while (h->n > 0 && llm_ctx_chars(h) > LLM_HIST_MAX_CHARS) {
        (void)__drop_oldest(h);
        any = true;
    }

    return any;
}

/* ---------- 对外接口 ---------- */

void llm_ctx_init(llm_ctx_t *h)
{
    if (NULL == h) {
        return;
    }
    memset(h, 0, sizeof(*h));
}

size_t llm_ctx_chars(const llm_ctx_t *h)
{
    size_t total = 0;
    uint8_t i = 0;

    if (NULL == h) {
        return 0;
    }
    for (i = 0; i < h->n; i++) {
        total += strlen(h->text[i]);
    }

    return total;
}

bool llm_ctx_push_turn(llm_ctx_t *h, const char *user, const char *assistant)
{
    if (NULL == h || NULL == user || NULL == assistant) {
        return false;
    }
    /* 单条超上限属调用方违约（llm_send 已按 LLM_TEXT_MAX 拦过、回复由
     * LLM_REPLY_MAX 截过），兜底直接拒收，不截断——截断的历史会让语义错位 */
    if (strlen(user) > LLM_HIST_MSG_MAX || strlen(assistant) > LLM_HIST_MSG_MAX) {
        return false;
    }

    /* 先腾出两格再成对写入：中间不裁剪，保证这对 user/assistant 一起进一起留 */
    while (h->n + 2 > LLM_HIST_MAX_MSGS) {
        (void)__drop_oldest(h);
    }

    h->role[h->n] = LLM_ROLE_USER;
    memcpy(h->text[h->n], user, strlen(user) + 1);
    h->n++;
    h->role[h->n] = LLM_ROLE_ASST;
    memcpy(h->text[h->n], assistant, strlen(assistant) + 1);
    h->n++;

    /* 再按字节上限丢最旧：从最旧丢，最先被丢的是更早的整轮，不会拆散本轮 */
    (void)__trim(h);
    (void)__fix_lead(h);

    return true;
}

bool llm_ctx_push(llm_ctx_t *h, uint8_t role, const char *text)
{
    if (NULL == h || NULL == text) {
        return false;
    }
    if (LLM_ROLE_USER != role && LLM_ROLE_ASST != role) {
        return false;
    }
    /* 单条超上限属调用方违约（llm_send 已按 LLM_TEXT_MAX 拦过），这里兜底
     * 直接拒收，不截断——截断的 assistant 回复会让上下文语义错位 */
    if (strlen(text) > LLM_HIST_MSG_MAX) {
        return false;
    }

    /* 满了先腾一格；超字节上限的裁剪统一放到压入之后做，保证本轮成对进入 */
    while (h->n >= LLM_HIST_MAX_MSGS) {
        (void)__drop_oldest(h);
    }

    h->role[h->n] = role;
    memcpy(h->text[h->n], text, strlen(text) + 1);
    h->n++;

    /* 压入后统一裁剪：从最旧丢，直到满足两个上限且首条是 user。
     * 注意这里可能把刚压入的 user/assistant 对整体丢掉（超大历史 + 小上限），
     * 但绝不产生"以 assistant 开头"的数组。 */
    (void)__trim(h);
    (void)__fix_lead(h);

    return true;
}

bool llm_ctx_drop_half(llm_ctx_t *h)
{
    uint8_t drop = 0;
    bool any = false;

    if (NULL == h || 0 == h->n) {
        return false;
    }

    /* 丢最旧的一半（向上取整）：服务端报 400/413 时少留点，尽量让请求过 */
    drop = (uint8_t)((h->n + 1) / 2);
    while (drop > 0 && h->n > 0) {
        (void)__drop_oldest(h);
        drop--;
        any = true;
    }
    if (__fix_lead(h)) {
        any = true;
    }

    return any;
}

int llm_build_body(const char *model, const llm_ctx_t *h, const char *user, char *out,
                   size_t cap)
{
    size_t o = 0;
    uint8_t i = 0;

    if (NULL == model || NULL == out || 0 == cap) {
        return -1;
    }
    if (NULL == user) {
        user = "";
    }

    /* 开头：model + stream + messages 数组，system 固定在最前（不计入历史条数）。
     * model 来自设置页，也转义一遍，避免配置里带引号拼出坏 JSON */
    if (!__puts(out, cap, &o, "{\"model\":\"") || !__put_escaped(out, cap, &o, model) ||
        !__puts(out, cap, &o,
                "\",\"stream\":true,\"messages\":[{\"role\":\"system\",\"content\":\"")) {
        return -1;
    }
    if (!__put_escaped(out, cap, &o, LLM_SYSTEM_PROMPT) ||
        !__puts(out, cap, &o, "\"}")) {
        return -1;
    }

    /* 历史：逐条按角色拼，首条已由 llm_ctx_push/drop_half 保证是 user */
    if (NULL != h) {
        for (i = 0; i < h->n; i++) {
            const char *role = (LLM_ROLE_USER == h->role[i]) ? "user" : "assistant";

            if (!__put_msg(out, cap, &o, role, h->text[i])) {
                return -1;
            }
        }
    }

    /* 本轮 user：不参与裁剪，最后拼 */
    if (!__put_msg(out, cap, &o, "user", user)) {
        return -1;
    }
    if (!__puts(out, cap, &o, "]}")) {
        return -1;
    }

    return (int)o;
}
