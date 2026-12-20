/**
 * @file host_test.c
 * @brief llm_ctx 纯逻辑主机测试：历史裁剪 + 请求体拼接（不依赖 SDK/网络）
 *
 * 覆盖（与需求一一对应）：
 *   1. 空历史首条请求：只有 system + 本轮 user
 *   2. 裁剪到条数上限：超过 LLM_HIST_MAX_MSGS 从最旧丢
 *   3. 裁剪到字节上限：总字节 ≤ LLM_HIST_MAX_CHARS，且从最旧丢
 *   4. 首条永远不会是 assistant（含成对压入被整体丢掉的情况）
 *   5. 超硬上限报错而不截断（-1，输出缓冲不被写坏）
 *   6. 系统提示词在最前
 *   7. JSON 结构可解析（用 Python json.loads 复核，见 run.sh）
 *
 * 用法：test/run.sh（编译 + 运行 + JSON 复核一条命令跑完）
 */

#include "llm_ctx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_fail = 0;
static int s_pass = 0;

#define CHECK(cond, ...)                        \
    do {                                        \
        if (cond) {                             \
            s_pass++;                           \
        } else {                                \
            s_fail++;                           \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                \
            printf("\n");                       \
        }                                       \
    } while (0)

/* 生成 n 个字节的填充串（'a'..），dst 至少 n+1 */
static void fill(char *dst, size_t n, char ch)
{
    memset(dst, ch, n);
    dst[n] = '\0';
}

/* 统计 out 里 "role":"<x>" 的出现顺序（最多 16 条），返回条数。
 * 够用就行：测试输入里不会出现 role 字样 */
static int roles_of(const char *json, char roles[][12], int max)
{
    const char *p = json;
    int n = 0;

    while (n < max) {
        const char *r = strstr(p, "\"role\":\"");

        if (NULL == r) {
            break;
        }
        r += 8;
        {
            const char *e = strchr(r, '"');
            size_t len = (size_t)(e - r);

            if (len > 11) {
                len = 11;
            }
            memcpy(roles[n], r, len);
            roles[n][len] = '\0';
        }
        n++;
        p = r;
    }

    return n;
}

static const char *MSG_U = "推荐三本书";
static const char *MSG_A = "一、活着 二、三体 三、百年孤独";

/* 1. 空历史：system + 本轮 user，无多余消息 */
static void t_empty(void)
{
    llm_ctx_t h;
    char out[LLM_BODY_BUF_MAX];
    char roles[16][12];
    int n = 0;
    int len = 0;

    printf("[1] 空历史首条请求\n");
    llm_ctx_init(&h);
    len = llm_build_body("openrouter/free", &h, MSG_U, out, sizeof(out));
    CHECK(len > 0, "build 返回 %d", len);
    CHECK((size_t)len == strlen(out), "len=%d strlen=%zu", len, strlen(out));
    n = roles_of(out, roles, 16);
    CHECK(2 == n, "消息条数应为 2（system+user），实际 %d", n);
    CHECK(0 == strcmp(roles[0], "system"), "首条应为 system，实际 %s", roles[0]);
    CHECK(0 == strcmp(roles[1], "user"), "第二条应为 user，实际 %s", roles[1]);
    CHECK(NULL != strstr(out, MSG_U), "应含本轮 user 文本");
    CHECK(NULL != strstr(out, "\"stream\":true"), "应带 stream:true");
    CHECK(NULL != strstr(out, "openrouter/free"), "应含模型名");
}

/* 2. 条数上限：压 10 轮（20 条）→ 只剩最后 8 条 */
static void t_msg_limit(void)
{
    llm_ctx_t h;
    char u[32];
    char a[32];
    int i = 0;

    printf("[2] 裁剪到条数上限（%d 条）\n", LLM_HIST_MAX_MSGS);
    llm_ctx_init(&h);
    for (i = 0; i < 10; i++) {
        snprintf(u, sizeof(u), "问题%d", i);
        snprintf(a, sizeof(a), "回答%d", i);
        CHECK(llm_ctx_push_turn(&h, u, a), "第 %d 轮压入失败", i);
    }
    CHECK(LLM_HIST_MAX_MSGS == h.n, "条数应为 %d，实际 %u", LLM_HIST_MAX_MSGS, h.n);
    /* 最后 4 轮（问题6..9）留下 */
    CHECK(0 == strcmp(h.text[0], "问题6"), "最旧应为 问题6，实际 %s", h.text[0]);
    CHECK(0 == strcmp(h.text[7], "回答9"), "最新应为 回答9，实际 %s", h.text[7]);
    CHECK(LLM_ROLE_USER == h.role[0], "首条应为 user");
    CHECK(LLM_ROLE_ASST == h.role[7], "末条应为 assistant");
}

