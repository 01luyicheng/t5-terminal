/**
 * @file t5_http.c
 * @brief 公共 HTTP/TLS 客户端层实现：连接 / TLS 握手(TOFU) / 收发 / 头体解析
 *
 * 设计目标：把 gateway_client / weather_client / llm_client / http_dl 四处
 * 复制粘贴的"传输骨架"（端点解析除外，见各客户端）收敛为一处实现。本模块只做
 * 传输与协议框架，不碰业务 JSON（各客户端自留）。
 *
 * 关键统一点（对应审计 02 / 11 / 30）：
 *  - TLS 校验策略只此一处：哑 CA 链 + 回调清 flags + TOFU 指纹固定（不收紧）。
 *  - TLS BIO 与明文分支统一 select 门控：BK7258 的 tkl_net_recv 对阻塞 socket
 *    先 select(NULL) 无限等可读，SO_RCVTIMEO 管不到那一步——本层在每次 recv
 *    前用 tal_net_select(200ms) 门控，超时/取消/EOF 判定因此能在循环里生效。
 *  - 明文分支 EOF 即返回 0（修复"TCP EOF 当超时空转"被复制到多处的 bug）。
 *  - 超时口径统一：连接/读/总三个公共常量。
 *  - TOFU 一套实现：host|指纹 存 KV，按 KV 键分区状态（支持多客户端并发），
 *    mismatch 统一入口 + 重置。
 */
#include "t5_http.h"

#include "tal_api.h"
#include "tal_kv.h"
#include "tls_lock.h" /* 跨模块 TLS 握手串行化锁（与 llm/weather/gateway 共用） */

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/sha256.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 内部小工具 ============================ */

static uint32_t __now_ms(void)
{
    return (uint32_t)tal_system_get_millisecond();
}

/* ============================ TOFU 状态（一套实现，按 KV 键分区） ============================ */

/* 各客户端原先各有一份 s_pin_hex/s_pin_mismatch（weather/gateway/llm），且锁
 * 粒度不一。收敛后：TOFU 逻辑（指纹比对/首次固定/mismatch）只此一份，按
 * pin_kv_key 分区存储——天气线程与网关/LLM 线程并发时互不干扰（各查各的分区）。
 * 哑 CA 链/熵源/drbg 是进程级单例，无状态可分，直接共享（并发由 tls_lock 保证）。 */
#define T5_HTTP_PIN_SLOTS 4

typedef struct {
    bool     used;       /* 该槽位是否已绑定一个 pin_kv_key */
    char     kv_key[24]; /* 绑定的 KV 键（weather_pin / llm_pin / gw_pin） */
    char     host[96];   /* 当前请求 host（KV host|hex 的前缀） */
    char     pin_hex[80];/* 已固定指纹（SHA256 64 hex） */
    bool     mismatch;   /* 最近一次握手指纹不符被拒 */
    char     pinned_text[80]; /* 最近一次"新固定"的短文本（供 llm/weather 指纹显示） */
} t5_http_pin_slot_t;

static t5_http_pin_slot_t s_pin_slots[T5_HTTP_PIN_SLOTS];

/* 按 KV 键查分区；未命中则懒分配并绑定该 key。NULL 键返回 NULL（明文/测试无分区）。
 * 分区在首次 t5_http_tofu_load / 握手 __verify_cb 时按需分配。 */
static t5_http_pin_slot_t *__slot_of(const char *pin_kv_key)
{
    int i = 0;

    if (NULL == pin_kv_key) {
        return NULL;
    }
    for (i = 0; i < T5_HTTP_PIN_SLOTS; i++) {
        if (s_pin_slots[i].used && 0 == strcmp(s_pin_slots[i].kv_key, pin_kv_key)) {
            return &s_pin_slots[i];
        }
    }
    for (i = 0; i < T5_HTTP_PIN_SLOTS; i++) {
        if (!s_pin_slots[i].used) {
            memset(&s_pin_slots[i], 0, sizeof(s_pin_slots[i]));
            snprintf(s_pin_slots[i].kv_key, sizeof(s_pin_slots[i].kv_key), "%s", pin_kv_key);
            s_pin_slots[i].used = true;
            return &s_pin_slots[i];
        }
    }
    return NULL; /* 并发 TLS 客户端超过 T5_HTTP_PIN_SLOTS 个 */
}

