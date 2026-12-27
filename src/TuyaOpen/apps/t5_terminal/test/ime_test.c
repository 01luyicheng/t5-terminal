/**
 * @file ime_test.c
 * @brief 云输入法纯逻辑主机测试：退避状态机 + 候选栏排版 + ctx 环形 + UTF-8/音节
 *
 * 不依赖 SDK/LVGL：只链接 ime_logic.c（真机 ui_kbd/gateway_client 用同一实现）。
 * 覆盖（与需求对应）：
 *   1. 失败分类：429/超时/网络/5xx 可退避；401/404/413/-2 等 fatal
 *   2. 退避节奏：首次 1s，之后翻倍，上限 8s；成功清零；uint32 回绕安全
 *   3. 候选栏排布：放得下几个显示几个；首个超宽裁到可用宽；空/0 宽边界
 *   4. ctx 环形：满 8 词后覆盖最旧，快照按旧→新；空词忽略；超长按字符截断
 *   5. UTF-8 拷贝：不切半截多字节字符；坏序列不写坏缓冲
 *   6. 合法音节结尾：woyao/jintiantianqibucuo 为真，woy/n 为假
 *
 * 用法：test/run_ime.sh（编译 + 运行一条命令跑完）
 */

#include "ime_logic.h"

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

/* 1. 错误分类 */
static void t_classify(void)
{
    printf("[1] 错误分类\n");
    CHECK(IME_ERR_RETRY == ime_err_classify(429), "429 应退避");
    CHECK(IME_ERR_RETRY == ime_err_classify(408), "408 应退避");
    CHECK(IME_ERR_RETRY == ime_err_classify(500), "500 应退避");
    CHECK(IME_ERR_RETRY == ime_err_classify(503), "503 应退避");
    CHECK(IME_ERR_RETRY == ime_err_classify(-1), "-1(超时/网络) 应退避");
    CHECK(IME_ERR_FATAL == ime_err_classify(401), "401 应 fatal");
    CHECK(IME_ERR_FATAL == ime_err_classify(403), "403 应 fatal");
    CHECK(IME_ERR_FATAL == ime_err_classify(404), "404 应 fatal");
    CHECK(IME_ERR_FATAL == ime_err_classify(405), "405 应 fatal");
    CHECK(IME_ERR_FATAL == ime_err_classify(413), "413 应 fatal");
    CHECK(IME_ERR_FATAL == ime_err_classify(400), "400 应 fatal");
    CHECK(IME_ERR_FATAL == ime_err_classify(501), "501 应 fatal");
    CHECK(IME_ERR_FATAL == ime_err_classify(-2), "-2(未配置) 应 fatal");
}

/* 2. 退避节奏与恢复 */
static void t_backoff(void)
{
    ime_backoff_t b;
    uint32_t now = 5000u;

    printf("[2] 退避状态机（1s→2s→4s→8s 上限）\n");
    ime_backoff_reset(&b);
    CHECK(ime_backoff_allowed(&b, now), "初始应允许");
    CHECK(!ime_backoff_fatal(&b), "初始非 fatal");

    CHECK(1000u == ime_backoff_on_error(&b, 429, now), "首次退避应 1000ms");
    CHECK(!ime_backoff_allowed(&b, now + 999), "999ms 时仍未到点");
    CHECK(ime_backoff_allowed(&b, now + 1000), "1000ms 到点允许");
    now += 1000;
    CHECK(2000u == ime_backoff_on_error(&b, -1, now), "第二次应 2000ms");
    now += 2000;
    CHECK(4000u == ime_backoff_on_error(&b, 503, now), "第三次应 4000ms");
    now += 4000;
    CHECK(8000u == ime_backoff_on_error(&b, 429, now), "第四次应 8000ms");
    now += 8000;
    CHECK(8000u == ime_backoff_on_error(&b, 429, now), "继续失败仍上限 8000ms");
    CHECK(!ime_backoff_allowed(&b, now + 7999), "上限档 7999ms 未到点");
    CHECK(ime_backoff_allowed(&b, now + 8000), "上限档 8000ms 到点");
    ime_backoff_on_ok(&b);
    CHECK(ime_backoff_allowed(&b, now), "成功后立即允许");
    CHECK(1000u == ime_backoff_on_error(&b, 429, now), "成功后退避重新从 1000ms 起");

    /* 回绕：next_ok 越过 uint32 最大值仍正确 */
    ime_backoff_reset(&b);
    now = 0xFFFFFF00u;
    (void)ime_backoff_on_error(&b, 429, now);
    CHECK(!ime_backoff_allowed(&b, now + 999), "回绕前 999ms 未到点");
    CHECK(ime_backoff_allowed(&b, now + 1000), "回绕后 1000ms 到点");

    /* fatal：永远不允许，直到 on_ok/reset */
    ime_backoff_reset(&b);
    CHECK(0u == ime_backoff_on_error(&b, 401, now), "fatal 不排退避");
    CHECK(ime_backoff_fatal(&b), "应置 fatal");
    CHECK(!ime_backoff_allowed(&b, now + 100000), "fatal 期间恒不允许");
    ime_backoff_on_ok(&b);
    CHECK(!ime_backoff_fatal(&b) && ime_backoff_allowed(&b, now), "on_ok 清 fatal");
}

