/**
 * @file llm_ctx.h
 * @brief 会话内多轮上下文与请求体拼接：不依赖 SDK 的纯逻辑（开发机可单测）
 *
 * 拆出来的原因：历史裁剪与 OpenAI messages 数组拼接的规则最容易出错（首条必须
 * 是 user、双上限裁剪、超缓冲不能截断），而这些规则不需要 tal_ 平台接口 / socket
 * / TLS。纯函数放在本文件 + llm_ctx.c，主机测试（test/）直接编译这两份即可覆盖，
 * llm_client.c 只负责加锁、持有一份 llm_ctx_t 并调用它们。
 */
#ifndef __LLM_CTX_H__
#define __LLM_CTX_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 上限（同时约束，从最旧丢） ----------
 * 条数：8 条 user/assistant（不含 system）；总字符：2400（UTF-8 字节，按 strlen
 * 口径即字节数）；单条：1024（与 llm_client.h 的 LLM_REPLY_MAX 同口径——assistant
 * 回复最长就是 1024，若单条上限按 user 输入的 220 算，长回复会被整条拒收，
 * 追问就断了；user 输入仍由 LLM_TEXT_MAX=220 在 llm_send 入口拦）。
 * 当前轮 user 消息不参与裁剪——它由 llm_build_body 单独拼在末尾。 */
#define LLM_HIST_MAX_MSGS  8
#define LLM_HIST_MAX_CHARS 2400
#define LLM_HIST_MSG_MAX   1024

/* 单条用户输入上限（llm_client.h 的 LLM_TEXT_MAX 就是它；界面/入口都按它拦） */
#define LLM_USER_INPUT_MAX 220

/* ---------- 请求体缓冲硬上限（按最坏情况算，不按最乐观估计） ----------
 * 旧实现 malloc(4096) 并在 build 时"边拼边 snprintf 截断"，历史一变长就会
 * 发出被截断的坏 JSON。这里先把上限算出来：
 *   (历史总字符 2400 + 本轮输入 220) × 最坏转义膨胀 6 字节/字符
 *   + 固定开销 512（model 48、system 提示词约 120、每条消息结构 ~36×9、外层）
 * = 16232，取 16384。典型中文输入不触发转义，实际体长只有 2~3 KB，
 * 但缓冲按最坏留足，拼出来超过它一律报错而不是截断后发。 */
#define LLM_JSON_ESC_WORST 6
#define LLM_BODY_FIXED_MAX 512
#define LLM_BODY_BUF_MAX                                            \
    ((LLM_HIST_MAX_CHARS + LLM_USER_INPUT_MAX) * LLM_JSON_ESC_WORST + \
     LLM_BODY_FIXED_MAX)

/* 角色（与 OpenAI messages 的 role 对应） */
#define LLM_ROLE_USER 1
#define LLM_ROLE_ASST 2

/* 系统提示词：固定一条，不计入历史条数。屏幕只有 320 像素宽，渲染不了 Markdown
 * 表格/代码块，所以明确要求纯文本 + 简短。 */
#define LLM_SYSTEM_PROMPT \
    "你是随身终端上的助手。回答尽量简短，用纯文本，不要用 Markdown 表格或代码块" \
    "（屏幕只有 320 像素宽）。用用户的语言回答。"

/* 历史容器：固定大小、无动态分配（PSRAM 紧张，历史也必须可预期） */
typedef struct {
    uint8_t n;                                  /* 有效条数 */
    uint8_t role[LLM_HIST_MAX_MSGS];            /* LLM_ROLE_USER / LLM_ROLE_ASST */
    char text[LLM_HIST_MAX_MSGS][LLM_HIST_MSG_MAX + 1];
} llm_ctx_t;

/* 清空（不改配置，只清历史） */
void llm_ctx_init(llm_ctx_t *h);

/**
 * @brief 一次请求的结果是否值得写入历史（半截回复不入历史）
 * @param done      是否完整收到（收到 [DONE] / 服务端正常收尾）
 * @param aborted   是否被用户取消
 * @param has_reply 回复缓冲是否非空
 * 半截回复（取消、出错、断流）写进历史会让后续追问基于一句残句，反而更错；
 * 空回复写进去则会让历史里出现空 assistant 消息，同样有害。
 * 收成一处的目的是让 llm_client 与主机测试用同一判定。
 */
static inline bool llm_ctx_commit_ok(bool done, bool aborted, bool has_reply)
{
    return done && !aborted && has_reply;
}

/* 历史当前总字节数（strlen 之和） */
size_t llm_ctx_chars(const llm_ctx_t *h);

/**
 * @brief 压入一条历史（user 或 assistant）
 * @return true 成功；false 单条超过 LLM_HIST_MSG_MAX（调用方应已保证，这里是兜底）
 * 说明：先按条数上限腾位，压入后再按总字节上限裁剪（丢最旧），保证首条是 user。
 * 成对入栈请用 llm_ctx_push_turn：分两次压可能被中间的裁剪拆散。
 */
bool llm_ctx_push(llm_ctx_t *h, uint8_t role, const char *text);

/**
 * @brief 一轮完整对话（user 提问 + assistant 回复）成对压入
 * @return true 成功；false 单条超限
 * 成对压入的原因：裁剪只会在"对"的边界上丢，user 提问和它的回复不会一边留
 * 一边丢，上下文不会出现"回复还在、问题没了"的错位。
 */
bool llm_ctx_push_turn(llm_ctx_t *h, const char *user, const char *assistant);

/**
 * @brief 按双上限裁剪 + 保证首条是 user（服务端 400/413 重试用）
 * @return 是否真的丢了东西（没东西可丢返回 false，调用方据此判定"重试无意义"）
 */
bool llm_ctx_drop_half(llm_ctx_t *h);

/**
 * @brief 拼 chat/completions 请求体（system 在最前 + 历史 + 本轮 user）
 * @param model 模型名（不转义以外的处理，调用方保证不含引号）
 * @param h     历史（可为空）
 * @param user  本轮用户输入
 * @param out   输出缓冲
 * @param cap   输出缓冲容量
 * @return 实际长度（>0）；-1 表示拼出来装不下（调用方按"内容过长"报错，不发送）
 */
int llm_build_body(const char *model, const llm_ctx_t *h, const char *user, char *out,
                   size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* __LLM_CTX_H__ */