/* 首次固定写 KV（TOFU）：host|hex 落盘。pin_kv_key 为 NULL 时不落盘（仅内存态）。 */
static void __pin_record(const char *pin_kv_key, const char *host, const char *hex)
{
    if (NULL != pin_kv_key) {
        char val[176];

        snprintf(val, sizeof(val), "%s|%s", host, hex);
        (void)tal_kv_set(pin_kv_key, (const uint8_t *)val, strlen(val));
    }
}

/* 把 32 字节 SHA-256 转 64 位小写 hex */
static void __sha256_hex(const uint8_t *buf, size_t len, char *out)
{
    uint8_t hash[32];
    size_t i = 0;

    (void)mbedtls_sha256(buf, len, hash, 0);
    for (i = 0; i < sizeof(hash); i++) {
        snprintf(out + i * 2, 3, "%02x", hash[i]);
    }
    out[64] = '\0';
}

/* 从 KV 载入 host 的固定指纹（host|hex 格式，同 host 才沿用）。NULL 键=不固定。
 * 载入即清该槽 mismatch（新一轮请求重新开始）。 */
void t5_http_tofu_load(const char *pin_kv_key, const char *host)
{
    t5_http_pin_slot_t *slot = (NULL != pin_kv_key) ? __slot_of(pin_kv_key) : NULL;

    if (NULL == slot) {
        return;
    }
    slot->mismatch = false;
    snprintf(slot->host, sizeof(slot->host), "%s", (NULL != host) ? host : "");

    {
        uint8_t *kv = NULL;
        size_t klen = 0;
        char val[176];

        val[0] = '\0';
        if (OPRT_OK != tal_kv_get(slot->kv_key, &kv, &klen) || NULL == kv || 0 == klen) {
            if (NULL != kv) {
                tal_kv_free(kv);
            }
            slot->pin_hex[0] = '\0';
            return;
        }
        if (klen > sizeof(val) - 1) {
            klen = sizeof(val) - 1;
        }
        memcpy(val, kv, klen);
        val[klen] = '\0';
        tal_kv_free(kv);
        {
            char *bar = strchr(val, '|');

            if (NULL != bar) {
                *bar = '\0';
                if (0 == strcmp(val, slot->host)) {
                    snprintf(slot->pin_hex, sizeof(slot->pin_hex), "%s", bar + 1);
                } else {
                    slot->pin_hex[0] = '\0'; /* 换主机：按首次处理 */
                }
            }
        }
    }
}

bool t5_http_tofu_snapshot(const char *pin_kv_key, char *hex_out, size_t hex_out_len,
                           bool *mismatch_out)
{
    const t5_http_pin_slot_t *slot = (NULL != pin_kv_key) ? __slot_of(pin_kv_key) : NULL;

    if (NULL != hex_out && hex_out_len > 0) {
        if (NULL != slot && '\0' != slot->pin_hex[0]) {
            snprintf(hex_out, hex_out_len, "指纹 %.16s…", slot->pin_hex);
        } else {
            snprintf(hex_out, hex_out_len, "%s", "指纹未设置");
        }
    }
    if (NULL != mismatch_out) {
        *mismatch_out = (NULL != slot) && slot->mismatch;
    }
    return (NULL != slot) && ('\0' != slot->pin_hex[0]);
}

void t5_http_tofu_pinned_text(const char *pin_kv_key, char *out, size_t out_len,
                              bool *mismatch_out)
{
    const t5_http_pin_slot_t *slot = (NULL != pin_kv_key) ? __slot_of(pin_kv_key) : NULL;

    if (NULL != out && out_len > 0) {
        if (NULL != slot && '\0' != slot->pinned_text[0]) {
            snprintf(out, out_len, "%s", slot->pinned_text);
        } else {
            out[0] = '\0';
        }
    }
    if (NULL != mismatch_out) {
        *mismatch_out = (NULL != slot) && slot->mismatch;
    }
}

