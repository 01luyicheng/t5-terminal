/**
 * @file llm_client.h
 * @brief 大模型对话客户端：HTTPS(TOFU 指纹固定) / HTTP + SSE 流式
 *
 * 设计口径：
 * - 不引入第三方 HTTP/JSON 库之外的东西；JSON 用树内 cJSON，TLS 用树内 mbedtls。
 * - 证书不做 CA 链校验，改用与 SSH 主机密钥一致的"首次信任 + 指纹固定"（TOFU）：
 *   首次连接记录证书 SHA-256，之后指纹变化直接拒绝，需在配置页重置指纹。
 * - key 只写 KV（加密落盘），不进日志、不进镜像 strings；界面按掩码显示。
 */
#ifndef __LLM_CLIENT_H__
#define __LLM_CLIENT_H__

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 会话内多轮上下文（OpenAI 兼容 messages 数组） ----------
 * 上限与规则统一在 llm_ctx.h（纯逻辑，开发机可单测）：
 * - LLM_HIST_MAX_MSGS   历史最多 8 条 user/assistant（不含 system）
 * - LLM_HIST_MAX_CHARS  历史总字符（UTF-8 字节）≤ 2400
 * - LLM_HIST_MSG_MAX    单条历史消息上限（与 LLM_TEXT_MAX 同口径）
 * - LLM_BODY_BUF_MAX    请求体缓冲硬上限（拼超即报错，绝不截断后发）
 * 裁剪从最旧开始丢，保证首条永远是 user；当前本轮 user 不参与裁剪。 */
#include "llm_ctx.h"

#define LLM_TEXT_MAX  LLM_USER_INPUT_MAX /* 单条用户输入上限（见 llm_ctx.h） */
#define LLM_REPLY_MAX LLM_HIST_MSG_MAX   /* 回复上限 = 单条历史消息上限 */
#define LLM_KEY_MAX   160
#define LLM_HOST_MAX  100
#define LLM_MODEL_MAX 48

typedef enum {
    LLM_IDLE = 0,
    LLM_BUSY,
    LLM_DONE,
    LLM_ERROR,
} LLM_STATE_E;

/**
 * @brief 读取配置（用于配置页回显）
 * @return 0 至少读到 host；<0 KV 错误
 */
int llm_load_cfg(char *key, size_t key_len, char *host, size_t host_len, char *model,
                 size_t model_len);

/**
 * @brief 保存配置：空字段表示保留原值
 */
int llm_save_cfg(const char *key, const char *host, const char *model);

bool llm_has_key(void);

/**
 * @brief 发起一轮对话（后台线程执行，立即返回）
 * @return 0 已受理；<0 忙 / 未配置 / 线程创建失败
 */
int llm_send(const char *text);

LLM_STATE_E llm_state(void);

/* 流式回复快照（BUSY 期间持续增长；调用方按需拷贝展示） */
const char *llm_reply(void);

const char *llm_error(void);

/* UI 收尾：DONE/ERROR → IDLE，并清空回复缓冲 */
void llm_ack(void);

/* 取消当前请求（最长 3 s 内生效，受 recv 超时限制） */
void llm_cancel(void);

/* 清空上下文历史（保留配置）：界面"清空对话"调用 */
void llm_clear_history(void);

/* 兼容旧名：语义等同 llm_clear_history（清历史，不动配置） */
#define llm_clear_context llm_clear_history

/* 已固定的证书指纹（短格式，无则返回空串） */
const char *llm_pin_text(void);

/* 清除证书指纹（服务端换证书后使用） */
void llm_forget_pin(void);

#ifdef __cplusplus
}
#endif

#endif /* __LLM_CLIENT_H__ */
