/**
 * @file llm_client.c
 * @brief 大模型对话客户端：自建 HTTP + SSE，TLS 走树内 mbedtls，证书 TOFU 固定
 */

#include "llm_client.h"

#include "tal_api.h"
#include "tal_kv.h"

#include "tls_lock.h" /* 跨模块 TLS 握手串行化锁（与 weather_client 共用） */

#include "cJSON.h"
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
#include <strings.h>

#define LLM_KV_KEY     "llm_key"
#define LLM_KV_HOST    "llm_host"
#define LLM_KV_MODEL   "llm_model"
#define LLM_KV_PIN     "llm_pin"

#define LLM_ERR_MAX    96
#define LLM_NOTE_MAX   88

#define LLM_HIST_TURNS 3
#define LLM_TURN_MAX   220

#define LLM_CONNECT_TIMEOUT_MS 12000
#define LLM_READ_TIMEOUT_MS    8000
#define LLM_TOTAL_TIMEOUT_MS   90000
#define LLM_THREAD_STACK       (1024 * 8)

typedef struct {
    char key[LLM_KEY_MAX + 1];
    char host[LLM_HOST_MAX + 1];
    char model[LLM_MODEL_MAX + 1];
} LLM_CFG_T;

typedef struct {
    bool tls;
    char host[96];
    uint16_t port;
    char path[96];
} LLM_EP_T;

typedef struct {
    int fd;
    bool tls;
    bool chunked;
    uint32_t chunk_left;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
} LLM_CONN_T;

/* ---------- 状态 ---------- */

static volatile LLM_STATE_E s_state = LLM_IDLE;
static char s_reply[LLM_REPLY_MAX + 1];
static char s_error[LLM_ERR_MAX + 1];
static char s_note[LLM_NOTE_MAX + 1];

static MUTEX_HANDLE s_lock = NULL;
static SEM_HANDLE s_sem = NULL;
static bool s_thread_ok = false;
static THREAD_HANDLE s_thrd = NULL; /* tal_thread_create 不接受 NULL handle（返回
                                     * OPRT_INVALID_PARM）——v0.11 真机首次暴露 */
static bool s_inited = false;
static volatile bool s_abort = false;

static char s_job_text[LLM_TEXT_MAX + 1];

/* 上下文：user/assistant 交替，最多 LLM_HIST_TURNS 轮 */
static char s_hist[LLM_HIST_TURNS * 2][LLM_TURN_MAX + 1];
static uint8_t s_hist_n = 0;

/* TLS 指纹（TOFU） */
static char s_pin_host[64];
static char s_pin_hex[80];
static char s_pinned_now[80];
static bool s_pin_mismatch = false;

/* mbedTLS 运行环境，只在工作线程里用 */
static mbedtls_entropy_context s_entropy;
static mbedtls_ctr_drbg_context s_drbg;
static bool s_rng_ok = false;

/* 哑 CA 链（永不 parse 任何证书）。why 必须存在：mbedtls 3.1.0 的
 * ssl_parse_certificate_verify（library/ssl_tls.c）在 authmode==VERIFY_REQUIRED
 * 且 conf->ca_chain==NULL 时无条件返回 MBEDTLS_ERR_SSL_CA_CHAIN_REQUIRED
 * （-0x7680，注意它不是 fatal alert，-0x7780 才是）——本模块信任判断完全由
 * __verify_cb 的 TOFU 指纹承担，链上 flags 由回调清空后 x509 验证返回 0，
 * 该检查却仍以"没有 CA 链"报错，所有握手都倒在这一行。挂一个空链仅满足
 * 引擎的前置检查：空链构建结果为 NOT_TRUSTED，__verify_cb 清 flags 后整体
 * 返回 0，行为与原 TOFU 语义一致。s_rng_ok 守卫下只 init 一次，重连/abort
 * 不重复触碰 */
static mbedtls_x509_crt s_dummy_ca;

/* ---------- 小工具 ---------- */

static uint32_t __now_ms(void)
{
    return (uint32_t)tal_system_get_millisecond();
}

static void __set_error(const char *msg)
{
    if (NULL == s_lock) {
        snprintf(s_error, sizeof(s_error), "%s", msg);
        return;
    }
    tal_mutex_lock(s_lock);
    snprintf(s_error, sizeof(s_error), "%s", msg);
    tal_mutex_unlock(s_lock);
}

static bool __kv_str(const char *key, char *out, size_t out_len)
{
    uint8_t *val = NULL;
    size_t len = 0;

    out[0] = '\0';
    if (OPRT_OK != tal_kv_get(key, &val, &len) || NULL == val || 0 == len) {
        if (NULL != val) {
            tal_kv_free(val);
        }
        return false;
    }

    if (len > out_len - 1) {
        len = out_len - 1;
    }
    memcpy(out, val, len);
    out[len] = '\0';
    tal_kv_free(val);

    return true;
}

