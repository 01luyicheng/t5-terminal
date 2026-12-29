/**
 * @file gw_logic.h
 * @brief 网关纯逻辑（不依赖 SDK/LVGL，可在开发机单独编译测试）
 *
 * 从 gateway_client.c 里抽出的三块判定，真机与主机测试共用同一实现：
 *   1. 自动 ping 的退避节奏（开机/Wi-Fi 重连触发，失败 5s→15s→30s→60s 封顶）；
 *   2. 网关错误码 → 人话文案（401/429/413/5xx，见 gateway/README.md §7）；
 *   3. 44 字节标准 PCM WAV 头拼装（语音输入不落盘，内存拼头直传）。
 *
 * 线程：调用方均在 LVGL 线程（退避状态由 gateway_client 模块持有）。
 */
#ifndef __GW_LOGIC_H__
#define __GW_LOGIC_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 自动 ping 退避 ---------- */

/* 设计口径：开机后首次 ping 立即发（wait=0），失败后按 5s→15s→30s→60s 退避，
 * 之后固定 60s 重试，直到成功；成功后 5min 再探一次（保持 gw_available 的
 * 10min 可用缓存不过期）。 */
#define GW_AUTO_PING_FIRST_MS 0u
#define GW_AUTO_PING_MAX_MS   60000u
#define GW_AUTO_PING_OK_MS    (5u * 60u * 1000u) /* 成功后下一次探测间隔 */

/** 退避状态（调用方持有；ms 为单调时钟，允许 uint32 回绕） */
typedef struct {
    uint32_t next_ms;  /* 下次允许发起自动 ping 的时刻（0=立即/未排程） */
    uint32_t wait_ms;  /* 当前退避时长（0=尚未失败过） */
    uint8_t failures;  /* 连续失败次数（仅用于选档，不无限增长） */
} gw_ping_backoff_t;

/** 初始化/复位（刚开机或刚重连：立即允许首次 ping） */
void gw_ping_backoff_reset(gw_ping_backoff_t *b);

/** 当前是否允许发起自动 ping（uint32 回绕安全） */
bool gw_ping_backoff_allowed(const gw_ping_backoff_t *b, uint32_t now_ms);

/**
 * @brief 记录一次失败并推进退避
 * @return 本次排程的等待时长 ms（0 表示不该调——调用方负责只在允许时调）
 */
uint32_t gw_ping_backoff_on_error(gw_ping_backoff_t *b, uint32_t now_ms);

/** 一次成功：清零失败档位，并排程 5min 后的下一次探测（防 1s 心跳打爆网关） */
void gw_ping_backoff_on_ok(gw_ping_backoff_t *b, uint32_t now_ms);

/** 当前退避档位时长（0/5s/15s/30s/60s；供日志与 UI 提示） */
uint32_t gw_ping_backoff_wait_ms(const gw_ping_backoff_t *b);

/* ---------- 错误码 → 人话 ---------- */

/**
 * @brief 按 HTTP 状态码翻译网关错误文案（gateway/README.md §7 口径）
 *
 * 401 令牌无效 / 429 限流 / 413 请求过大 / 502·503·504 网关不可用；
 * 其他状态码与 0（无状态码=本地连接失败）返回 NULL，由调用方沿用既有文案。
 */
const char *gw_err_text_for_http(int status);

/**
 * @brief 按网关业务错误码（HTTP 200 的 body.code）翻译文案
 * 只覆盖 ASR 侧高频码（11 请求体过大 / 18 录音过长），其余返回 NULL。
 */
const char *gw_err_text_for_code(int code);

/**
 * @brief 服务地址是否指向本设备配置的网关（用于把网关错误码翻成人话）
 *
 * 判定口径：llm_host 与 gw_host 的 host:port 相同（忽略 scheme 前缀与路径），
 * 或两者 host 相同且都是默认端口。纯字符串比较，不碰网络/配置存储。
 * @param llm_host LLM 服务地址（"https://host:port/..." 或 "host:port"）
 * @param gw_host  网关地址（同格式）
 * @return true 指向同一端点
 */
bool gw_same_endpoint(const char *llm_host, const char *gw_host);

/* ---------- WAV 头 ---------- */

/** 标准 PCM WAV 头固定 44 字节（RIFF 12 + fmt 24 + data 8） */
#define GW_WAV_HEAD_LEN 44

/**
 * @brief 拼 44 字节标准 PCM WAV 头（小端）
 * @param data_len PCM 字节数（不含头）
 * @return 写入字节数（恒为 GW_WAV_HEAD_LEN）；head 为 NULL 时返回 0
 */
size_t gw_wav_head_make(uint8_t *head, uint32_t data_len, uint32_t rate, uint16_t ch, uint16_t bits);

#ifdef __cplusplus
}
#endif

#endif /* __GW_LOGIC_H__ */