/* 3. 字节上限：每轮 600+600 字节，压到总字节超 2400 后应从最旧丢 */
static void t_byte_limit(void)
{
    llm_ctx_t h;
    char u[601];
    char a[601];
    int i = 0;

    printf("[3] 裁剪到字节上限（%d 字节）\n", LLM_HIST_MAX_CHARS);
    fill(u, 600, 'u');
    fill(a, 600, 'a');
    llm_ctx_init(&h);
    for (i = 0; i < 8; i++) {
        CHECK(llm_ctx_push_turn(&h, u, a), "第 %d 轮压入失败", i);
        CHECK(llm_ctx_chars(&h) <= LLM_HIST_MAX_CHARS, "第 %d 轮后总字节 %zu 超上限",
              i, llm_ctx_chars(&h));
    }
    /* 每轮 1200 字节 → 2400 只装 2 轮（4 条），8 条的条数上限不构成约束 */
    CHECK(4 == h.n, "应剩 4 条（字节约束更紧），实际 %u", h.n);
    CHECK(llm_ctx_chars(&h) == 2400, "总字节应正好 2400，实际 %zu", llm_ctx_chars(&h));
    CHECK(LLM_ROLE_USER == h.role[0], "首条仍应为 user");
}

/* 4. 首条不会是 assistant：直接压一条超长 assistant 把前面的 user 挤掉 */
static void t_lead_user(void)
{
    llm_ctx_t h;
    char big[1025];
    char roles[16][12];
    char out[LLM_BODY_BUF_MAX];
    int n = 0;

    printf("[4] 首条永远不会是 assistant\n");
    fill(big, 1000, 'x');
    llm_ctx_init(&h);
    CHECK(llm_ctx_push_turn(&h, MSG_U, big), "压入失败");
    CHECK(LLM_ROLE_USER == h.role[0], "首条应为 user，实际 role=%u", h.role[0]);

    /* 再压两轮大的：字节上限会从最旧丢，但要保证不会以 assistant 开头 */
    CHECK(llm_ctx_push_turn(&h, MSG_U, big), "压入失败");
    CHECK(llm_ctx_push_turn(&h, MSG_U, big), "压入失败");
    CHECK(h.n > 0, "不该空");
    CHECK(LLM_ROLE_USER == h.role[0], "裁剪后首条应为 user，实际 role=%u", h.role[0]);

    n = llm_build_body("m", &h, MSG_U, out, sizeof(out));
    CHECK(n > 0, "build 返回 %d", n);
    {
        char rs[16][12];
        int rn = roles_of(out, rs, 16);

        /* rs[0]=system，rs[1] 必须是 user */
        CHECK(rn >= 2, "消息条数 %d", rn);
        CHECK(0 == strcmp(rs[1], "user"), "首条非 system 应为 user，实际 %s", rs[1]);
    }
    (void)roles;
}

/* 4b. drop_half 也不能让数组以 assistant 开头 */
static void t_drop_half_lead(void)
{
    llm_ctx_t h;

    printf("[4b] drop_half 后首条仍是 user\n");
    llm_ctx_init(&h);
    (void)llm_ctx_push_turn(&h, "u1", "a1");
    (void)llm_ctx_push_turn(&h, "u2", "a2");
    (void)llm_ctx_push_turn(&h, "u3", "a3");
    CHECK(6 == h.n, "3 轮应在条数上限内压入 6 条，实际 %u", h.n);
    CHECK(llm_ctx_drop_half(&h), "drop_half 应报告丢过");
    CHECK(LLM_ROLE_USER == h.role[0], "drop_half 后首条应为 user，实际 %u", h.role[0]);
    /* 丢一半（3 条）后剩 a2,u3,a3 → 首条是 assistant，必须再丢一条 → u3,a3 */
    CHECK(2 == h.n, "修正首条后应剩 2 条，实际 %u", h.n);
    CHECK(0 == strcmp(h.text[0], "u3"), "应剩最后一轮，实际 %s", h.text[0]);
    /* 再丢一次：全空 */
    CHECK(llm_ctx_drop_half(&h), "第二次 drop_half 也应报告丢过");
    CHECK(0 == h.n, "丢完应为空，实际 %u", h.n);
    CHECK(!llm_ctx_drop_half(&h), "空历史 drop_half 应返回 false（不再重试）");
}