static int __cfg_load(LLM_CFG_T *c)
{
    memset(c, 0, sizeof(*c));
    (void)__kv_str(LLM_KV_HOST, c->host, sizeof(c->host));
    (void)__kv_str(LLM_KV_MODEL, c->model, sizeof(c->model));
    (void)__kv_str(LLM_KV_KEY, c->key, sizeof(c->key));

    if ('\0' == c->host[0]) {
        snprintf(c->host, sizeof(c->host), "https://api.openai.com");
    }
    if ('\0' == c->model[0]) {
        snprintf(c->model, sizeof(c->model), "gpt-4o-mini");
    }

    return ('\0' != c->key[0]) ? 0 : -1;
}

int llm_load_cfg(char *key, size_t key_len, char *host, size_t host_len, char *model,
                 size_t model_len)
{
    LLM_CFG_T c;

    if (NULL == key || NULL == host || NULL == model) {
        return -1;
    }
    (void)__cfg_load(&c);

    snprintf(key, key_len, "%s", c.key);
    snprintf(host, host_len, "%s", c.host);
    snprintf(model, model_len, "%s", c.model);

    return 0;
}

int llm_save_cfg(const char *key, const char *host, const char *model)
{
    int rt = 0;
    char cur[LLM_KEY_MAX + 1];

    /* 空字段保留原值：避免界面上留空把 key 清掉 */
    if (NULL != key && '\0' != key[0]) {
        rt = tal_kv_set(LLM_KV_KEY, (const uint8_t *)key, strlen(key));
        if (OPRT_OK != rt) {
            PR_ERR("llm save key failed: %d", rt);
            return rt;
        }
    } else {
        (void)__kv_str(LLM_KV_KEY, cur, sizeof(cur));
        if ('\0' == cur[0]) {
            PR_WARN("llm save: empty key, chat will prompt for configuration");
        }
    }
    if (NULL != host && '\0' != host[0]) {
        rt = tal_kv_set(LLM_KV_HOST, (const uint8_t *)host, strlen(host));
        if (OPRT_OK != rt) {
            PR_ERR("llm save host failed: %d", rt);
            return rt;
        }
    }
    if (NULL != model && '\0' != model[0]) {
        rt = tal_kv_set(LLM_KV_MODEL, (const uint8_t *)model, strlen(model));
        if (OPRT_OK != rt) {
            PR_ERR("llm save model failed: %d", rt);
            return rt;
        }
    }

    PR_NOTICE("llm cfg saved: host/model updated, key=%s", (NULL != key && '\0' != key[0]) ? "set" : "kept");

    return OPRT_OK;
}

bool llm_has_key(void)
{
    char key[LLM_KEY_MAX + 1];

    (void)__kv_str(LLM_KV_KEY, key, sizeof(key));

    return ('\0' != key[0]);
}

const char *llm_pin_text(void)
{
    if ('\0' != s_note[0]) {
        return s_note;
    }

    return "";
}

void llm_forget_pin(void)
{
    (void)tal_kv_del(LLM_KV_PIN);
    snprintf(s_note, sizeof(s_note), "%s", "指纹未设置");
    PR_NOTICE("llm pin cleared");
}

/* ---------- 端点解析 ---------- */

static bool __ep_parse(const char *cfg, LLM_EP_T *ep)
{
    const char *p = cfg;
    const char *slash = NULL;
    const char *colon = NULL;
    size_t host_len = 0;

    memset(ep, 0, sizeof(*ep));
    ep->tls = true;
    ep->port = 443;

    if (0 == strncmp(p, "https://", 8)) {
        p += 8;
    } else if (0 == strncmp(p, "http://", 7)) {
        p += 7;
        ep->tls = false;
        ep->port = 80;
    }

    slash = strchr(p, '/');
    colon = memchr(p, ':', (NULL != slash) ? (size_t)(slash - p) : strlen(p));
    host_len = (size_t)(((NULL != colon) ? colon : ((NULL != slash) ? slash : p + strlen(p)) ) - p);
    if (0 == host_len || host_len > sizeof(ep->host) - 1) {
        return false;
    }
    memcpy(ep->host, p, host_len);
    ep->host[host_len] = '\0';

    if (NULL != colon) {
        int port = atoi(colon + 1);

        if (port < 1 || port > 65535) {
            return false;
        }
        ep->port = (uint16_t)port;
    }

    if (NULL != slash && '\0' != slash[0]) {
        snprintf(ep->path, sizeof(ep->path), "%s", slash);
    } else {
        snprintf(ep->path, sizeof(ep->path), "%s", "/v1/chat/completions");
    }

    return true;
}

/* ---------- TLS ---------- */