void t5_http_tofu_forget(const char *pin_kv_key)
{
    t5_http_pin_slot_t *slot = (NULL != pin_kv_key) ? __slot_of(pin_kv_key) : NULL;

    if (NULL == slot) {
        return;
    }
    (void)tal_kv_del(slot->kv_key);
    slot->pin_hex[0] = '\0';
    slot->mismatch = false;
    PR_NOTICE("t5_http: pin cleared (%s)", slot->kv_key);
}

/* ============================ TLS（校验策略唯一入口） ============================ */

/* 哑 CA 链：永不 parse 任何证书。why 必须存在：mbedtls 3.1.0 的
 * ssl_parse_certificate_verify 在 authmode==VERIFY_REQUIRED 且 ca_chain==NULL 时
 * 无条件返回 MBEDTLS_ERR_SSL_CA_CHAIN_REQUIRED（-0x7680，非 fatal alert）——挂一个
 * 空链仅满足引擎前置检查。信任判断完全由 __verify_cb 的 TOFU 承担，链上 flags
 * 由回调清空。要收紧（启用 CN/SAN/有效期）只改本函数。 */
static mbedtls_entropy_context  s_entropy;
static mbedtls_ctr_drbg_context s_drbg;
static bool                     s_rng_ok = false;
static mbedtls_x509_crt         s_dummy_ca;

/* mbedtls 内部调试输出（threshold 3，仅握手期几十行）。审计指出 weather 生产代码
 * 残留此开关，这里统一由编译期开关控制，默认关。仅在 T5_HTTP_TLS_DEBUG 下才被
 * __tls_config 引用，避免默认构建的 unused-function 告警。 */
#ifdef T5_HTTP_TLS_DEBUG
static void __mbedtls_dbg(void *ctx, int level, const char *file, int line, const char *str)
{
    (void)ctx;
    (void)level;
    PR_DEBUG_RAW("%s:%04d: %s", file, line, str);
}
#endif

/* TOFU 证书校验回调：depth==0 叶子证书取 SHA-256，与该键分区的已固定指纹比对：
 * 同指纹放行；不符返回 X509_CERT_VERIFY_FAILED（REQUIRED 下握手失败）；首次固定
 * 写 KV。链上 X.509 校验位由 __tls_config 统一清空。 */
static int __verify_cb(void *data, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
    char hex[65];
    const char *pin_kv_key = (const char *)data;
    t5_http_pin_slot_t *slot = (NULL != pin_kv_key) ? __slot_of(pin_kv_key) : NULL;

    /* X.509 链校验位在此显式清零：authmode=REQUIRED 时，只要 flags 非 0（自签
     * 证书不在哑 CA 链、有效期等），mbedtls 仍会让握手失败——即使回调返回 0。
     * 信任判断只由下面的 TOFU 指纹承担（与 ssh known_hosts 同模型）。此行为与
     * 收敛前 weather/llm/gateway 的 *flags=0 一致，见 36 号复查 P0-1。 */
    *flags = 0;

    if (depth != 0 || NULL == crt || 0 == crt->raw.len) {
        return 0;
    }
    if (NULL == slot) {
        return 0; /* 无分区（明文/测试）：不固定 */
    }

    __sha256_hex(crt->raw.p, crt->raw.len, hex);

    if (slot->mismatch) {
        return 0; /* 已判定不符：本次握手注定失败，避免重复写 KV/日志 */
    }

    if ('\0' != slot->pin_hex[0]) {
        if (0 == strcmp(slot->pin_hex, hex)) {
            return 0; /* 固定指纹一致：放行 */
        }
        slot->mismatch = true;
        PR_ERR("t5_http tls: fingerprint mismatch, handshake rejected");
        return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
    }

    /* 首次：记录 host|指纹 到 KV（pin_kv_key 非 NULL 时；明文/测试无键则仅内存态） */
    snprintf(slot->pin_hex, sizeof(slot->pin_hex), "%s", hex);
    snprintf(slot->pinned_text, sizeof(slot->pinned_text), "指纹 %.16s…", hex);
    __pin_record(pin_kv_key, slot->host, hex);
    PR_NOTICE("t5_http tls: pinned new certificate %.16s", hex);
    return 0;
}