/* 3. 候选栏排版 */
static void t_bar_fit(void)
{
    ime_bar_fit_t fit;
    int w1[3] = {44, 44, 44};
    int w2[9] = {40, 44, 48, 52, 56, 60, 40, 40, 40};
    int w3[2] = {400, 40};

    printf("[3] 候选栏排版计算\n");
    ime_bar_fit(NULL, 0, 270, 2, 9, &fit);
    CHECK(0 == fit.count, "n=0 应显示 0");
    ime_bar_fit(w1, 3, 0, 2, 9, &fit);
    CHECK(0 == fit.count, "avail=0 应显示 0");
    ime_bar_fit(w1, 3, -10, 2, 9, &fit);
    CHECK(0 == fit.count, "avail<0 应显示 0");

    ime_bar_fit(w1, 3, 100, 2, 9, &fit);
    CHECK(2 == fit.count, "100 宽应放 2 个（44+2+44=90），实际 %d", fit.count);
    CHECK(44 == fit.width[0] && 44 == fit.width[1], "宽度应为 44/44");

    ime_bar_fit(w2, 9, 270, 2, 9, &fit);
    /* 40+2+44+2+48+2+52=190；+2+56=248；+2+60=310>270 → 5 个 */
    CHECK(5 == fit.count, "270 宽应放 5 个，实际 %d", fit.count);
    {
        int sum = 0;

        for (int i = 0; i < fit.count; i++) {
            sum += fit.width[i] + ((i > 0) ? 2 : 0);
        }
        CHECK(sum <= 270, "总宽 %d 不应超过可用宽 270", sum);
    }

    ime_bar_fit(w2, 9, 270, 2, 2, &fit);
    CHECK(2 == fit.count, "max_slots=2 应截到 2，实际 %d", fit.count);

    ime_bar_fit(w3, 2, 270, 2, 9, &fit);
    CHECK(1 == fit.count && 270 == fit.width[0],
          "首个超宽应裁到可用宽并保留 1 个（count=%d w=%d）", fit.count, fit.width[0]);
}