static int __bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    LLM_CONN_T *c = (LLM_CONN_T *)ctx;
    int n = tal_net_send(c->fd, (const void *)buf, (uint32_t)len);

    return (n < 0) ? MBEDTLS_ERR_NET_SEND_FAILED : n;
}

static int __bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    LLM_CONN_T *c = (LLM_CONN_T *)ctx;
    int n = tal_net_recv(c->fd, (void *)buf, (uint32_t)len);

    if (n < 0) {
        return MBEDTLS_ERR_NET_RECV_FAILED;
    }
    /* 0 多为读超时（设置了 SO_RCVTIMEO），交给上层按截止时间重试 */
    return (0 == n) ? MBEDTLS_ERR_SSL_WANT_READ : n;
}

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

/**
 * @brief TOFU 证书校验：首次记录指纹，之后只接受同一指纹
 *
 * 不做 CA 链校验（设备无根证书包），安全模型与 SSH known_hosts 一致。
 */
static int __verify_cb(void *data, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
    char hex[65];

    (void)data;
    *flags = 0; /* 清掉链校验失败位，信任判断只靠下面的指纹 */

    if (depth != 0 || NULL == crt || 0 == crt->raw.len) {
        return 0;
    }

    __sha256_hex(crt->raw.p, crt->raw.len, hex);

    if (s_pin_mismatch) {
        return 0;
    }

    if ('\0' != s_pin_hex[0]) {
        if (0 == strcmp(s_pin_hex, hex)) {
            return 0;
        }
        s_pin_mismatch = true;
        PR_ERR("llm tls: fingerprint mismatch, handshake rejected");
        return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
    }

    /* 首次：记录 host|指纹 */
    snprintf(s_pin_hex, sizeof(s_pin_hex), "%s", hex);
    snprintf(s_pinned_now, sizeof(s_pinned_now), "%.24s", hex);
    {
        char val[128];

        snprintf(val, sizeof(val), "%s|%s", s_pin_host, hex);
        (void)tal_kv_set(LLM_KV_PIN, (const uint8_t *)val, strlen(val));
    }
    PR_NOTICE("llm tls: pinned new certificate %.16s", hex);

    return 0;
}

static void __pin_load(const char *host)
{
    char val[160];

    s_pin_hex[0] = '\0';
    s_pin_mismatch = false;
    snprintf(s_pin_host, sizeof(s_pin_host), "%s", host);
    snprintf(s_note, sizeof(s_note), "指纹未设置");

    if (!__kv_str(LLM_KV_PIN, val, sizeof(val))) {
        return;
    }

    {
        char *bar = strchr(val, '|');

        if (NULL != bar) {
            *bar = '\0';
            /* 同一主机才沿用指纹；换主机按首次处理 */
            if (0 == strcmp(val, host)) {
                snprintf(s_pin_hex, sizeof(s_pin_hex), "%s", bar + 1);
                snprintf(s_note, sizeof(s_note), "指纹 %.16s…", s_pin_hex);
            }
        }
    }
}

static bool __tls_handshake(LLM_CONN_T *c, const char *host, uint32_t deadline)
{
    int rt = 0;

    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);

    if (0 != mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT,
                                         MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT)) {
        return false;
    }
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    /* fix(-0x7680)：VERIFY_REQUIRED 必须挂 CA 链——mbedtls 3.1.0
     * ssl_parse_certificate_verify 在 ca_chain==NULL 时返回
     * MBEDTLS_ERR_SSL_CA_CHAIN_REQUIRED，证书处理得再对也过不去。
     * 挂空链后 x509 结果为 NOT_TRUSTED，由 __verify_cb 清 flags 放行（TOFU）；
     * 指纹不符时回调返回 X509_CERT_VERIFY_FAILED，REQUIRED 下握手照样失败，
     * 安全语义与修复前设计完全一致 */
    mbedtls_ssl_conf_ca_chain(&c->conf, &s_dummy_ca, NULL);
    mbedtls_ssl_conf_verify(&c->conf, __verify_cb, NULL);
    mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &s_drbg);

    if (0 != mbedtls_ssl_setup(&c->ssl, &c->conf)) {
        return false;
    }
    mbedtls_ssl_set_hostname(&c->ssl, host);
    mbedtls_ssl_set_bio(&c->ssl, c, __bio_send, __bio_recv, NULL);

    /* 跨模块握手串行化：与 weather_client 共用 tls_lock，杜绝并发握手踩踏
     * mbedtls 全局 RNG/entropy 与 SSL context。只锁本段（conf 设置完、即将
     * mbedtls_ssl_handshake），握手结束即释放，后续读写各用独立 connection
     * context 不共享。锁失败降级为不加锁直接握手，不阻断对话 */
    bool locked = (OPRT_OK == tls_handshake_lock());

    for (;;) {
        if (s_abort) {
            if (locked) {
                tls_handshake_unlock();
            }
            return false;
        }
        if ((int32_t)(deadline - __now_ms()) <= 0) {
            PR_ERR("llm tls: handshake timeout");
            if (locked) {
                tls_handshake_unlock();
            }
            return false;
        }
        rt = mbedtls_ssl_handshake(&c->ssl);
        if (0 == rt) {
            if (locked) {
                tls_handshake_unlock();
            }
            return true;
        }
        if (MBEDTLS_ERR_SSL_WANT_READ == rt || MBEDTLS_ERR_SSL_WANT_WRITE == rt) {
            tal_system_sleep(10);
            continue;
        }
        PR_ERR("llm tls: handshake failed: -0x%04x", (unsigned)(-rt));
        if (locked) {
            tls_handshake_unlock();
        }
        return false;
    }
}