/* 统一 TLS 配置：这是全项目唯一的 TLS 校验策略入口（收紧只改这里）。
 * 当前策略（审计 11 P1，本次不收紧）：哑 CA 链 + 回调清 flags + TOFU 指纹固定。 */
static int __tls_config(mbedtls_ssl_config *conf, mbedtls_ssl_context *ssl, const char *host,
                        const char *pin_kv_key)
{
    if (0 != mbedtls_ssl_config_defaults(conf, MBEDTLS_SSL_IS_CLIENT,
                                        MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT)) {
        return -1;
    }
    mbedtls_ssl_conf_authmode(conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(conf, &s_dummy_ca, NULL);
    mbedtls_ssl_conf_verify(conf, __verify_cb, (void *)pin_kv_key);
    mbedtls_ssl_conf_rng(conf, mbedtls_ctr_drbg_random, &s_drbg);
#ifdef T5_HTTP_TLS_DEBUG
    mbedtls_ssl_conf_dbg(conf, __mbedtls_dbg, NULL);
    mbedtls_debug_set_threshold(3);
#endif

    if (0 != mbedtls_ssl_setup(ssl, conf)) {
        return -1;
    }
    mbedtls_ssl_set_hostname(ssl, host);
    return 0;
}

/* ============================ BIO（TLS 底层收发） ============================ */

static int __bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    t5_http_conn_t *c = (t5_http_conn_t *)ctx;
    int n = tal_net_send(c->fd, (const void *)buf, (uint32_t)len);

    return (n < 0) ? MBEDTLS_ERR_NET_SEND_FAILED : n;
}

/* TLS BIO 读：先 200ms select 门控再 recv。tkl_net_recv 对阻塞 socket 先
 * select(NULL) 无限等可读，SO_RCVTIMEO 管不到那一步，不经门控时 mbedtls 握手/
 * 读会在"TCP 连上但对端不出数据/链路静默丢失"里永久阻塞（门控写法与明文分支
 * 一致，见 __recv_once）。门控超时返回 WANT_READ，交上层握手循环/__recv_once
 * 按各自截止时间重试；select 报可读后 recv 却得 0 字节 = 对端关闭，按
 * NET_CONN_RESET 报错（返回 0 会被 mbedtls 按 EOF 语义转成 CONN_EOF，此处按
 * 传输故障上报，失败原因更直观）。 */
static int __bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    t5_http_conn_t *c = (t5_http_conn_t *)ctx;
    TUYA_FD_SET_T rf;
    int sel;
    int n;

    tal_net_fd_zero(&rf);
    tal_net_fd_set(c->fd, &rf);
    sel = tal_net_select(c->fd + 1, &rf, NULL, NULL, T5_HTTP_SELECT_MS);
    if (sel < 0) {
        return MBEDTLS_ERR_NET_RECV_FAILED;
    }
    if (0 == sel) {
        return MBEDTLS_ERR_SSL_WANT_READ; /* 200ms 没数据：交上层按截止时间重试 */
    }
    n = tal_net_recv(c->fd, (void *)buf, (uint32_t)len);
    if (n < 0) {
        return MBEDTLS_ERR_NET_RECV_FAILED;
    }
    if (0 == n) {
        return MBEDTLS_ERR_NET_CONN_RESET; /* select 报可读却 0 字节 = 对端关闭 */
    }
    return n;
}

/* ============================ 取消钩子 ============================ */

