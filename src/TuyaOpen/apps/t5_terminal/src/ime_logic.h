/**
 * @file ime_logic.h
 * @brief 云输入法纯逻辑（不依赖 SDK/LVGL，可在开发机单独编译测试）
 *
 * 从 ui_kbd/gateway_client 里抽出的四块判定，真机与主机测试共用同一实现：
 *   1. 失败分类 + 退避状态机（429/超时/网络退避可恢复；401/404 等直通并提示）；
 *   2. 候选栏排版（给定每个候选的像素宽，算出能完整放下的候选数与按钮宽）；
 *   3. ctx 联想词环形缓冲（上屏后按序保存最近 N 词，供下次请求携带）；
 *   4. 拼音合法音节结尾判定（配合 500ms 静默 / ≥200ms 节流提前触发候选）。
 *
 * 线程：调用方均在 LVGL 线程；本模块无状态共享（状态由调用方结构体持有）。
 */
#ifndef __IME_LOGIC_H__
#define __IME_LOGIC_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 退避常量（设计：首次 1s，之后翻倍，上限 8s） ---------- */
#define IME_BACKOFF_FIRST_MS 1000u
#define IME_BACKOFF_MAX_MS   8000u
#define IME_MANUAL_MIN_MS    200u /* 合法音节结尾提前触发的节流下限 */
#define IME_AUTO_TRIGGER_MS  500u /* 静默自动触发延时 */

/* ---------- 候选栏/ctx 容量 ---------- */
#define IME_BAR_MAX_SLOTS 9 /* 每页候选数上限（与服务端一致） */
#define IME_CTX_MAX       8 /* ctx 联想词项数 */
#define IME_CTX_WORD_MAX  64 /* 单个 ctx 词 UTF-8 字节上限（与候选缓冲一致，含 NUL） */

/** 失败分类：RETRY=退避后可恢复；FATAL=英文直通并提示一次（需重新开启/修配置） */
typedef enum {
    IME_ERR_RETRY = 0,
    IME_ERR_FATAL = 1,
} ime_err_class_t;

/** 退避状态（调用方持有；ms 为单调时钟，允许 uint32 回绕） */
typedef struct {
    uint32_t next_ok_ms; /* 下次允许发起请求的时刻（0=立即） */
    uint32_t wait_ms;    /* 当前退避时长（0=未退避） */
    uint8_t fatal;       /* 1=FATAL 已触发，忽略所有请求直至 on_ok/reset */
} ime_backoff_t;

/** 初始化/清空退避状态（等同开启一次新的 IME 会话） */
void ime_backoff_reset(ime_backoff_t *b);

/**
 * @brief 按 gw_status_t.err_code 分类（HTTP 状态码或本地负错误码）
 *
 * FATAL：401/403/404/405/410/413、400 其他 4xx、501、-2（未配置网关地址）；
 * RETRY：429（限流）、408、5xx（501 除外）、-1（超时/连接/解析失败）。
 */
ime_err_class_t ime_err_classify(int err_code);

/**
 * @brief 记录一次失败并推进退避
 * @return 本次退避时长 ms（FATAL 返回 0）
 */
uint32_t ime_backoff_on_error(ime_backoff_t *b, int err_code, uint32_t now_ms);

/** 一次成功响应：清除退避与 fatal（服务恢复） */
void ime_backoff_on_ok(ime_backoff_t *b);

/** 当前是否允许发起请求（非 fatal 且已过退避截止时刻；uint32 回绕安全） */
bool ime_backoff_allowed(const ime_backoff_t *b, uint32_t now_ms);

/** 是否已进入 fatal 直通态 */
bool ime_backoff_fatal(const ime_backoff_t *b);

/* ---------- 候选栏排版 ---------- */

typedef struct {
    int count; /* 实际显示的候选数（0..max_slots） */
    int width[IME_BAR_MAX_SLOTS]; /* 每个显示按钮的宽度 px（第一个放不下时裁到 avail_w） */
} ime_bar_fit_t;

/**
 * @brief 计算横向候选栏可完整放下的候选数量与按钮宽度
 *
 * 从第 0 个起依次尝试；放不下就停止（不拆候选、不跳过前面的）。特殊：
 * 第 1 个候选本身宽于 avail_w 时仍显示 1 个并把按钮宽裁到 avail_w（文字 DOT 截断）。
 * @param need_w     每个候选按钮期望宽（px，含左右内边距）
 * @param n          候选数
 * @param avail_w    候选区可用宽（已扣除 padding 与最右“下页”钮）
 * @param gap        相邻按钮间距
 * @param max_slots  最多显示几个（≤ IME_BAR_MAX_SLOTS）
 * @param out        输出结果（NULL 时 no-op）
 */
void ime_bar_fit(const int *need_w, int n, int avail_w, int gap, int max_slots,
                 ime_bar_fit_t *out);

/* ---------- ctx 联想词环形缓冲 ---------- */

typedef struct {
    char words[IME_CTX_MAX][IME_CTX_WORD_MAX];
    int n;    /* 已存词数（0..IME_CTX_MAX） */
    int head; /* 最旧词下标（环形） */
} ime_ctx_ring_t;

/** 清空环形缓冲 */
void ime_ctx_init(ime_ctx_ring_t *r);

/** 压入一个上屏词（空串忽略；超长按完整 UTF-8 字符截断） */
void ime_ctx_push(ime_ctx_ring_t *r, const char *word);

/**
 * @brief 按从旧到新顺序输出词指针（供构造 gw_ime 的 ctx 指针数组）
 * @return 实际输出项数
 */
int ime_ctx_snapshot(const ime_ctx_ring_t *r, const char **out, int max);

/* ---------- UTF-8 与拼音判定 ---------- */

/**
 * @brief 按完整 UTF-8 字符拷贝，最多写 cap-1 字节 + NUL（绝不切半截多字节字符）
 * @return 实际拷贝的字节数（不含 NUL）
 */
size_t ime_utf8_copy(char *dst, size_t cap, const char *src);

/**
 * @brief 判断拼音串是否以合法音节结尾（如 "woyao" 以 yao 结尾为真，"woy" 为假）
 *
 * 音节表与服务端 gateway/app/engines/ime_engine.py 的 _PYLLABLES_RAW 对齐。
 */
bool ime_py_ends_with_syllable(const char *py);

#ifdef __cplusplus
}
#endif

#endif /* __IME_LOGIC_H__ */