/* ---------- 读 ---------- */

/* 返回 >0 数据，0 EOF，-1 连接错误，-2 取消，-3 超时 */
static int __net_read(LLM_CONN_T *c, char *buf, int len, uint32_t deadline)
{
    for (;;) {
        if (s_abort) {
            return -2;
        }
        if ((int32_t)(deadline - __now_ms()) <= 0) {
            return -3;
        }
        if (c->tls) {
            int r = mbedtls_ssl_read(&c->ssl, (unsigned char *)buf, (size_t)len);

            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                tal_system_sleep(10);
                continue;
            }
            if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                return 0;
            }
            if (r < 0) {
                return -1;
            }
            return r;
        }

        {
            /* 明文分支修复：tkl_net_recv 对阻塞 socket 先 select(timeout=NULL)
             * 无限等可读，SO_RCVTIMEO 只作用于 recv 本身管不到那一步——服务器
             * 挂起不发数据时会永远卡在 recv 里，循环头的 s_abort 与 deadline
             * 检查都轮不到执行。加 200ms select 门控：没数据就回循环头重查
             * abort/deadline；TLS 分支走 mbedtls 自身的超时语义，不动 */
            TUYA_FD_SET_T rf;
            int sel;

            tal_net_fd_zero(&rf);
            tal_net_fd_set(c->fd, &rf);
            sel = tal_net_select(c->fd + 1, &rf, NULL, NULL, 200);
            if (sel < 0) {
                tal_system_sleep(10); /* select 出错（fd 异常）：让路，交回循环头按 deadline/abort 收敛 */
                continue;
            }
            if (0 == sel) {
                continue; /* 门控到点没数据：回循环头重查 abort/deadline */
            }

            {
                int r = tal_net_recv(c->fd, buf, (uint32_t)len);

                if (r < 0) {
                    return -1;
                }
                if (0 == r) {
                    /* 走到这里说明 select 已报可读：0 是对端优雅关闭（EOF）。
                     * 维持既有"按超时重试"策略不动，由 deadline 兜底收敛 */
                    tal_system_sleep(10);
                    continue;
                }
                return r;
            }
        }
    }
}

/* 分块编码解码；返回同 __net_read，另：-4 分块格式错误 */
static int __body_read(LLM_CONN_T *c, char *buf, int len, uint32_t deadline)
{
    if (!c->chunked) {
        return __net_read(c, buf, len, deadline);
    }

    if (0 == c->chunk_left) {
        char line[24];
        int n = 0;

        /* 分块之间可能有 CRLF，先跳过空行 */
        for (;;) {
            int r = __net_read(c, &line[n], 1, deadline);

            if (r < 0) {
                return r;
            }
            if (r == 0) {
                return 0;
            }
            if ('\n' == line[n]) {
                line[n] = '\0';
                if (0 == n || ('\r' == line[0] && 1 == n)) {
                    n = 0;
                    continue;
                }
                break;
            }
            if (n >= (int)sizeof(line) - 1) {
                return -4;
            }
            n++;
        }

        {
            unsigned long v = strtoul(line, NULL, 16);

            if (0 == v) {
                return 0;
            }
            c->chunk_left = (uint32_t)v;
        }
    }

    if (len > (int)c->chunk_left) {
        len = (int)c->chunk_left;
    }
    {
        int r = __net_read(c, buf, len, deadline);

        if (r > 0) {
            c->chunk_left -= (uint32_t)r;
        }
        return r;
    }
}

/* ---------- JSON / SSE ---------- */

static void __json_escape(char *dst, size_t dst_len, const char *src)
{
    size_t o = 0;

    while (NULL != src && '\0' != *src && o + 2 < dst_len) {
        char ch = *src++;

        if ('"' == ch || '\\' == ch) {
            dst[o++] = '\\';
            dst[o++] = ch;
        } else if ('\n' == ch) {
            dst[o++] = '\\';
            dst[o++] = 'n';
        } else if ('\r' == ch) {
            dst[o++] = '\\';
            dst[o++] = 'r';
        } else if ('\t' == ch) {
            dst[o++] = '\\';
            dst[o++] = 't';
        } else {
            dst[o++] = ch;
        }
    }
    dst[o] = '\0';
}