static t5_http_abort_t *__get_abort(t5_http_conn_t *c)
{
    /* abort 指针与 SSL 上下文指针互斥存放（ssl_owner）：一个连接要么 TLS 要么
     * 需要 abort 钩子，且都由 open 装配，close/重开时清空。 */
    return (t5_http_abort_t *)c->ssl_owner;
}

static bool __aborted(t5_http_conn_t *c)
{
    t5_http_abort_t *a = __get_abort(c);
    return (NULL != a) && (*a);
}

/* 挂取消标志（open 成功后调用；close 时随连接对象清零）。abort 为 NULL 表示无取消 */
void t5_http_set_abort(t5_http_conn_t *c, t5_http_abort_t *abort)
{
    if (NULL != c) {
        c->ssl_owner = (void *)abort;
    }
}

/* ============================ 连接打开 ============================ */

static void __conn_free_ssl(t5_http_conn_t *c)
{
    if (NULL != c->ssl) {
        mbedtls_ssl_free((mbedtls_ssl_context *)c->ssl);
        c->ssl = NULL;
    }
    if (NULL != c->conf) {
        mbedtls_ssl_config_free((mbedtls_ssl_config *)c->conf);
        c->conf = NULL;
    }
}

/* 打开 TLS 握手（含 select 门控由 mbedtls 自身超时语义 + WANT_READ 重试承担）。
 * 成功返回 0；失败返回 -1（slot->mismatch 已置位时调用方据此给人话）。 */
static int __tls_handshake(t5_http_conn_t *c, const char *host, const char *pin_kv_key,
                           uint32_t deadline)
{
    int rt = 0;
    bool locked = false;

    if (!s_rng_ok) {
        mbedtls_entropy_init(&s_entropy);
        mbedtls_ctr_drbg_init(&s_drbg);
        if (0 != mbedtls_ctr_drbg_seed(&s_drbg, mbedtls_entropy_func, &s_entropy, NULL, 0)) {
            PR_ERR("t5_http tls: drbg seed failed");
            return -1;
        }
        mbedtls_x509_crt_init(&s_dummy_ca);
        s_rng_ok = true;
    }

    if (0 != __tls_config((mbedtls_ssl_config *)c->conf, (mbedtls_ssl_context *)c->ssl, host,
                          pin_kv_key)) {
        return -1;
    }
    mbedtls_ssl_set_bio((mbedtls_ssl_context *)c->ssl, c, __bio_send, __bio_recv, NULL);

    /* 跨模块握手串行化：与 llm/weather/gateway 共用 tls_lock（mbedtls 全局 RNG/entropy
     * 与 SSL context 非并发安全）。只锁握手指，结束即释放。锁缺失（极端 boot）降级
     * 为不加锁直接握手，不阻断。 */
    locked = (OPRT_OK == tls_handshake_lock());

    for (;;) {
        if (__aborted(c)) {
            if (locked) {
                tls_handshake_unlock();
            }
            return -1;
        }
        if ((int32_t)(deadline - __now_ms()) <= 0) {
            PR_ERR("t5_http tls: handshake timeout");
            if (locked) {
                tls_handshake_unlock();
            }
            return -1;
        }
        rt = mbedtls_ssl_handshake((mbedtls_ssl_context *)c->ssl);
        if (0 == rt) {
            if (locked) {
                tls_handshake_unlock();
            }
            return 0;
        }
        if (MBEDTLS_ERR_SSL_WANT_READ == rt || MBEDTLS_ERR_SSL_WANT_WRITE == rt) {
            tal_system_sleep(10);
            continue;
        }
        PR_ERR("t5_http tls: handshake failed: -0x%04x", (unsigned)(-rt));
        if (locked) {
            tls_handshake_unlock();
        }
        return -1;
    }
}