/* 4. ctx 环形缓冲 */
static void t_ctx_ring(void)
{
    ime_ctx_ring_t r;
    const char *out[IME_CTX_MAX];
    char words[IME_CTX_MAX][16];

    printf("[4] ctx 联想环形缓冲\n");
    ime_ctx_init(&r);
    CHECK(0 == ime_ctx_snapshot(&r, out, IME_CTX_MAX), "初始为空");
    ime_ctx_push(&r, "");
    ime_ctx_push(&r, NULL);
    CHECK(0 == ime_ctx_snapshot(&r, out, IME_CTX_MAX), "空词/NULL 忽略");

    for (int i = 0; i < IME_CTX_MAX; i++) {
        snprintf(words[i], sizeof(words[i]), "w%d", i);
        ime_ctx_push(&r, words[i]);
    }
    CHECK(IME_CTX_MAX == ime_ctx_snapshot(&r, out, IME_CTX_MAX), "应存满 8 项");
    CHECK(0 == strcmp(out[0], "w0") && 0 == strcmp(out[7], "w7"), "顺序应为旧→新");

    /* 第 9 个覆盖最旧 w0 */
    ime_ctx_push(&r, "w8");
    CHECK(IME_CTX_MAX == ime_ctx_snapshot(&r, out, IME_CTX_MAX), "覆盖后仍 8 项");
    CHECK(0 == strcmp(out[0], "w1") && 0 == strcmp(out[7], "w8"),
          "覆盖后首项应为 w1，末项 w8（实际 %s..%s）", out[0], out[7]);
    ime_ctx_push(&r, "w9");
    (void)ime_ctx_snapshot(&r, out, IME_CTX_MAX);
    CHECK(0 == strcmp(out[0], "w2") && 0 == strcmp(out[7], "w9"), "再次覆盖 w2..w9");

    /* snapshot max 截断：只取最旧的 max 项 */
    CHECK(3 == ime_ctx_snapshot(&r, out, 3), "max=3 应返回 3");
    CHECK(0 == strcmp(out[0], "w2") && 0 == strcmp(out[2], "w4"), "应取最旧 3 项");

    /* 超长词按完整字符截断：22 汉字=66B → 21 汉字=63B */
    ime_ctx_init(&r);
    {
        char big[80];
        int n = 0;

        for (int i = 0; i < 22; i++) {
            memcpy(big + n, "字", 3);
            n += 3;
        }
        big[n] = '\0';
        ime_ctx_push(&r, big);
        CHECK(1 == ime_ctx_snapshot(&r, out, IME_CTX_MAX), "应存 1 项");
        CHECK(strlen(out[0]) == 63, "应截到 63B（21 汉字），实际 %zu", strlen(out[0]));
        CHECK(0 == strncmp(out[0], "字字", 6), "内容应为完整汉字");
    }
}

/* 5. UTF-8 拷贝 */
static void t_utf8_copy(void)
{
    char buf[16];

    printf("[5] UTF-8 安全拷贝\n");
    CHECK(0 == ime_utf8_copy(buf, 0, "abc"), "cap=0 返回 0");
    CHECK(0 == ime_utf8_copy(buf, 1, "abc") && '\0' == buf[0], "cap=1 只留 NUL");
    CHECK(6 == ime_utf8_copy(buf, 16, "你好"), "2 汉字=6B");
    CHECK(0 == strcmp(buf, "你好"), "内容正确");
    CHECK(6 == ime_utf8_copy(buf, 7, "你好世界"), "cap=7 恰放 2 汉字");
    CHECK(0 == strcmp(buf, "你好"), "应截到 2 汉字，实际 %s", buf);
    CHECK(3 == ime_utf8_copy(buf, 5, "你好"), "cap=5 只放 1 汉字（3B）");
    CHECK(0 == strcmp(buf, "你"), "应只放“你”");
    /* 坏序列：半截汉字不应被写入 */
    buf[0] = 'X';
    CHECK(0 == ime_utf8_copy(buf, sizeof(buf), "\xE4\xBD"), "半截 3B 汉字应停止");
    CHECK('\0' == buf[0], "坏序列不应写入任何字节");
}

/* 6. 合法音节结尾 */
static void t_syllable(void)
{
    printf("[6] 拼音合法音节结尾\n");
    CHECK(ime_py_ends_with_syllable("woyao"), "woyao 应以 yao 结尾");
    CHECK(ime_py_ends_with_syllable("jintiantianqibucuo"), "长串应以 cuo 结尾");
    CHECK(ime_py_ends_with_syllable("ni"), "ni 合法");
    CHECK(ime_py_ends_with_syllable("niha"), "niha 应以 ha 结尾");
    CHECK(!ime_py_ends_with_syllable("woy"), "woy 非法结尾");
    CHECK(!ime_py_ends_with_syllable("n"), "n 非法");
    CHECK(!ime_py_ends_with_syllable(""), "空串为假");
    CHECK(!ime_py_ends_with_syllable(NULL), "NULL 为假");
}

int main(void)
{
    t_classify();
    t_backoff();
    t_bar_fit();
    t_ctx_ring();
    t_utf8_copy();
    t_syllable();

    printf("\n%d passed, %d failed\n", s_pass, s_fail);
    return (0 == s_fail) ? 0 : 1;
}