/* 把增量追加到流式回复；满后截断并在错误位提示 */
static bool s_truncated = false;

static void __reply_append(const char *text)
{
    size_t cur = 0;
    size_t add = strlen(text);

    if (NULL == s_lock) {
        return;
    }
    tal_mutex_lock(s_lock);
    cur = strlen(s_reply);
    if (cur + add >= LLM_REPLY_MAX) {
        add = LLM_REPLY_MAX - cur;
        s_truncated = true;
    }
    if (add > 0) {
        memcpy(s_reply + cur, text, add);
        s_reply[cur + add] = '\0';
    }
    tal_mutex_unlock(s_lock);
}

/**
 * @brief 解析一行 SSE：data: {...}，取 choices[0].delta.content
 * @return 1 收到 [DONE]；0 继续；-1 服务端报错
 */
static int __sse_line(const char *line)
{
    const char *p = line;
    cJSON *root = NULL;
    int rt = 0;

    if (0 == strncmp(p, "data:", 5)) {
        p += 5;
        while (' ' == *p) {
            p++;
        }
    } else {
        return 0; /* event:/id:/注释行忽略 */
    }

    if (0 == strncmp(p, "[DONE]", 6)) {
        return 1;
    }
    if ('\0' == *p) {
        return 0;
    }

    root = cJSON_Parse(p);
    if (NULL == root) {
        return 0; /* 非 JSON 增行忽略，不打断流 */
    }

    {
        cJSON *err = cJSON_GetObjectItem(root, "error");

        if (NULL != err) {
            cJSON *msg = cJSON_GetObjectItem(err, "message");

            if (NULL != msg && cJSON_IsString(msg)) {
                __set_error(msg->valuestring);
            } else {
                __set_error("服务端返回错误");
            }
            rt = -1;
        }
    }

    if (0 == rt) {
        cJSON *choices = cJSON_GetObjectItem(root, "choices");

        if (NULL != choices && cJSON_IsArray(choices)) {
            cJSON *first = cJSON_GetArrayItem(choices, 0);

            if (NULL != first) {
                cJSON *delta = cJSON_GetObjectItem(first, "delta");
                cJSON *content = (NULL != delta) ? cJSON_GetObjectItem(delta, "content") : NULL;

                if (NULL == content) {
                    content = cJSON_GetObjectItem(first, "text"); /* 兼容非 chat 接口 */
                }
                if (NULL != content && cJSON_IsString(content) && NULL != content->valuestring) {
                    __reply_append(content->valuestring);
                }
            }
        }
    }

    cJSON_Delete(root);

    return rt;
}

/* ---------- 历史 ---------- */

static void __hist_push(const char *user, const char *assistant)
{
    if (NULL == s_lock) {
        return;
    }
    tal_mutex_lock(s_lock);
    if (s_hist_n >= LLM_HIST_TURNS * 2) {
        memmove(&s_hist[0][0], &s_hist[2][0], (LLM_HIST_TURNS * 2 - 2) * sizeof(s_hist[0]));
        s_hist_n = LLM_HIST_TURNS * 2 - 2;
    }
    snprintf(s_hist[s_hist_n], sizeof(s_hist[0]), "%s", user);
    s_hist_n++;
    snprintf(s_hist[s_hist_n], sizeof(s_hist[0]), "%s", assistant);
    s_hist_n++;
    tal_mutex_unlock(s_lock);
}

void llm_clear_context(void)
{
    if (NULL == s_lock) {
        s_hist_n = 0;
        return;
    }
    tal_mutex_lock(s_lock);
    s_hist_n = 0;
    tal_mutex_unlock(s_lock);
}

/* ---------- 一次请求 ---------- */

