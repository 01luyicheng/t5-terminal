/**
 * @file llm_client.c
 * @brief 大模型对话客户端：自建 HTTP + SSE，TLS 走树内 mbedtls，证书 TOFU 固定
 */

#include "llm_client.h"

#include "tal_api.h"
#include "tal_kv.h"

#include "cfg_store.h" /* 阶段2-B：LLM API key 属凭据，读写收口到此 */
#include "tls_lock.h" /* 跨模块 TLS 握手串行化锁（与 weather_client 共用） */
#include "t5_http.h" /* 公共 HTTP/TLS 传输层（阶段2-A：收敛连接/TLS/收发/头解析/TOFU） */
#include "gateway_client.h" /* 仅用于识别"服务地址指向网关"并翻译网关错误码 */
#include "gw_logic.h"       /* 网关错误码 → 人话（纯逻辑，主机可测） */

#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LLM_KV_KEY     "llm_key"
#define LLM_KV_HOST    "llm_host"
#define LLM_KV_MODEL   "llm_model"
#define LLM_KV_PIN     "llm_pin"

#define LLM_ERR_MAX    96
#define LLM_NOTE_MAX   88

/* 上下文/历史口径统一在 llm_client.h（LLM_HIST_MAX_MSGS / LLM_HIST_MAX_CHARS /
 * LLM_HIST_MSG_MAX / LLM_BODY_BUF_MAX），避免"缓冲按最乐观估计"的老问题 */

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

/* 连接对象：fd/tls/chunked 由本层 SSE 状态机维护，传输底层走 t5_http。
 * hc 是真正的 t5_http 连接（阶段2-A 收敛），不再自持 mbedtls 上下文。 */
typedef struct {
    t5_http_conn_t hc;    /* t5_http 连接：open 后 hc.fd/hc.tls 有效 */
    bool chunked;
    uint32_t chunk_left;
} LLM_CONN_T;

/* ---------- 状态 ---------- */

static volatile LLM_STATE_E s_state = LLM_IDLE;
static char s_reply[LLM_REPLY_MAX + 1];
static char s_error[LLM_ERR_MAX + 1];

static MUTEX_HANDLE s_lock = NULL;
static SEM_HANDLE s_sem = NULL;
static bool s_thread_ok = false;
static THREAD_HANDLE s_thrd = NULL; /* tal_thread_create 不接受 NULL handle（返回
                                     * OPRT_INVALID_PARM）——v0.11 真机首次暴露 */
static bool s_inited = false;
static volatile bool s_abort = false;

static char s_job_text[LLM_TEXT_MAX + 1];

/* 上下文历史：user/assistant 交替，最多 LLM_HIST_MAX_MSGS 条，总字符 ≤
 * LLM_HIST_MAX_CHARS（UTF-8 字节）。裁剪与 messages 拼接是 llm_ctx.c 里的
 * 纯函数（开发机可单测，test/）；本文件只持有它、加锁、做 I/O。
 * 规则摘要：从最旧丢；丢了之后首条若成 assistant 就再丢一条，保证首条是 user；
 * 当前本轮 user 不参与裁剪（llm_build_body 单独拼在末尾）。 */
static llm_ctx_t s_ctx;

/* TLS/TOFU 运行环境（熵源/哑 CA/指纹状态）已收敛到 t5_http（阶段2-A），本模块
 * 不再自持 mbedtls 上下文。指纹显示走 t5_http_tofu_pinned_text。 */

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

/* 工作线程栈水位（word），同 ui_app.c/soak_app.c 既有做法 */
extern unsigned int uxTaskGetStackHighWaterMark(void *xTask);