/* 5. 超硬上限：缓冲给得极小 → 返回 -1，绝不返回被截断的长度 */
static void t_overflow(void)
{
    llm_ctx_t h;
    char out[256];
    int n = 0;

    printf("[5] 超硬上限报错而不截断\n");
    llm_ctx_init(&h);
    (void)llm_ctx_push_turn(&h, MSG_U, MSG_A);
    memset(out, 'Z', sizeof(out));
    out[sizeof(out) - 1] = '\0'; /* 便于下面的 strlen 检查 */
    n = llm_build_body("openrouter/free", &h, MSG_U, out, sizeof(out));
    CHECK(n < 0, "缓冲不足应返回 -1，实际 %d", n);
    /* 关键：返回负值时调用方不会发送，所以哪怕写了前缀也不会发出坏 JSON；
     * 这里只保证不返回"截断后的正长度"（上面 n<0 已覆盖） */
    CHECK(strlen(out) < sizeof(out), "失败路径也不应越界写");

    /* 刚好够的极端：把 cap 给到 strlen+1 应成功；少 1 字节应失败 */
    {
        char full[LLM_BODY_BUF_MAX];
        int flen = llm_build_body("openrouter/free", &h, MSG_U, full, sizeof(full));

        CHECK(flen > 0, "正常缓冲应成功，实际 %d", flen);
        CHECK(llm_build_body("openrouter/free", &h, MSG_U, out, (size_t)flen + 1) == flen,
              "cap=strlen+1 应成功");
        CHECK(llm_build_body("openrouter/free", &h, MSG_U, out, (size_t)flen) < 0,
              "cap=strlen 应失败（装不下结尾 \\0）");
    }
}

/* 6. 系统提示词在最前，且内容正确 */
static void t_system_first(void)
{
    llm_ctx_t h;
    char out[LLM_BODY_BUF_MAX];
    int n = 0;
    const char *sp = NULL;

    printf("[6] 系统提示词在最前\n");
    llm_ctx_init(&h);
    (void)llm_ctx_push_turn(&h, MSG_U, MSG_A);
    n = llm_build_body("m", &h, "再短一点", out, sizeof(out));
    CHECK(n > 0, "build 返回 %d", n);
    sp = strstr(out, "messages\":[{\"role\":\"system\"");
    CHECK(NULL != sp, "messages 首项必须是 system");
    CHECK(NULL != strstr(out, "纯文本"), "提示词应要求纯文本");
    CHECK(NULL != strstr(out, "320"), "提示词应提到 320 像素宽");
    /* system 在历史 user 之前 */
    CHECK(sp < strstr(out, MSG_U), "system 应在历史之前");
    /* 历史顺序：system, user(MSG_U), assistant(MSG_A), user(再短一点) */
    {
        char rs[16][12];
        int rn = roles_of(out, rs, 16);

        CHECK(4 == rn, "消息条数应为 4，实际 %d", rn);
        CHECK(0 == strcmp(rs[0], "system") && 0 == strcmp(rs[1], "user") &&
                  0 == strcmp(rs[2], "assistant") && 0 == strcmp(rs[3], "user"),
              "顺序不对: %s,%s,%s,%s", rs[0], rs[1], rs[2], rs[3]);
    }
}

/* 7. 转义：引号/反斜杠/换行/中文都不能拼出坏 JSON */
static void t_escape(void)
{
    llm_ctx_t h;
    char out[LLM_BODY_BUF_MAX];
    int n = 0;

    printf("[7] JSON 转义\n");
    llm_ctx_init(&h);
    n = llm_build_body("m", &h, "他说\"你好\"\\然后\n换行", out, sizeof(out));
    CHECK(n > 0, "build 返回 %d", n);
    CHECK(NULL != strstr(out, "\\\"你好\\\""), "双引号应被转义");
    CHECK(NULL != strstr(out, "\\\\然后"), "反斜杠应被转义");
    CHECK(NULL != strstr(out, "\\n换行"), "换行应被转义");
    /* 输出里不能出现裸换行（JSON 字符串内非法） */
    CHECK(NULL == strchr(out, '\n'), "JSON 内不应有裸换行");
}