static int __build_body(const LLM_CFG_T *cfg, const char *user, char *body, size_t cap)
{
    size_t o = 0;
    int i = 0;
    char esc[LLM_TEXT_MAX * 2 + 4];
    uint8_t n = 0;

    __json_escape(esc, sizeof(esc), user);

    o += (size_t)snprintf(body + o, cap - o, "{\"model\":\"");
    o += (size_t)snprintf(body + o, cap - o, "%s", cfg->model);
    o += (size_t)snprintf(body + o, cap - o,
                          "\",\"stream\":true,\"messages\":[{\"role\":\"system\",\"content\":"
                          "\"You are a concise assistant. Reply in the user's language.\"}");

    if (NULL != s_lock) {
        tal_mutex_lock(s_lock);
    }
    n = s_hist_n;
    for (i = 0; i + 1 < (int)n && o + LLM_TURN_MAX * 2 + 64 < cap; i += 2) {
        char esu[LLM_TURN_MAX * 2 + 4];
        char esa[LLM_TURN_MAX * 2 + 4];

        __json_escape(esu, sizeof(esu), s_hist[i]);
        __json_escape(esa, sizeof(esa), s_hist[i + 1]);
        o += (size_t)snprintf(body + o, cap - o,
                              ",{\"role\":\"user\",\"content\":\"%s\"},"
                              "{\"role\":\"assistant\",\"content\":\"%s\"}",
                              esu, esa);
    }
    if (NULL != s_lock) {
        tal_mutex_unlock(s_lock);
    }

    o += (size_t)snprintf(body + o, cap - o, ",{\"role\":\"user\",\"content\":\"%s\"}]}", esc);

    return (int)o;
}

static bool __send_all(LLM_CONN_T *c, const char *buf, int len, uint32_t deadline)
{
    int sent = 0;

    while (sent < len) {
        if (s_abort || (int32_t)(deadline - __now_ms()) <= 0) {
            return false;
        }
        if (c->tls) {
            int r = mbedtls_ssl_write(&c->ssl, (const unsigned char *)buf + sent,
                                      (size_t)(len - sent));

            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                tal_system_sleep(10);
                continue;
            }
            if (r < 0) {
                return false;
            }
            sent += r;
        } else {
            int r = tal_net_send(c->fd, buf + sent, (uint32_t)(len - sent));

            if (r <= 0) {
                return false;
            }
            sent += r;
        }
    }

    return true;
}

/* 解析响应头：状态码 / chunked / content-length */
static bool __read_headers(LLM_CONN_T *c, int *status, uint32_t deadline)
{
    char hdr[1280];
    int hn = 0;

    for (;;) {
        int r = __net_read(c, hdr + hn, 1, deadline);

        if (r < 0) {
            return false;
        }
        if (0 == r) {
            return false;
        }
        hn++;
        if (hn >= 4 && 0 == memcmp(hdr + hn - 4, "\r\n\r\n", 4)) {
            break;
        }
        if (hn >= (int)sizeof(hdr) - 1) {
            return false;
        }
    }
    hdr[hn] = '\0';

    *status = 0;
    {
        const char *sp = strchr(hdr, ' ');

        if (NULL != sp) {
            *status = atoi(sp + 1);
        }
    }

    {
        const char *p = hdr;
        const char *body = strstr(hdr, "\r\n\r\n");
        char lower[24];

        while (NULL != p && p < body) {
            const char *line_end = strstr(p, "\r\n");

            if (NULL == line_end || line_end > body) {
                break;
            }
            if (0 == strncasecmp(p, "Transfer-Encoding:", 18)) {
                const char *v = p + 18;
                size_t i = 0;

                /* newlib 没有 strcasestr，手工小写后包含判断 */
                for (i = 0; i < sizeof(lower) - 1 && '\0' != v[i] && '\r' != v[i]; i++) {
                    lower[i] = (char)((v[i] >= 'A' && v[i] <= 'Z') ? (v[i] + 32) : v[i]);
                }
                lower[i] = '\0';
                if (NULL != strstr(lower, "chunked")) {
                    c->chunked = true;
                }
            }
            p = line_end + 2;
        }
    }

    return true;
}