static int __cfg_load(LLM_CFG_T *c)
{
    int rt;
    size_t key_len = 0;

    memset(c, 0, sizeof(*c));
    (void)__kv_str(LLM_KV_HOST, c->host, sizeof(c->host));
    (void)__kv_str(LLM_KV_MODEL, c->model, sizeof(c->model));
    /* key 属凭据：走 cfg_store（server/模型名仍是普通设置，留在 __kv_str） */
    c->key[0] = '\0';
    rt = cfg_store_get_cred(LLM_KV_KEY, c->key, sizeof(c->key), &key_len);
    /* 诊断：只打返回码/长度/有无，绝不打 key/host/model 的值明文 */
    PR_DEBUG("llm cfg: key rt=%d key_len=%u host=%c model=%c", rt, (unsigned)key_len,
             ('\0' != c->host[0]) ? 'y' : 'n', ('\0' != c->model[0]) ? 'y' : 'n');

    if ('\0' == c->host[0]) {
        snprintf(c->host, sizeof(c->host), "https://api.openai.com");
    }
    if ('\0' == c->model[0]) {
        snprintf(c->model, sizeof(c->model), "gpt-4o-mini");
    }

    /* 返回码区分"确实没配置"（-1，KV 里无此 key）与"KV 读取失败"（-2）：
     * 读取失败按 KV 故障提示，不再误报"请先填写 API Key"误导用户 */
    return ('\0' != c->key[0]) ? 0 : ((CFG_STORE_ERR_NOT_FOUND == rt) ? -1 : -2);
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
        /* API key 属凭据（阶段2-B 收口到 cfg_store）。if_changed：配置弹窗
         * 不回填 key（留空=保持原值），若回填真值则未改不落盘。 */
        if (CFG_STORE_OK != cfg_store_set_cred_if_changed(LLM_KV_KEY, key, strlen(key))) {
            PR_ERR("llm save key failed");
            return OPRT_COM_ERROR;
        }
    } else {
        (void)cfg_store_get_cred(LLM_KV_KEY, cur, sizeof(cur), NULL);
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
    size_t n = 0;

    if (CFG_STORE_OK != cfg_store_get_cred(LLM_KV_KEY, key, sizeof(key), &n)) {
        return false;
    }

    return (0 != n);
}

const char *llm_pin_text(void)
{
    /* 阶段2-A：指纹显示收敛到 t5_http（返回最近一次新固定的指纹短文本）。
     * 用模块内静态缓冲承接（调用方只读、取到即用，勿长期持有）。 */
    static char buf[LLM_NOTE_MAX + 1];

    t5_http_tofu_pinned_text(LLM_KV_PIN, buf, sizeof(buf), NULL);
    return buf;
}

