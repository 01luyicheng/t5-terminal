/**
 * @file t5_http.h
 * @brief 公共 HTTP/TLS 客户端层：把 5 套各抄上千行的 HTTP/TLS 骨架收敛为一处实现
 *
 * 背景（docs/audit/02_HTTP_TLS客户端层.md）：gateway_client / weather_client /
 * llm_client / http_dl 各自复制粘贴了端点解析、TLS 握手（mbedtls + 哑 CA + TOFU
 * 指纹固定）、BIO 收发、明文 select 门控、读头/读体/chunked 解码、超时与错误码。
 * 同一个 bug 在一处修了、其余两三处继续存在（明文 select 忽略 EOF、TLS BIO 无
 * select 门控致无限阻塞、4 套 TOFU 实现口径不一）。本模块把"共同的部分"收到一处，
 * 各客户端只保留业务解析与 JSON 字段。
 *
 * 收敛范围（4/5 客户端）：http_dl / llm_client / weather_client / gateway_client
 * 改用本层。ssh_client 传输层不同（SSH 二进制帧 + 自研 aes-ctr/hmac，非 HTTP/TLS
 * 客户端），不纳入，见 docs/audit/30_修复_t5_http.md。
 *
 * ============ TLS 校验策略（唯一入口，收紧只改此处） ============
 * 当前策略：哑 CA 链 + 回调内 *flags = 0 清空 X.509 校验位，信任判断只靠
 * TOFU 证书 SHA-256 指纹固定（首次记录、之后指纹不符即拒绝）。
 * 这是审计 11 号 P1 指出的"跳过主机名/有效期校验"，本次整改"只收敛、不收紧"
 * （收紧改变安全行为，属独立决策）。要收紧（启用 CN/SAN 与有效期校验、或预置
 * 公网域名 CA 根）时，只改 t5_http.c 的 __tls_config() 一处即可，4 个客户端同步生效。
 * ================================================================
 */
#ifndef __T5_HTTP_H__
#define __T5_HTTP_H__

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 统一超时口径（所有客户端共用，替代各自散落的常量） ----------
 * 说明：各客户端原先超时不一致（网关 PING 3s/TTS 12s+20s、天气连 12s/读 8s/总
 * 20s、LLM 连 12s/读 8s/总 90s、下载断流 15s）。本层收敛"连接/读/总"三个口径为
 * 一组公共常量；各客户端仍可在自己的任务层保留业务总时限（如 LLM SSE 90s 的
 * 流式总窗口），但底层连接超时与单次读超时统一走这里。 */
#define T5_HTTP_CONNECT_TIMEOUT_MS 12000u /* TCP 连接 + TLS 握手单次上限 */
#define T5_HTTP_READ_TIMEOUT_MS    8000u /* 单次 recv 兜底（select 门控实际更短） */
#define T5_HTTP_TOTAL_TIMEOUT_MS   20000u /* 默认请求总超时（无特殊业务时） */

/* 单次 select 门控等待时长：防 tkl_net_recv 对阻塞 socket 先 select(NULL)
 * 无限等可读（BK7258 平台特性），让取消/超时/EOF 判定在门控循环里生效 */
#define T5_HTTP_SELECT_MS 200u

/* TOFU 指纹在 KV 中的存储格式：host|SHA256HEX（与 gateway/llm 原实现一致，
 * 换主机时同 host 才沿用指纹） */
#define T5_HTTP_PIN_FMT "%s|%s"

/* ---------- 取消机制 ----------
 * 取消标志由调用方持有，经 open_cfg.abort 或 t5_http_set_abort 交给本层。用法：
 *   static volatile bool s_abort = false;
 *   open_cfg.abort = &s_abort;   // 打开连接时装配（握手期即可取消）
 *   ...
 *   s_abort = true;              // 请求取消（llm_cancel / 下载停止）
 * 本层在每次 select 门控/收发前检查该标志，命中返回 T5_HTTP_RR_CANCEL。 */
typedef volatile bool t5_http_abort_t;

/* ---------- 连接对象 ----------
 * 一次请求一个，栈上分配。open 成功后 fd/tls 有效，调用方用 send/recv 收发，
 * 用完必须 close 释放（close 统一处理 close_notify + fd + SSL 上下文）。
 * 成员由本层读写，调用方不直接碰 mbedtls 上下文。 */
typedef struct {
    int      fd;        /* TCP socket，-1 无效 */
    bool     tls;       /* true=已/待做 TLS 握手 */
    bool     chunked;   /* 响应体为 chunked 传输编码（内部维护） */
    uint32_t chunk_left; /* chunked 当前块剩余字节（内部维护） */
    void    *ssl;       /* mbedtls_ssl_context*（本层内部，调用方不直接访问） */
    void    *conf;      /* mbedtls_ssl_config*（本层内部） */
    void    *ssl_owner; /* 取消标志槽（内部，装配 abort 用） */
} t5_http_conn_t;

/* 连接打开参数 */
typedef struct {
    bool     tls;              /* true=HTTPS（走 TLS 握手）；false=明文 HTTP */
    const char *host;          /* 主机名（TLS SNI/校验 + HTTP Host 头）；不含 scheme/port/path */
    uint16_t port;             /* 端口（0 时按 scheme 补默认：443/80） */
    const char *pin_kv_key;    /* TOFU 指纹 KV 键；明文连接可传 NULL */
    uint32_t connect_deadline; /* 连接+握手截止毫秒时刻（调用方 __now_ms()+超时） */
    t5_http_abort_t *abort;    /* 取消标志（可选）；open 内部装配，握手期即可被取消 */
    const char *log_tag;       /* 日志前缀（如 "gw"/"weather"/"llm"/"dl"）；NULL 用 "http" */
} t5_http_open_cfg_t;