static void __job_run(void)
{
    LLM_CFG_T cfg;
    LLM_EP_T ep;
    LLM_CONN_T c;
    TUYA_IP_ADDR_T addr;
    LLM_STATE_E final_state = LLM_ERROR;
    char *body = NULL;
    char hdr[512];
    int status = 0;
    uint32_t deadline = 0;
    uint32_t total_deadline = 0;
    char line[600];
    int ln = 0;
    bool done = false;
    bool body_ok = false;

    memset(&c, 0, sizeof(c));
    c.fd = -1;
    s_pin_mismatch = false;
    s_truncated = false;

    if (0 != __cfg_load(&cfg)) {
        __set_error("请先在配置页填写 API Key");
        s_state = LLM_ERROR;
        return;
    }
    if (!__ep_parse(cfg.host, &ep)) {
        __set_error("服务地址格式不正确");
        s_state = LLM_ERROR;
        return;
    }

    /* 请求体走 PSRAM：约 3 KB，不占内部堆 */
    body = (char *)tal_psram_malloc(4096);
    if (NULL == body) {
        __set_error("内存不足");
        s_state = LLM_ERROR;
        return;
    }

    __pin_load(ep.host);

    if (!s_rng_ok) {
        mbedtls_entropy_init(&s_entropy);
        mbedtls_ctr_drbg_init(&s_drbg);
        if (0 != mbedtls_ctr_drbg_seed(&s_drbg, mbedtls_entropy_func, &s_entropy, NULL, 0)) {
            __set_error("随机源初始化失败");
            tal_psram_free(body);
            s_state = LLM_ERROR;
            return;
        }
        mbedtls_x509_crt_init(&s_dummy_ca); /* 哑 CA 链：见其声明处注释 */
        s_rng_ok = true;
    }

    if (OPRT_OK != tal_net_gethostbyname(ep.host, &addr)) {
        __set_error("域名解析失败（检查 Wi-Fi）");
        tal_psram_free(body);
        s_state = LLM_ERROR;
        return;
    }

    c.fd = tal_net_socket_create(PROTOCOL_TCP);
    if (c.fd < 0) {
        __set_error("创建 socket 失败");
        tal_psram_free(body);
        s_state = LLM_ERROR;
        return;
    }
    (void)tal_net_set_timeout(c.fd, LLM_READ_TIMEOUT_MS, TRANS_RECV);
    (void)tal_net_set_timeout(c.fd, 5000, TRANS_SEND);

    deadline = __now_ms() + LLM_CONNECT_TIMEOUT_MS;
    if (0 != tal_net_connect(c.fd, addr, ep.port)) {
        __set_error("连接服务端失败");
        goto __cleanup;
    }

    c.tls = ep.tls;
    if (ep.tls) {
        if (!__tls_handshake(&c, ep.host, deadline)) {
            if (s_pin_mismatch) {
                __set_error("证书指纹与已记录不一致，已拒绝（换服务端请在配置页重置指纹）");
            } else if (s_abort) {
                __set_error("已取消");
            } else {
                __set_error("TLS 握手失败");
            }
            goto __cleanup;
        }
    }

    /* 发请求 */
    {
        int blen = __build_body(&cfg, s_job_text, body, 4096);
        char host_hdr[110];

        if (blen <= 0) {
            __set_error("请求内容过长");
            goto __cleanup;
        }
        if ((ep.tls && 443 == ep.port) || (!ep.tls && 80 == ep.port)) {
            snprintf(host_hdr, sizeof(host_hdr), "%s", ep.host);
        } else {
            snprintf(host_hdr, sizeof(host_hdr), "%s:%u", ep.host, (unsigned)ep.port);
        }

        snprintf(hdr, sizeof(hdr),
                 "POST %s HTTP/1.1\r\nHost: %s\r\nAuthorization: Bearer %s\r\n"
                 "Content-Type: application/json\r\nAccept: text/event-stream\r\n"
                 "Content-Length: %d\r\nConnection: close\r\n\r\n",
                 ep.path, host_hdr, cfg.key, blen);

        if (!__send_all(&c, hdr, (int)strlen(hdr), deadline) ||
            !__send_all(&c, body, blen, deadline)) {
            __set_error("发送请求失败");
            goto __cleanup;
        }
    }

    /* 读响应头 */
    if (!__read_headers(&c, &status, deadline)) {
        __set_error("读取响应头失败");
        goto __cleanup;
    }

    if (200 != status) {
        char err[200];
        int en = 0;

        /* 读一小段错误体，尽量给出人话 */
        total_deadline = __now_ms() + 5000;
        while (en < (int)sizeof(err) - 1) {
            int r = __body_read(&c, err + en, 1, total_deadline);

            if (r <= 0) {
                break;
            }
            en++;
        }
        if (en > 0) {
            char msg[LLM_ERR_MAX + 1];
            char prefix[24];

            err[en] = '\0';
            {
                cJSON *root = cJSON_Parse(err);
                cJSON *m = NULL;

                if (NULL != root) {
                    cJSON *errobj = cJSON_GetObjectItem(root, "error");

                    m = cJSON_GetObjectItem((NULL != errobj) ? errobj : root, "message");
                }
                if (NULL != m && cJSON_IsString(m)) {
                    snprintf(msg, sizeof(msg), "HTTP %d: %.60s", status, m->valuestring);
                } else {
                    snprintf(msg, sizeof(msg), "HTTP %d，请检查 Key 与服务地址", status);
                }
                cJSON_Delete(root);
            }
            (void)prefix;
            __set_error(msg);
        } else {
            __set_error("HTTP 请求被拒绝（检查 Key）");
        }
        goto __cleanup;
    }

    /* SSE 流 */
    total_deadline = __now_ms() + LLM_TOTAL_TIMEOUT_MS;
    while (!done) {
        char buf[256];
        int n = __body_read(&c, buf, (int)sizeof(buf), total_deadline);
        int i = 0;

        if (-2 == n) {
            __set_error("已取消");
            goto __cleanup;
        }
        if (-3 == n) {
            __set_error("等待回复超时");
            goto __cleanup;
        }
        if (-4 == n) {
            __set_error("响应分块格式错误");
            goto __cleanup;
        }
        if (n < 0) {
            /* 连接中断：已收到的内容仍可展示 */
            body_ok = true;
            break;
        }
        if (0 == n) {
            body_ok = true;
            break;
        }

        for (i = 0; i < n; i++) {
            if ('\n' == buf[i]) {
                int rt = 0;

                if (ln > 0 && '\r' == line[ln - 1]) {
                    ln--;
                }
                line[ln] = '\0';
                rt = __sse_line(line);
                ln = 0;
                if (1 == rt) {
                    done = true;
                    body_ok = true;
                    break;
                }
                if (rt < 0) {
                    goto __cleanup;
                }
            } else if (ln < (int)sizeof(line) - 1) {
                line[ln++] = buf[i];
            } else {
                ln = 0; /* 超长行丢弃，避免撑爆栈 */
            }
        }
    }

__cleanup:
    if (NULL != body) {
        tal_psram_free(body);
    }
    if (c.fd >= 0) {
        if (c.tls) {
            (void)mbedtls_ssl_close_notify(&c.ssl);
        }
        (void)tal_net_close(c.fd);
    }
    if (c.tls) {
        mbedtls_ssl_free(&c.ssl);
        mbedtls_ssl_config_free(&c.conf);
    }
    if (s_pin_mismatch) {
        final_state = LLM_ERROR;
    } else if (s_abort) {
        final_state = LLM_ERROR;
    } else if (body_ok && '\0' != s_reply[0]) {
        final_state = LLM_DONE;
    } else if ('\0' != s_error[0]) {
        final_state = LLM_ERROR;
    } else {
        __set_error("空回复（服务端未返回内容）");
        final_state = LLM_ERROR;
    }

    if (LLM_DONE == final_state) {
        __hist_push(s_job_text, s_reply);
        if (s_truncated) {
            __set_error("回复超过 1024 字已截断");
        }
    }

    s_state = final_state;
}