/* 8. 单条超上限拒收（不截断） */
static void t_msg_max(void)
{
    llm_ctx_t h;
    char big[LLM_HIST_MSG_MAX + 2];

    printf("[8] 单条超上限拒收\n");
    fill(big, LLM_HIST_MSG_MAX + 1, 'y');
    llm_ctx_init(&h);
    CHECK(!llm_ctx_push(&h, LLM_ROLE_USER, big), "超长单条应拒收");
    CHECK(0 == h.n, "拒收后历史应为空，实际 %u", h.n);
    fill(big, LLM_HIST_MSG_MAX, 'y');
    CHECK(llm_ctx_push(&h, LLM_ROLE_USER, big), "正好上限应接受");
}

/* 9. 清空：init 后为空 */
static void t_clear(void)
{
    llm_ctx_t h;

    printf("[9] 清空历史\n");
    llm_ctx_init(&h);
    (void)llm_ctx_push_turn(&h, MSG_U, MSG_A);
    CHECK(2 == h.n, "压入后 2 条，实际 %u", h.n);
    llm_ctx_init(&h);
    CHECK(0 == h.n, "清空后应为空，实际 %u", h.n);
    CHECK(0 == llm_ctx_chars(&h), "清空后字节 0");
}

/* 10. 半截回复不入历史（与 llm_client.c 用同一判定 llm_ctx_commit_ok） */
static void t_half_reply(void)
{
    llm_ctx_t h;

    printf("[10] 半截回复不入历史\n");
    llm_ctx_init(&h);
    /* 被取消：即便有部分内容也不入 */
    CHECK(!llm_ctx_commit_ok(true, true, true), "取消的半截回复不应入历史");
    /* 出错/断流：complete=false */
    CHECK(!llm_ctx_commit_ok(false, false, true), "出错/断流的回复不应入历史");
    /* 空回复 */
    CHECK(!llm_ctx_commit_ok(true, false, false), "空回复不应入历史");
    /* 完整收到 */
    CHECK(llm_ctx_commit_ok(true, false, true), "完整回复应入历史");
    /* 模拟"上一轮被取消 → 历史没进"，紧接着的追问只带 system + 本轮 user */
    {
        char out[LLM_BODY_BUF_MAX];
        int n = llm_build_body("m", &h, "刚才说的第二本", out, sizeof(out));
        char rs[16][12];
        int rn = 0;

        CHECK(n > 0, "build 返回 %d", n);
        rn = roles_of(out, rs, 16);
        CHECK(2 == rn, "历史为空时应只有 system+user，实际 %d", rn);
        CHECK(0 == strcmp(rs[1], "user"), "第二条应为 user");
        CHECK(NULL != strstr(out, "刚才说的第二本"), "应含本轮输入");
        CHECK(NULL == strstr(out, MSG_A), "不应带旧 assistant 回复");
    }
}

/* 把每个用例的代表性请求体打到 stdout，供 run.sh 用 Python json.loads 复核 */
static void dump_json(const char *name, const char *json)
{
    printf("JSON %s %s\n", name, json);
}

int main(void)
{
    llm_ctx_t h;
    char out[LLM_BODY_BUF_MAX];

    t_empty();
    t_msg_limit();
    t_byte_limit();
    t_lead_user();
    t_drop_half_lead();
    t_overflow();
    t_system_first();
    t_escape();
    t_msg_max();
    t_clear();
    t_half_reply();

    printf("\n%d passed, %d failed\n", s_pass, s_fail);

    /* JSON 可解析性复核（stdout 的 JSON 行交给 run.sh 的 python） */
    llm_ctx_init(&h);
    llm_build_body("openrouter/free", &h, MSG_U, out, sizeof(out));
    dump_json("empty", out);
    (void)llm_ctx_push_turn(&h, MSG_U, MSG_A);
    (void)llm_ctx_push_turn(&h, "把第二本展开讲讲", "三体讲的是…");
    llm_build_body("openrouter/free", &h, "再短一点", out, sizeof(out));
    dump_json("multi", out);
    {
        llm_ctx_t e;
        char q[LLM_BODY_BUF_MAX];

        llm_ctx_init(&e);
        llm_build_body("m", &e, "带\"引号\"和\\反斜杠", q, sizeof(q));
        dump_json("escape", q);
    }

    return (0 == s_fail) ? 0 : 1;
}