int t5_http_open(t5_http_conn_t *c, const t5_http_open_cfg_t *cfg, char *err, size_t err_len)
{
    TUYA_IP_ADDR_T addr;
    uint16_t port = cfg->port;

    if (NULL == err || 0 == err_len) {
        return -1;
    }
    err[0] = '\0';
    if (NULL == c || NULL == cfg || NULL == cfg->host) {
        snprintf(err, err_len, "参数错误");
        return -1;
    }

    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->ssl_owner = (void *)cfg->abort; /* 装配取消标志（握手期即可被取消） */
    c->chunked = false;
    c->chunk_left = 0;
    c->ssl = NULL;
    c->conf = NULL;

    if (0 == port) {
        port = cfg->tls ? 443 : 80;
    }

    /* TOFU 载入（仅 TLS 且有 KV 键时有意义；明文连接无指纹概念） */
    if (cfg->tls && NULL != cfg->pin_kv_key) {
        t5_http_tofu_load(cfg->pin_kv_key, cfg->host);
    }

    /* 下面几条调试日志是排障用的：域名解析和 TCP 连接这两步没有超时保护，
     * 一旦卡住，看最后一条停在哪一步就知道死在哪 */
    PR_DEBUG("t5_http: dns %s", cfg->host);
    if (OPRT_OK != tal_net_gethostbyname(cfg->host, &addr)) {
        snprintf(err, err_len, "域名解析失败");
        return -1;
    }
    PR_DEBUG("t5_http: dns ok");
    c->fd = tal_net_socket_create(PROTOCOL_TCP);
    if (c->fd < 0) {
        snprintf(err, err_len, "创建 socket 失败");
        return -1;
    }
    (void)tal_net_set_timeout(c->fd, T5_HTTP_READ_TIMEOUT_MS, TRANS_RECV);
    (void)tal_net_set_timeout(c->fd, 5000, TRANS_SEND);

    PR_DEBUG("t5_http: connect %s:%u", cfg->host, (unsigned)port);
    if (0 != tal_net_connect(c->fd, addr, port)) {
        snprintf(err, err_len, "连接服务端失败");
        tal_net_close(c->fd);
        c->fd = -1;
        return -1;
    }
    PR_DEBUG("t5_http: connected");

    c->tls = cfg->tls;
    if (cfg->tls) {
        /* 分配 SSL 上下文（连接生命周期内有效，close 释放） */
        c->ssl = calloc(1, sizeof(mbedtls_ssl_context));
        c->conf = calloc(1, sizeof(mbedtls_ssl_config));
        if (NULL == c->ssl || NULL == c->conf) {
            __conn_free_ssl(c);
            snprintf(err, err_len, "内存不足");
            tal_net_close(c->fd);
            c->fd = -1;
            return -1;
        }
        if (0 != __tls_handshake(c, cfg->host, cfg->pin_kv_key, cfg->connect_deadline)) {
            __conn_free_ssl(c);
            {
                bool mm = false;
                if (NULL != cfg->pin_kv_key) {
                    (void)t5_http_tofu_snapshot(cfg->pin_kv_key, NULL, 0, &mm);
                }
                if (mm) {
                    snprintf(err, err_len, "证书指纹不符，已拒绝");
                } else {
                    snprintf(err, err_len, "TLS 握手失败");
                }
            }
            tal_net_close(c->fd);
            c->fd = -1;
            return -1;
        }
    }
    return 0;
}

void t5_http_close(t5_http_conn_t *c)
{
    if (NULL == c) {
        return;
    }
    if (c->fd >= 0) {
        if (c->tls && NULL != c->ssl) {
            /* 仅当 SSL 上下文存在（setup 过）才发 close_notify：open 失败已释放置 NULL，
             * 对未建立/已出错的 SSL 发关包无意义且可能空指针。 */
            (void)mbedtls_ssl_close_notify((mbedtls_ssl_context *)c->ssl);
        }
        (void)tal_net_close(c->fd);
        c->fd = -1;
    }
    __conn_free_ssl(c);
}

/* ============================ 收发（明文 + TLS 统一门控） ============================ */