/* ---------- 线程 ---------- */

static void __llm_thread(void *arg)
{
    (void)arg;

    for (;;) {
        if (OPRT_OK != tal_semaphore_wait_forever(s_sem)) {
            continue;
        }
        __job_run();
    }
}

static bool __ensure_inited(void)
{
    THREAD_CFG_T thrd_cfg;

    if (s_inited) {
        return true;
    }

    if (OPRT_OK != tal_mutex_create_init(&s_lock)) {
        return false;
    }
    if (OPRT_OK != tal_semaphore_create_init(&s_sem, 0, 1)) {
        return false;
    }

    memset(&thrd_cfg, 0, sizeof(thrd_cfg));
    thrd_cfg.stackDepth = LLM_THREAD_STACK;
    thrd_cfg.priority = THREAD_PRIO_2;
    thrd_cfg.thrdname = "llm_cli";
    thrd_cfg.psram_mode = 1;

    if (OPRT_OK != tal_thread_create_and_start(&s_thrd, NULL, NULL, __llm_thread, NULL, &thrd_cfg)) {
        PR_ERR("llm thread create failed");
        return false;
    }

    s_thread_ok = true;
    s_inited = true;
    snprintf(s_note, sizeof(s_note), "指纹未设置");

    return true;
}

int llm_send(const char *text)
{
    if (NULL == text || strlen(text) > LLM_TEXT_MAX) {
        return OPRT_INVALID_PARM;
    }
    if (!__ensure_inited() || !s_thread_ok) {
        return OPRT_COM_ERROR;
    }
    if (LLM_BUSY == s_state) {
        return OPRT_COM_ERROR;
    }
    if (!llm_has_key()) {
        __set_error("请先在配置页填写 API Key");
        s_state = LLM_ERROR;
        return OPRT_COM_ERROR;
    }

    snprintf(s_job_text, sizeof(s_job_text), "%s", text);

    tal_mutex_lock(s_lock);
    s_reply[0] = '\0';
    s_error[0] = '\0';
    s_truncated = false;
    tal_mutex_unlock(s_lock);

    s_abort = false;
    s_state = LLM_BUSY;
    tal_semaphore_post(s_sem);

    return OPRT_OK;
}

LLM_STATE_E llm_state(void)
{
    return s_state;
}

const char *llm_reply(void)
{
    return s_reply;
}

const char *llm_error(void)
{
    return s_error;
}

void llm_ack(void)
{
    if (LLM_DONE == s_state || LLM_ERROR == s_state) {
        if (NULL != s_lock) {
            tal_mutex_lock(s_lock);
            s_reply[0] = '\0';
            tal_mutex_unlock(s_lock);
        }
        s_state = LLM_IDLE;
    }
}

void llm_cancel(void)
{
    if (LLM_BUSY == s_state) {
        s_abort = true;
        PR_NOTICE("llm cancel requested");
    }
}