void llm_forget_pin(void)
{
    t5_http_tofu_forget(LLM_KV_PIN);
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

/* ---------- 传输（收敛到 t5_http，阶段2-A） ----------
 * 底层 TLS 握手、BIO 收发、明文 select 门控、TOFU 指纹固定、连接超时全部由
 * t5_http 承担；本层只保留 SSE 流式的 chunked 状态机与 HTTP 头解析的调用包装。 */

/* 读响应头：状态码 / chunked（底层字节流走 t5_http_recv）。成功 true，失败 false。
 * 头缓冲：openrouter（Cloudflare）HTTP/1.1 响应头实测约 1.3~1.5KB
 * （set-cookie / Access-Control-Expose-Headers / Permissions-Policy 都是大头），
 * 旧值 1280 装不下，曾以"读取响应头失败"误报，扩到 2048。 */
static bool __read_headers(LLM_CONN_T *c, int *status, uint32_t deadline)
{
    char hdr[2048];
    int hn = 0;
    t5_http_conn_t *hc = &c->hc;

    for (;;) {
        int r = t5_http_recv(hc, hdr + hn, 1, deadline);

        if (r < 0) {
            /* 诊断：-1 链路错误 / -2 取消 / -3 超时，不打任何响应内容 */
            PR_ERR("llm hdr: recv rt=%d stack_wm=%u", r,
                   (unsigned)uxTaskGetStackHighWaterMark(NULL));
            return false;
        }
        if (0 == r) {
            PR_ERR("llm hdr: recv eof (conn closed by peer)");
            return false;
        }
        hn++;
        if (hn >= 4 && 0 == memcmp(hdr + hn - 4, "\r\n\r\n", 4)) {
            break;
        }
        if (hn >= (int)sizeof(hdr) - 1) {
            PR_ERR("llm hdr: header too long (>=%d)", (int)sizeof(hdr) - 1);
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

        while (NULL != p && NULL != body && p < body) {
            const char *line_end = strstr(p, "\r\n");

            if (NULL == line_end || line_end > body) {
                break;
            }
            if (0 == strncasecmp(p, "Transfer-Encoding:", 18)) {
                const char *v = p + 18;
                size_t i = 0;

                /* newlib 无 strcasestr，手工小写后包含判断 */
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

/* 分块编码解码（SSE 用）：chunk 大小状态机保留本层，底层读字节走 t5_http_recv。
 * 返回：>0 数据 / 0 EOF / -1 错 / -2 取消 / -3 超时 / -4 分块错 */
static int __net_read(LLM_CONN_T *c, char *buf, int len, uint32_t deadline)
{
    t5_http_conn_t *hc = &c->hc;

    if (!c->chunked) {
        return t5_http_recv(hc, buf, (size_t)len, deadline);
    }
    if (0 == c->chunk_left) {
        char line[24];
        int n = 0;

        /* 分块之间可能有 CRLF，先跳过空行 */
        for (;;) {
            int r = t5_http_recv(hc, &line[n], 1, deadline);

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
        int r = t5_http_recv(hc, buf, (size_t)len, deadline);

        if (r > 0) {
            c->chunk_left -= (uint32_t)r;
        }
        return r;
    }
}

static int __body_read(LLM_CONN_T *c, char *buf, int len, uint32_t deadline)
{
    return __net_read(c, buf, len, deadline);
}

/* ---------- JSON / SSE ---------- */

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

/* 一轮成功对话后成对入历史（user + 完整回复）。半截回复/出错/被取消不进历史：
 * 调用点用 llm_ctx_commit_ok 判定（见 __cleanup 之后）。 */
static void __hist_push_turn(const char *user, const char *assistant)
{
    if (NULL == s_lock) {
        return;
    }
    tal_mutex_lock(s_lock);
    (void)llm_ctx_push_turn(&s_ctx, user, assistant);
    tal_mutex_unlock(s_lock);
}

void llm_clear_history(void)
{
    if (NULL == s_lock) {
        llm_ctx_init(&s_ctx);
        return;
    }
    tal_mutex_lock(s_lock);
    llm_ctx_init(&s_ctx);
    tal_mutex_unlock(s_lock);
}

/* 服务端 400/413（上下文过长）时丢最旧的一半历史后重试一次。返回 true 表示
 * 确实丢了东西、值得重试；false 表示历史已空（再试也没意义）。 */
static bool __hist_drop_half(void)
{
    bool any = false;

    if (NULL == s_lock) {
        return false;
    }
    tal_mutex_lock(s_lock);
    any = llm_ctx_drop_half(&s_ctx);
    tal_mutex_unlock(s_lock);

    return any;
}

/* ---------- 一次请求 ---------- */

/* 拼请求体：system 提示词在最前 + 历史 + 本轮 user。规则全在 llm_ctx.c 的纯函数
 * 里（开发机可单测）；这里持锁调用，避免和 UI 线程的清空/入栈打架。
 * 注意不要在栈上拷一份 llm_ctx_t 快照——它约 8KB，工作线程栈也只有 8KB。
 * 返回 >0 为长度；<0 表示装不下（调用方按"内容过长"报错，绝不截断后发）。 */
static int __build_body(const LLM_CFG_T *cfg, const char *user, char *body, size_t cap)
{
    int n = 0;

    if (NULL != s_lock) {
        tal_mutex_lock(s_lock);
    }
    n = llm_build_body(cfg->model, &s_ctx, user, body, cap);
    if (NULL != s_lock) {
        tal_mutex_unlock(s_lock);
    }

    return n;
}

/* 发送全部：底层走 t5_http_send（含 s_abort 取消与发送超时）。成功 true */
static bool __send_all(LLM_CONN_T *c, const char *buf, int len, uint32_t deadline)
{
    return (0 == t5_http_send(&c->hc, buf, (size_t)len, deadline));
}

/* 当前配置的服务地址是否就是本机的 ECS 网关（决定要不要用网关错误码表）。
 * 每次判定现读 KV：网关地址可能刚在设置页改过，缓存会过期。
 * 失败/未配置一律返回 false（按第三方服务处理，保持原错误文案）。 */
static bool __llm_points_to_gateway(const char *llm_host)
{
    char gw_host[GW_HOST_MAX + 1];
    char gw_token[GW_TOKEN_MAX + 1];

    if (0 != gw_cfg_load(gw_host, sizeof(gw_host), gw_token, sizeof(gw_token))) {
        return false; /* 网关未配置：谈不上"指向网关" */
    }
    return gw_same_endpoint(llm_host, gw_host);
}

/* 一次"连接 → 发请求 → 读响应头"。成功（HTTP 200）返回 true，连接保持打开供
 * 调用方读 SSE 流；失败返回 false 并关闭连接，*status 回填服务端状态码（0 表示
 * 没拿到），err 回填人话文案。拆出来是为了 400/413 时能在重开连接后重试。 */
static bool __request_once(const LLM_CFG_T *cfg, const LLM_EP_T *ep, LLM_CONN_T *c,
                           const char *body, int blen, int *status, char *err, size_t err_len)
{
    char hdr[512];
    uint32_t deadline = 0;

    *status = 0;
    err[0] = '\0';
    memset(c, 0, sizeof(*c));
    c->hc.fd = -1;

    /* 阶段2-A：连接 + TLS 握手 + TOFU 全部收敛到 t5_http（取消钩子挂 s_abort） */
    {
        t5_http_open_cfg_t open_cfg;
        char oerr[64];

        oerr[0] = '\0';
        memset(&open_cfg, 0, sizeof(open_cfg));
        open_cfg.tls = ep->tls;
        open_cfg.host = ep->host;
        open_cfg.port = ep->port;
        open_cfg.pin_kv_key = LLM_KV_PIN;
        open_cfg.connect_deadline = __now_ms() + T5_HTTP_CONNECT_TIMEOUT_MS;
        open_cfg.abort = &s_abort; /* 握手期即可被 llm_cancel 取消 */
        open_cfg.log_tag = "llm";
        if (0 != t5_http_open(&c->hc, &open_cfg, oerr, sizeof(oerr))) {
            bool mm = false;

            (void)t5_http_tofu_snapshot(LLM_KV_PIN, NULL, 0, &mm);
            if (mm) {
                snprintf(err, err_len, "%s", "证书指纹与已记录不一致，已拒绝（换服务端请在设置页重置指纹）");
            } else if ('\0' != oerr[0] && 0 == strncmp(oerr, "连接", 2)) {
                snprintf(err, err_len, "%s", "域名解析失败（检查 Wi-Fi）");
            } else {
                snprintf(err, err_len, "%s", oerr[0] ? oerr : "TLS 握手失败");
            }
            return false;
        }
    }

    /* 发送 + 读头共用一个截止时刻（连接已在 t5_http_open 内按 connect_deadline
     * 完成，这里给发送/读头留出读者超时窗口） */
    {
        char host_hdr[110];

        deadline = __now_ms() + T5_HTTP_TOTAL_TIMEOUT_MS;
        if ((ep->tls && 443 == ep->port) || (!ep->tls && 80 == ep->port)) {
            snprintf(host_hdr, sizeof(host_hdr), "%s", ep->host);
        } else {
            snprintf(host_hdr, sizeof(host_hdr), "%s:%u", ep->host, (unsigned)ep->port);
        }

        snprintf(hdr, sizeof(hdr),
                 "POST %s HTTP/1.1\r\nHost: %s\r\nAuthorization: Bearer %s\r\n"
                 "Content-Type: application/json\r\nAccept: text/event-stream\r\n"
                 "Content-Length: %d\r\nConnection: close\r\n\r\n",
                 ep->path, host_hdr, cfg->key, blen);

        if (!__send_all(c, hdr, (int)strlen(hdr), deadline) ||
            !__send_all(c, body, blen, deadline)) {
            snprintf(err, err_len, "%s", "发送请求失败");
            goto __fail;
        }
    }

    if (!__read_headers(c, status, deadline)) {
        *status = 0;
        snprintf(err, err_len, "%s", "读取响应头失败");
        goto __fail;
    }

    if (200 == *status) {
        return true;
    }

    /* 非 200：读一小段错误体，尽量给出人话 */
    {
        char ebody[200];
        int en = 0;
        uint32_t edeadline = __now_ms() + 5000;

        while (en < (int)sizeof(ebody) - 1) {
            int r = __body_read(c, ebody + en, 1, edeadline);

            if (r <= 0) {
                break;
            }
            en++;
        }
        /* 服务地址指向网关时，先把网关错误码翻成人话（gateway/README.md §7）。
         * 判定用"服务地址 == 网关地址"，不做 DNS/探测——纯字符串比较。
         * 不改请求格式：仍按 OpenAI 兼容的 /v1/chat/completions 发。 */
        {
            const char *gwmsg = NULL;

            if (__llm_points_to_gateway(cfg->host)) {
                gwmsg = gw_err_text_for_http(*status);
            }
            if (NULL != gwmsg) {
                snprintf(err, err_len, "%s", gwmsg);
                goto __fail; /* 必须走 __fail 关连接（不能直接 return） */
            }
        }
        if (en > 0) {
            cJSON *root = NULL;
            cJSON *m = NULL;

            ebody[en] = '\0';
            root = cJSON_Parse(ebody);
            if (NULL != root) {
                cJSON *errobj = cJSON_GetObjectItem(root, "error");

                m = cJSON_GetObjectItem((NULL != errobj) ? errobj : root, "message");
            }
            if (NULL != m && cJSON_IsString(m)) {
                snprintf(err, err_len, "HTTP %d: %.60s", *status, m->valuestring);
            } else {
                snprintf(err, err_len, "HTTP %d，请检查 Key 与服务地址", *status);
            }
            cJSON_Delete(root);
        } else if (400 == *status || 413 == *status) {
            /* 400/413 最常见的成因是上下文/请求过长：别提示用户去查 Key */
            snprintf(err, err_len, "HTTP %d，请求被拒（上下文或内容过长）", *status);
        } else {
            snprintf(err, err_len, "%s", "HTTP 请求被拒绝（检查 Key）");
        }
    }

__fail:
    t5_http_close(&c->hc);
    c->hc.fd = -1;

    return false;
}

static void __job_run(void)
{
    LLM_CFG_T cfg;
    LLM_EP_T ep;
    LLM_CONN_T c;
    LLM_STATE_E final_state = LLM_ERROR;
    char *body = NULL;
    int status = 0;
    uint32_t total_deadline = 0;
    char line[600];
    int ln = 0;
    bool done = false;
    bool body_ok = false;
    bool complete = false; /* 是否完整收尾（[DONE] 或干净 EOF）；半截不入历史 */
    int attempt = 0;

    memset(&c, 0, sizeof(c));
    c.hc.fd = -1;
    s_truncated = false;

    {
        int cfg_rt = __cfg_load(&cfg);

        if (0 != cfg_rt) {
            /* 诊断：8KB 工作线程栈水位（word），排查栈是否吃紧 */
            PR_ERR("llm job: cfg load failed rt=%d stack_wm=%u", cfg_rt,
                   (unsigned)uxTaskGetStackHighWaterMark(NULL));
            if (-1 == cfg_rt) {
                __set_error("请先在设置页填写 API Key");
            } else {
                __set_error("配置读取失败（KV），请重启设备再试");
            }
            s_state = LLM_ERROR;
            return;
        }
    }
    if (!__ep_parse(cfg.host, &ep)) {
        __set_error("服务地址格式不正确");
        s_state = LLM_ERROR;
        return;
    }

    /* 请求体走 PSRAM：LLM_BODY_BUF_MAX 按"历史上限 + 单条上限 + JSON 开销"算足
     * （见 llm_ctx.h），装得下整段历史，不再按最乐观估计 */
    body = (char *)tal_psram_malloc(LLM_BODY_BUF_MAX);
    if (NULL == body) {
        __set_error("内存不足");
        s_state = LLM_ERROR;
        return;
    }

    /* 发送：HTTP 400/413（上下文过长被服务端拒）时丢最旧一半历史重试一次。
     * 拿不到状态码（连接/读头失败）时只依赖本地硬上限，不重试。 */
    for (attempt = 0; attempt < 2; attempt++) {
        int blen = __build_body(&cfg, s_job_text, body, LLM_BODY_BUF_MAX);
        char rerr[LLM_ERR_MAX + 1];

        if (blen <= 0) {
            /* 硬上限：拼出来装不下就报错，绝不 snprintf 截断后发出去
             * （截断的 JSON 是坏请求，服务端只会回 400） */
            __set_error("内容过长（上下文超上限）");
            goto __cleanup;
        }
        if (__request_once(&cfg, &ep, &c, body, blen, &status, rerr, sizeof(rerr))) {
            break;
        }
        if ((400 == status || 413 == status) && 0 == attempt && __hist_drop_half()) {
            PR_NOTICE("llm: HTTP %d, drop oldest half of history and retry", status);
            continue;
        }
        if (400 == status || 413 == status) {
            PR_WARN("llm: HTTP %d still failing after history trim", status);
        }
        __set_error(rerr[0] ? rerr : "请求失败");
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
            /* 连接中断：已收到的内容仍可展示，但**不算完整**——不写进历史，
             * 否则下一轮追问会基于一句被掐断的残句 */
            body_ok = true;
            complete = false;
            break;
        }
        if (0 == n) {
            /* 干净 EOF：部分服务端不发 [DONE] 直接关连接，按完整处理 */
            body_ok = true;
            complete = true;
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
                    complete = true;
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
    if (c.hc.fd >= 0) {
        /* 阶段2-A：关连接（close_notify + 关 fd + 释放 SSL）收敛到 t5_http_close */
        t5_http_close(&c.hc);
        c.hc.fd = -1;
    }
    {
        bool mm = false;

        (void)t5_http_tofu_snapshot(LLM_KV_PIN, NULL, 0, &mm);
        if (mm) {
            final_state = LLM_ERROR;
        } else if (s_abort) {
            final_state = LLM_ERROR;
        } else if (body_ok && '\0' != s_reply[0]) {
            /* body_ok 只在收到 [DONE] / 干净 EOF 时置位；EOF 前断流算"半截"，
             * 展示照旧（已收内容仍可看），但不入历史 */
            final_state = LLM_DONE;
        } else if ('\0' != s_error[0]) {
            final_state = LLM_ERROR;
        } else {
            __set_error("空回复（服务端未返回内容）");
            final_state = LLM_ERROR;
        }
    }

    /* 只有完整收到回复才入历史：半截回复（取消/出错/断流）不入，否则追问
     * 会基于一句残句，反而更错。判定收在 llm_ctx_commit_ok（与主机测试同源）。 */
    if (llm_ctx_commit_ok(complete, s_abort, '\0' != s_reply[0])) {
        __hist_push_turn(s_job_text, s_reply);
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
    /* 初始化即清空上下文：静态区本来就是全零，这里显式写一次，避免以后
     * 改成堆分配/改上限时依赖零初始化 */
    llm_ctx_init(&s_ctx);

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
        PR_WARN("llm send: no key on caller thread");
        __set_error("请先在设置页填写 API Key");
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