/* 批量读一次到 *p（最多 len 字节，可返回少于此）。返回约定：
 *   >0 实际读到字节数（可能 < len）
 *    0 EOF（明文对端关闭 / TLS 对端 close_notify）
 *   -1 连接错误；-2 取消；-3 门控到点无数据（调用方按 deadline 重试）
 *
 * 修复 P1-2（复查 36）：原实现每次只读 1 字节（明文 recv(fd,b,1)、TLS
 * ssl_read(...,1)），8KB 块 = 8192 次 select+recv，TLS 记录未凑齐时更糟。
 * 现改为：明文一次 select 门控后批量 recv 剩余 want（与旧 http_dl
 * ea4b948:http_dl.c:361/369 的收法一致）；TLS 一次读 want 字节
 * （mbedtls_ssl_read 内部即缓冲读取，返回 1..want）。WANT_READ/WANT_WRITE
 * 与 P2-2（复查 36）：不再原样透传 -3，而是 sleep(10) 后在调用方 deadline
 * 内重试（与旧 llm __net_read 一致），弱网/慢链路不再"读一半报超时"。
 * 语义与逐字节版完全等价：EOF→0、错误→-1、取消→-2、deadline 外无数据→-3。 */
static int __recv_once(t5_http_conn_t *c, uint8_t *p, size_t len, uint32_t deadline)
{
    if (len == 0) {
        return 0;
    }
    if (__aborted(c)) {
        return -2;
    }
    if ((int32_t)(deadline - __now_ms()) <= 0) {
        return -3;
    }
    if (c->tls) {
        int r;

        for (;;) {
            r = mbedtls_ssl_read((mbedtls_ssl_context *)c->ssl, p, (uint32_t)len);
            if (MBEDTLS_ERR_SSL_WANT_READ == r || MBEDTLS_ERR_SSL_WANT_WRITE == r) {
                if (__aborted(c)) {
                    return -2;
                }
                if ((int32_t)(deadline - __now_ms()) <= 0) {
                    return -3;
                }
                tal_system_sleep(10); /* P2-2：deadline 内重试，不冒泡给调用方 */
                continue;
            }
            if (MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY == r) {
                return 0;
            }
            return (r < 0) ? -1 : r;
        }
    }

    /* 明文分支：200ms select 门控（修复"TCP EOF 当超时空转"bug）。select 报可读
     * 后批量 recv（一次最多 len，P1-2：不再每字节一次 syscall）：
     * >0 数据；0=对端优雅关闭，直接返回 0（EOF 即结束）；<0 链路错误 */
    {
        TUYA_FD_SET_T rf;
        int sel;
        int r;

        tal_net_fd_zero(&rf);
        tal_net_fd_set(c->fd, &rf);
        sel = tal_net_select(c->fd + 1, &rf, NULL, NULL, T5_HTTP_SELECT_MS);
        if (sel < 0) {
            return -1;
        }
        if (0 == sel) {
            return -3; /* 门控到点没数据：交回调用方按 deadline 重试 */
        }
        r = tal_net_recv(c->fd, p, (uint32_t)len);
        if (r < 0) {
            return -1;
        }
        if (0 == r) {
            return 0; /* EOF：结束，不空转 */
        }
        return r;
    }
}

int t5_http_recv(t5_http_conn_t *c, void *buf, size_t want, uint32_t deadline)
{
    size_t off = 0;

    if (0 == want) {
        return 0;
    }
    while (off < want) {
        int r = __recv_once(c, (uint8_t *)buf + off, want - off, deadline);

        if (r < 0) {
            if (-3 == r && off > 0) {
                break; /* 超时但已有部分数据：返回已读部分 */
            }
            return r; /* -1 错 / -2 取消 / -3 纯超时 */
        }
        if (0 == r) {
            break; /* EOF：返回已读部分（可能为 0） */
        }
        off += (size_t)r;
    }
    return (int)off;
}