/* 读结果码（收发共用，统一口径）：
 *   >0  实际读到字节数
 *    0  对端优雅关闭（EOF）/ chunked 终结块
 *   -1  连接错误
 *   -2  取消（调用方设 *T5_HTTP_ABORT() 为 1 后，下一次读/发返回 -2）
 *   -3  超时（deadline 到期）
 *   -4  分块传输编码格式错误 */
#define T5_HTTP_RR_OK     0
#define T5_HTTP_RR_ERR   (-1)
#define T5_HTTP_RR_CANCEL (-2)
#define T5_HTTP_RR_TIMEOUT (-3)
#define T5_HTTP_RR_CHUNK (-4)

/* 把调用方的取消标志挂到连接对象上（open 后可选；recommended 走 open_cfg.abort）。
 * abort 为 NULL 表示无取消能力。 */
void t5_http_set_abort(t5_http_conn_t *c, t5_http_abort_t *abort);

/* ---------- TOFU 证书指纹 ----------
 * 打开 TLS 连接前调用：从 KV 载入该 host 已固定的指纹（无则清空待首次固定）。
 * pin_kv_key 为 NULL 时 TOFU 退化为"不固定、不校验"（仅用于明文或测试）。 */
void t5_http_tofu_load(const char *pin_kv_key, const char *host);

/* 查询当前 TOFU 状态（配置页"指纹查看"用）：mismatch 为 true 表示最近一次握手
 * 指纹不符被拒。pin_kv_key 指定客户端分区（weather_pin/llm_pin/gw_pin）。
 * 返回 true 表示该分区当前有已固定指纹（*hex_out 回填人话文本，调用方缓冲至少
 * 80 字节；无指纹返回 false）。hex_out/mismatch_out 均可传 NULL。 */
bool t5_http_tofu_snapshot(const char *pin_kv_key, char *hex_out, size_t hex_out_len,
                           bool *mismatch_out);

/* 清除指定分区的已固定指纹（配置页"重置指纹"用）：删 KV + 清内存态。下次连接
 * 重新 TOFU。pin_kv_key 为 NULL 时为空操作。 */
void t5_http_tofu_forget(const char *pin_kv_key);

/* 查询最近一次"新固定"的指纹短文本（供 llm/weather 的指纹显示：显示最近固定
 * 的那张证书指纹，而非加载态）。pin_kv_key 为 NULL 返回空串。mismatch 同 snapshot。 */
void t5_http_tofu_pinned_text(const char *pin_kv_key, char *out, size_t out_len,
                              bool *mismatch_out);

/* ---------- 连接生命周期 ---------- */

/* 打开连接：DNS 解析 + TCP connect（+可选 TLS 握手 + TOFU 指纹固定）。
 * 成功返回 0 并填 c->fd/c->tls；失败返回负值并在 err 回填人话文案（≤err_len）。
 * 失败时已释放本次连接的全部资源，调用方无需 close。
 * 取消：若挂过 abort 且被置位，握手提前结束返回失败（err="已取消"）。 */
int t5_http_open(t5_http_conn_t *c, const t5_http_open_cfg_t *cfg, char *err, size_t err_len);

/* 关闭连接：close_notify（仅 TLS 且握手成功过）+ 关 fd + 释放 SSL 上下文。
 * 幂等：未打开（fd<0）时安全空操作。调用方在请求结束/失败路径统一调用。 */
void t5_http_close(t5_http_conn_t *c);

/* ---------- 收发 ----------

 * 发送：把 buf 前 len 字节全部发出。TLS 与明文统一走本函数（含 WANT_READ/WRITE
 * 重试）。成功返回 0；取消/超时/错误返回负值（-2/-3/-1）。deadline 语义同读。 */
int t5_http_send(t5_http_conn_t *c, const void *buf, size_t len, uint32_t deadline);

/* 读：读到 buf 最多 want 字节。返回 >0 字节数；0=EOF；负值见 T5_HTTP_RR_*。
 * chunked 解码：公共层只负责解析头时识别 Transfer-Encoding: chunked 并置
 * c->chunked，不做解码（各客户端保留各自原有 chunk 状态机，行为不变）。
 * 明文分支：select 门控 + recv==0 立即返回 0（EOF 即结束，修复审计 P1 的
 * "TCP EOF 当超时空转"bug，与 http_dl 阶段1修复口径一致）。 */
int t5_http_recv(t5_http_conn_t *c, void *buf, size_t want, uint32_t deadline);

/* ---------- HTTP 头解析 ----------

 * 逐字节读响应头直到 \r\n\r\n，解析状态码 / chunked / Content-Length。
 * 成功返回 0 并回填 status/cl（cl 为 NULL 时不回填）；失败返回负值（透传读结果码，
 * -4=头超长，由本层用 hdr_cap 判定，调用方无需关心）。 */
int t5_http_read_headers(t5_http_conn_t *c, int *status, uint64_t *content_length,
                         char *hdr, size_t hdr_cap, uint32_t deadline);

#endif /* __T5_HTTP_H__ */

#ifdef __cplusplus
}
#endif