int t5_http_send(t5_http_conn_t *c, const void *buf, size_t len, uint32_t deadline)
{
    size_t sent = 0;

    while (sent < len) {
        if (__aborted(c)) {
            return -2;
        }
        if ((int32_t)(deadline - __now_ms()) <= 0) {
            return -3;
        }
        if (c->tls) {
            int r = mbedtls_ssl_write((mbedtls_ssl_context *)c->ssl,
                                     (const unsigned char *)buf + sent, len - sent);
            if (MBEDTLS_ERR_SSL_WANT_READ == r || MBEDTLS_ERR_SSL_WANT_WRITE == r) {
                tal_system_sleep(10);
                continue;
            }
            if (r < 0) {
                return -1;
            }
            sent += (size_t)r;
        } else {
            int r = tal_net_send(c->fd, (const unsigned char *)buf + sent, (uint32_t)(len - sent));
            if (r <= 0) {
                return -1;
            }
            sent += (size_t)r;
        }
    }
    return 0;
}

/* ============================ 头解析 ============================ */

/* 从一行头文本 [start,end) 找小写 key 的值。返回 NULL 表示无该头。
 * key 后必须紧跟 ':'（防 Content-Type 误匹配 Content-TypeXxx）。 */
static const char *__hdr_value(const char *start, const char *end, const char *key)
{
    size_t klen = strlen(key);

    if ((size_t)(end - start) < klen) {
        return NULL;
    }
    if (0 != strncasecmp(start, key, klen)) {
        return NULL;
    }
    if (start[klen] != ':') {
        return NULL;
    }
    return start + klen + 1;
}

int t5_http_read_headers(t5_http_conn_t *c, int *status, uint64_t *content_length,
                         char *hdr, size_t hdr_cap, uint32_t deadline)
{
    size_t hn = 0;
    const char *body;

    if (NULL != hdr && hdr_cap > 0) {
        hdr[0] = '\0';
    }
    for (;;) {
        int r = t5_http_recv(c, (hdr ? (char *)hdr + hn : NULL), 1, deadline);

        if (r < 0) {
            return r;
        }
        if (0 == r) {
            return -1; /* 头没收完对端就关连接 */
        }
        hn++;
        if (hdr && hn >= hdr_cap - 1) {
            return -4; /* 头超长 */
        }
        if (hn >= 4 && hdr && 0 == memcmp(hdr + hn - 4, "\r\n\r\n", 4)) {
            break;
        }
    }
    if (NULL == hdr) {
        return 0; /* 调用方不要头文本（丢弃已读字节） */
    }
    hdr[hn] = '\0';

    *status = 0;
    {
        const char *sp = strchr(hdr, ' ');

        if (NULL != sp) {
            *status = atoi(sp + 1);
        }
    }

    body = strstr(hdr, "\r\n\r\n");
    if (NULL != body) {
        const char *p = strstr(hdr, "\r\n"); /* 状态行之后的第一个头行起点 */

        while (NULL != p && p < body) {
            const char *le = strstr(p, "\r\n");
            const char *v;

            if (NULL == le || le > body) {
                break;
            }
            v = __hdr_value(p, le, "Content-Length");
            if (NULL != v && NULL != content_length) {
                char tmp[24];
                size_t vn = (size_t)(le - v);

                while (vn > 0 && ' ' == *v) {
                    v++;
                    vn--;
                }
                if (vn < sizeof(tmp)) {
                    memcpy(tmp, v, vn);
                    tmp[vn] = '\0';
                    *content_length = (uint64_t)strtoull(tmp, NULL, 10);
                }
            } else {
                v = __hdr_value(p, le, "Transfer-Encoding");
                if (NULL != v) {
                    char lower[24];
                    size_t i = 0;

                    for (i = 0; i < sizeof(lower) - 1 && '\0' != v[i] && '\r' != v[i]; i++) {
                        lower[i] = (char)((v[i] >= 'A' && v[i] <= 'Z') ? (v[i] + 32) : v[i]);
                    }
                    lower[i] = '\0';
                    if (NULL != strstr(lower, "chunked")) {
                        c->chunked = true;
                    }
                }
            }
            p = le + 2;
        }
    }
    return 0;
}
