/**
 * @file gateway_client.c
 * @brief ECS 服务网关客户端实现：自建 HTTP + TOFU 指纹（HTTPS）/ 明文 + token（HTTP）
 *
 * 骨架抄 llm_client.c / weather_client.c（自建请求 + 树内 mbedtls + TOFU 哑 CA 链
 * + __net_read 200ms 门控 + send_all），差异点见 gateway_client.h 头注释：
 * 单后台工作线程 + 单信号量队列串行化 PING/TTS/ASR/IME，结果落互斥快照，事件经
 * ui_notify_post。以下取舍集中说明：
 *   - 单队列而非双通道：IME 请求体 <100B、服务端 <50ms，与 TTS/ASR 排队无感；
 *     双通道会引入双 TLS 上下文与并发握手（mbedtls 全局 RNG 非并发安全），不值。
 *   - 文本/二进制输入不预拷贝：提交方在 post 前保持缓冲有效（LVGL 静态串 /
 *     voice_memo 文件缓冲），工作线程消费前不释放。TTS 文本 ≤60B、ASR WAV
 *     来自调用方持有的 TF 文件缓冲、IME 拼音 ≤40B，均为短生命期，预拷贝省内存
 *     不省正确性，反增一次 PSRAM malloc 风险。
 *   - 事件只传 id/整型（gen），数据经快照 API 取（M1 防悬垂）；ui_notify 现有
 *     4 槽覆盖式队列 + 1s 心跳分发，DONE/ERROR 各态独立事件类型保证同任务不互踩。
 */

#include "gateway_client.h"
#include "ime_logic.h" /* UTF-8 截断/候选清洗（纯逻辑，主机可测） */
#include "gw_logic.h"  /* 自动 ping 退避 / 错误码翻译 / WAV 头（纯逻辑，主机可测） */

#include "tal_api.h"
#include "tal_kv.h"

#include "cfg_store.h" /* 阶段2-B：网关 token 属凭据，读写收口到此 */
#include "tls_lock.h"  /* 跨模块 TLS 握手串行化锁（与 llm/weather 共用） */
#include "t5_http.h"  /* 公共 HTTP/TLS 传输层（阶段2-A：收敛连接/TLS/收发/头解析/TOFU） */

#include "ui_notify.h"
#include "net_app.h" /* 自动 ping 需要知道 Wi-Fi 是否在线/刚重连 */

#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h> /* strncasecmp（逐头行匹配 Content-Type 等） */

#define GW_KV_HOST  "gw_host"
#define GW_KV_TOKEN "gw_token"
#define GW_KV_PIN   "gw_pin"
#define GW_KV_IME   "ime_cn" /* 中文输入开关（"0"/"1"，默认关） */

/* 端点/请求缓冲 */
#define GW_EP_HOST_MAX  96
#define GW_EP_PATH_MAX 96
#define GW_HDR_MAX      1024
/* 错误体截断缓冲（__parse_err 用，非整包响应缓冲）：只取信封前部读 msg 字段。
 * 原 512B 对 ASR 长转写响应不够（500 字符×3B UTF-8 可达 1500B），拆成按用途的
 * 常量：整包响应走 GW_ASR_JSON_MAX，错误体仍用 512B 小窗（msg 在信封前部）。 */
#define GW_BODY_MAX     512
/* ASR 响应缓冲（整包 JSON）：
 *   服务端 T5_GW_ASR_MAX_TEXT=500 字符，中文 UTF-8 每字 3B → 1500B；
 *   再加 JSON 转义（引号/反斜杠最坏翻倍按 +25% 计 → 375B）、信封
 *   {"code":0,"data":{"text":"...","dur_ms":N,"engine":"..."}} 约 80B、
 *   以及结尾 NUL 1B → 1500+375+80+1 ≈ 1956，取整到 2048B 留余量。
 *   原 512B 只够 170 汉字，长转写必被截断成坏 JSON（cJSON_Parse 失败）。 */
#define GW_ASR_JSON_MAX 2048

/* IME 缓冲按“9 候选 × 最坏 JSON 转义 + partial + 信封”计算：
 *   - 每候选文本 ≤GW_IME_WORD_MAX-1=63B（服务端 60B 上限），JSON 里引号/反斜杠
 *     转义最坏翻倍 → 63*2+2 引号 +1 逗号 ≈ 129B，取 WORD_MAX*2+4；
 *   - partial 为 ≤40 音节的字符串数组，最坏 ~40*(1+3+1)=200B，取 256B；
 *   - 信封 code/data/id(≤40)/more/括号约 100B，取 160B 余量。
 * 原 512B 连 9 个 16B 候选都放得下，放宽到 64B/候选后必须重算，否则响应被
 * 截断成坏 JSON（cJSON_Parse 失败）。+1 给结尾 NUL。 */
#define GW_IME_JSON_CAND_MAX   (GW_IME_WORD_MAX * 2 + 4)
#define GW_IME_JSON_PARTIAL_MAX 256
#define GW_IME_JSON_ENV_MAX    160
#define GW_IME_RESP_MAX \
    (GW_IME_CAND_MAX * GW_IME_JSON_CAND_MAX + GW_IME_JSON_PARTIAL_MAX + GW_IME_JSON_ENV_MAX + 1)
/* 请求体：py ≤40 + ctx ≤8 项每项转义翻倍 + page/max 与括号余量 */
#define GW_IME_REQ_MAX (GW_IME_PY_MAX + GW_IME_CTX_MAX * GW_IME_JSON_CAND_MAX + 64)

/* 超时（设计 §5.1）：ping 3s；ime 1.5s；tts/asr 连接 12s + 总 20s */
#define GW_PING_TIMEOUT_MS    3000
#define GW_IME_TIMEOUT_MS     1500
#define GW_CONNECT_TIMEOUT_MS 12000
#define GW_TOTAL_TIMEOUT_MS   20000

/* 可用缓存：上次 ping 成功且距今 ≤10min（§5.1 gw_available） */
#define GW_AVAIL_MS (10U * 60U * 1000U)

/* 自动 ping 的"醒来粒度"：工作线程在没排程时也按这个间隔醒一次，用来发现
 * Wi-Fi 重连翻转沿（net_app_state FAIL→ONLINE）与到点判定。2s 足够及时，
 * 且空转开销可忽略（线程醒来只做一次状态比较）。 */
#define GW_AUTO_PING_POLL_MS 2000u

#define GW_THREAD_STACK (1024 * 8)

/* 连接结构（一次请求一个，栈上；阶段2-A：传输骨架收敛到 t5_http） */
typedef struct {
    t5_http_conn_t hc;
    bool chunked;
    uint32_t chunk_left;
} GW_CONN_T;

/* 端点解析结果 */
typedef struct {
    bool tls;
    char host[GW_EP_HOST_MAX];
    uint16_t port;
    char path[GW_EP_PATH_MAX]; /* 不含接口名（接口名由各任务拼接） */
} GW_EP_T;

/* ---------- 模块状态 ---------- */

static volatile gw_state_t s_state = GW_IDLE;
static gw_task_type_t s_type = GW_TASK_NONE;
static gw_result_t s_result = GW_RES_NONE;

/* 互斥快照：结果数据 + 元信息（写侧工作线程、读侧 UI 持锁拷贝） */
static MUTEX_HANDLE s_lock = NULL;

/* 单队列：任务类型 + 提交时参数引用（工作线程消费前有效） + gen */
static SEM_HANDLE s_sem = NULL;
static THREAD_HANDLE s_thrd = NULL; /* tal_thread_create 不接受 NULL handle */
static bool s_inited = false;
static bool s_thread_ok = false;
static volatile bool s_quit = false;

static gw_task_type_t s_job_type = GW_TASK_NONE;
/* 队列里是否真有一个待跑任务（__gw_post 置位、工作线程消费后清位）。
 * 必要性：工作线程用定时等待（自动 ping 需要），被 kick 唤醒时信号量可能
 * 只是超时返回；若只看 s_job_type 会把上一轮残留类型再跑一遍（误改状态）。 */
static volatile bool s_job_pending = false;
static char s_job_text[GW_TTS_TEXT_MAX + 1];    /* TTS 文本 / IME 拼音（提交时拷贝） */
static uint8_t *s_job_wav = NULL;               /* ASR WAV 缓冲（模块 PSRAM 所有权） */
static size_t s_job_wav_len = 0;
static char s_job_ctx[GW_IME_CTX_MAX][GW_IME_WORD_MAX]; /* IME ctx 联想词（提交时拷贝） */
static int s_job_ctx_n = 0;
static int s_job_page = 0; /* IME 翻页页码（0 起） */
/* IME 请求/响应缓冲放静态区：响应最坏 ~1.6KB，工作线程栈仅 8KB 且 TLS 也要
 * 占栈，放栈上容易踩线；单队列串行执行，静态区无并发写。 */
static char s_ime_req[GW_IME_REQ_MAX];
static char s_ime_rbody[GW_IME_RESP_MAX];
static uint32_t s_job_gen = 0;

/* TTS 结果（PSRAM 缓冲，take 时移交所有权） */
static uint8_t *s_tts_buf = NULL;
static size_t s_tts_len = 0;
static uint32_t s_tts_gen = 0;

/* ASR 结果文本 */
static char s_asr_text[GW_ASR_TEXT_MAX + 1];
static uint32_t s_asr_gen = 0;

/* IME 结果：cands + partial */
static char s_ime_cands[GW_IME_CAND_MAX][GW_IME_WORD_MAX];
static int s_ime_cand_n = 0;
static char s_ime_partial[GW_IME_PY_MAX + 1];
static bool s_ime_more = false;
static uint32_t s_ime_gen = 0;

/* 中文输入开关缓存：-1=未读 KV，0=关，1=开（首次读取后缓存，避免 200ms 轮询读 flash） */
static int8_t s_ime_cn = -1;

/* 元信息（快照）：错误码 / 耗时 / 人话错误 */
static int s_err_code = 0;
static uint32_t s_elapsed_ms = 0;
static char s_err_text[64];

/* 可用缓存（gw_available）：上次 ping 成功时刻 */
static volatile uint32_t s_last_ok_ms = 0;

/* 自动 ping 排程（开机/Wi-Fi 重连触发 + 失败退避重试）。
 * 由后台工作线程在"空闲等待"里自己判定（见 __gw_thread 的定时等待），
 * 不走任务队列、不置 BUSY、不碰快照——这样与手动测连/转写/朗读/输入法
 * 完全解耦：不会出现"自动 ping 把别人的 BUSY 抢走"或"自动 ping 结果被
 * 别人 ack 掉"。开关与退避状态只有工作线程读写，无锁。 */
static gw_ping_backoff_t s_ping_bo;
static volatile bool s_auto_ping_on = false; /* kick 过才排程（未配置不排） */
static volatile bool s_auto_ping_kicked = false; /* kick 置位，工作线程消费后复位 */
/* 上一次看到的联网态（工作线程私有）：FAIL/IDLE → ONLINE 的翻转沿即"Wi-Fi
 * 重连"，此时复位退避立刻重探，不等退避档期。 */
static NET_APP_STATE_E s_net_last = NET_APP_IDLE;

/* 任务代数：每次提交 +1，UI 据此过滤上一轮残留结果 */
static volatile uint32_t s_gen = 0;


/* 前向声明（实现见任务段之后） */
static int __gw_json_code(cJSON *root);
static const char *__gw_done_text(gw_result_t r);

/* ---------- 小工具 ---------- */

static uint32_t __now_ms(void)
{
    return (uint32_t)tal_system_get_millisecond();
}

static void __set_error(int code, const char *msg)
{
    if (NULL == s_lock) {
        s_err_code = code;
        snprintf(s_err_text, sizeof(s_err_text), "%s", (NULL != msg) ? msg : "");
        return;
    }
    tal_mutex_lock(s_lock);
    s_err_code = code;
    snprintf(s_err_text, sizeof(s_err_text), "%s", (NULL != msg) ? msg : "");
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

/* ---------- 配置 ---------- */

int gw_cfg_load(char *host, size_t host_len, char *token, size_t token_len)
{
    if (NULL == host || NULL == token) {
        return -1;
    }
    (void)__kv_str(GW_KV_HOST, host, host_len);
    /* token 是凭据：走 cfg_store（二进制安全 + 掩码防线）；无值时置空 */
    token[0] = '\0';
    if (CFG_STORE_OK != cfg_store_get_cred(GW_KV_TOKEN, token, token_len, NULL)) {
        token[0] = '\0';
    }
    return ('\0' != host[0]) ? 0 : -1;
}

int gw_cfg_save(const char *host, const char *token)
{
    int rt = 0;

    if (NULL != host && '\0' != host[0]) {
        rt = tal_kv_set(GW_KV_HOST, (const uint8_t *)host, strlen(host));
        if (OPRT_OK != rt) {
            PR_ERR("gw save host failed: %d", rt);
            return rt;
        }
    }
    if (NULL != token && '\0' != token[0]) {
        /* if_changed：界面回填真值 + password 模式，用户没改就不写；
         * 若误传 "********" 掩码，cfg_store 会拒绝（CFG_STORE_ERR_MASK） */
        rt = cfg_store_set_cred_if_changed(GW_KV_TOKEN, token, strlen(token));
        if (CFG_STORE_OK != rt) {
            PR_ERR("gw save token failed: %d", rt);
            return rt;
        }
    }

    PR_NOTICE("gw cfg saved: host=%s token=%s", (NULL != host && '\0' != host[0]) ? "set" : "kept",
              (NULL != token && '\0' != token[0]) ? "set" : "kept");
    return OPRT_OK;
}

bool gw_has_token(void)
{
    char token[GW_TOKEN_MAX + 1];
    size_t n = 0;

    if (CFG_STORE_OK != cfg_store_get_cred(GW_KV_TOKEN, token, sizeof(token), &n)) {
        return false;
    }
    return (0 != n);
}

bool gw_configured(void)
{
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];

    if (0 != gw_cfg_load(host, sizeof(host), token, sizeof(token))) {
        return false; /* host 没配 */
    }
    return ('\0' != token[0]); /* 令牌也要有（服务端一律鉴权） */
}

const char *gw_pin_text(void)
{
    /* 阶段2-A：指纹显示收敛到 t5_http 分区（GW_KV_PIN）。返回"指纹 xxxx…"短文本 */
    static char buf[80];

    t5_http_tofu_snapshot(GW_KV_PIN, buf, sizeof(buf), NULL);
    return buf;
}

void gw_forget_pin(void)
{
    bool locked = (NULL != s_lock) && (OPRT_OK == tal_mutex_lock(s_lock));

    if (NULL != s_lock && !locked) {
        PR_ERR("gw forget pin aborted, lock broken");
        return;
    }
    t5_http_tofu_forget(GW_KV_PIN);
    PR_NOTICE("gw pin cleared");
    if (locked) {
        tal_mutex_unlock(s_lock);
    }
}

/* ---------- 端点解析 ---------- */

/* 支持两种形式（设计 §3.1）：
 *   IP:8443            → HTTPS 8443（默认端口按 scheme 补）
 *   http://IP:PORT     → HTTP 明文
 *   https://IP:PORT    → HTTPS
 * 无 scheme 前缀时按 HTTPS 处理（公网 TOFU 为默认链路）。path 存"前缀"，
 * 缺省为空串（不带尾 '/'），接口名由各任务以 "/v1/xxx" 拼接在前缀之后。 */
static bool __ep_parse(const char *cfg, GW_EP_T *ep)
{
    const char *p = cfg;
    const char *slash = NULL;
    const char *colon = NULL;
    size_t host_len = 0;

    memset(ep, 0, sizeof(*ep));
    ep->tls = true;
    ep->port = 8443;
    ep->path[0] = '\0'; /* 缺省前缀为空：与 "/v1/xxx" 拼接不产生双斜杠 */

    if (0 == strncmp(p, "https://", 8)) {
        p += 8;
    } else if (0 == strncmp(p, "http://", 7)) {
        p += 7;
        ep->tls = false;
        ep->port = 80;
    }

    slash = strchr(p, '/');
    colon = memchr(p, ':', (NULL != slash) ? (size_t)(slash - p) : strlen(p));
    {
        const char *host_end = (NULL != colon) ? colon : ((NULL != slash) ? slash : p + strlen(p));

        host_len = (size_t)(host_end - p);
    }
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
        /* 前缀规范化：ep->path 存"前缀"且永不带尾 '/'，端点路径一律以 '/' 开头，
         * 拼接点 __send_request 用 "%s%s"（ep->path + "/v1/xxx"）。缺省路径为空串，
         * 端点路径 "/v1/ping" 直接接上，不产生 "//v1/ping"（Starlette 不折叠双斜杠
         * → 404，契约见 docs/audit/26_gateway_contract.md §0/§8） */
        size_t n = strlen(slash);

        while (n > 0 && '/' == slash[n - 1]) {
            n--; /* 去掉结尾所有 '/'（"/" 与 "" 等价） */
        }
        if (n >= sizeof(ep->path)) {
            n = sizeof(ep->path) - 1;
        }
        memcpy(ep->path, slash, n);
        ep->path[n] = '\0';
    }

    return true;
}

/* ---------- 传输（收敛到 t5_http，阶段2-A） ----------
 * 明文/TLS 双链路、TLS 握手、TOFU 指纹固定、BIO 收发、连接超时全部由 t5_http
 * 承担；本层保留 chunked 状态机、HTTP 头解析（含 Content-Type）的调用包装。 */

/* 读：底层 t5_http_recv，返回口径同旧 __net_read（>0 / 0 EOF / 负值错） */
static int __net_read(GW_CONN_T *c, char *buf, int len, uint32_t deadline)
{
    return t5_http_recv(&c->hc, buf, (size_t)len, deadline);
}

/* 分块编码解码（本层状态机），底层字节流走 t5_http_recv */
static int __body_read(GW_CONN_T *c, char *buf, int len, uint32_t deadline)
{
    if (!c->chunked) {
        return __net_read(c, buf, len, deadline);
    }
    if (0 == c->chunk_left) {
        char line[24];
        int n = 0;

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

/* 发送全部：底层走 t5_http_send。成功 true */
static bool __send_all(GW_CONN_T *c, const char *buf, int len, uint32_t deadline)
{
    return (0 == t5_http_send(&c->hc, buf, (size_t)len, deadline));
}

/* 读响应头：状态码 / chunked / content-type（逐头行匹配 Content-Type）。成功 true */
static bool __read_headers(GW_CONN_T *c, int *status, char *ctype, int ctype_len, uint32_t deadline)
{
    char hdr[1024];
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
    ctype[0] = '\0';
    {
        const char *sp = strchr(hdr, ' ');

        if (NULL != sp) {
            *status = atoi(sp + 1);
        }
    }
    {
        const char *p = hdr;
        const char *body = strstr(hdr, "\r\n\r\n");
        char lower[28];

        while (NULL != p && NULL != body && p < body) {
            const char *line_end = strstr(p, "\r\n");

            if (NULL == line_end || line_end > body) {
                break;
            }
            if (0 == strncasecmp(p, "Content-Type:", 13)) {
                const char *v = p + 13;
                size_t i = 0;

                for (i = 0; i < sizeof(lower) - 1 && '\0' != v[i] && '\r' != v[i]; i++) {
                    lower[i] = (char)((v[i] >= 'A' && v[i] <= 'Z') ? (v[i] + 32) : v[i]);
                }
                lower[i] = '\0';
                snprintf(ctype, (size_t)ctype_len, "%s", lower);
            } else if (0 == strncasecmp(p, "Transfer-Encoding:", 18)) {
                const char *v = p + 18;
                size_t i = 0;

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

/* 读 body 到 buf（按 content-length 或 EOF 或 chunked 结束），返回读取字节数 */
static int __read_body(GW_CONN_T *c, char *buf, int cap, uint32_t deadline)
{
    int n = 0;

    while (n < cap) {
        int r = __body_read(c, buf + n, cap - n, deadline);

        if (r < 0) {
            return (0 == n) ? r : n;
        }
        if (0 == r) {
            break; /* EOF / chunked 结束 */
        }
        n += r;
    }
    return n;
}

/* 在 RIFF 字节流里定位 "data" 块（不校验 fmt 参数，只按 chunk id 跳过）。
 * 返回 data 数据偏移与字节数；非法/无 data 返回 false。ffmpeg 默认会在 fmt 后
 * 追加 LIST/INFOISFT 元数据块（实测 data 偏移 78B，18_复核 §4.9），故不能硬编码
 * 跳过 44B（契约 §5）。out_off/out_len 由调用方校验非 NULL。 */
static bool __wav_data_span(const uint8_t *buf, size_t total, size_t *out_off, size_t *out_len)
{
    size_t off = 0;

    if (NULL == out_off || NULL == out_len || total < 12) {
        return false;
    }
    if (0 != memcmp(buf, "RIFF", 4) || 0 != memcmp(buf + 8, "WAVE", 4)) {
        return false;
    }
    off = 12; /* RIFF 头之后进入 chunk 序列 */
    while (off + 8 <= total) {
        const uint8_t *p = buf + off;
        /* RIFF chunk: [4B id][4B size(小端)][size 字节数据][奇数补齐 1B] */
        uint32_t sz = (uint32_t)p[4] | ((uint32_t)p[5] << 8) | ((uint32_t)p[6] << 16) |
                      ((uint32_t)p[7] << 24);

        if (0 == memcmp(p, "data", 4)) {
            /* chunk size 可能超过实收（截断传输）：以实收为准 */
            size_t avail = total - off - 8;

            *out_off = off + 8;
            *out_len = (sz < avail) ? (size_t)sz : avail;
            return true;
        }
        if ((size_t)sz > total - off - 8) {
            break; /* 非法/截断的 chunk 长度：不再继续解析 */
        }
        off += 8 + (size_t)sz;
        if (0 != (sz & 1U)) {
            off += 1; /* RIFF chunk 按偶数字节对齐 */
        }
    }
    return false;
}

/* ---------- JSON 错误/字段解析 ---------- */

/* 从错误体 {"code":n,"msg":"..."} 提取人话文案；无则用默认 */
static void __parse_err(int status, const char *body, int blen, char *out, int out_len)
{
    cJSON *root = NULL;
    cJSON *msg = NULL;

    if (blen > 0 && NULL != body) {
        char tmp[GW_BODY_MAX];
        int cp = blen;

        /* 错误体/业务错误 JSON 可能来自 IME 大响应（>512B）：按 tmp 容量截断，
         * 防 memcpy 越界；msg 字段在信封前部，截断不影响取文案 */
        if (cp > (int)sizeof(tmp) - 1) {
            cp = (int)sizeof(tmp) - 1;
        }
        memcpy(tmp, body, (size_t)cp);
        tmp[cp] = '\0';
        root = cJSON_Parse(tmp);
    }
    if (NULL != root) {
        msg = cJSON_GetObjectItem(root, "msg");
        if (NULL != msg && cJSON_IsString(msg) && NULL != msg->valuestring) {
            snprintf(out, (size_t)out_len, "%s", msg->valuestring);
            cJSON_Delete(root);
            return;
        }
        cJSON_Delete(root);
    }
    /* 无 msg：按状态码给默认人话（优先用 gw_logic 的网关错误码表，
     * 见 gateway/README.md §7；不在表里的沿用原有文案） */
    {
        const char *gwmsg = gw_err_text_for_http(status);

        if (NULL != gwmsg) {
            snprintf(out, (size_t)out_len, "%s", gwmsg);
            return;
        }
    }
    if (401 == status) {
        snprintf(out, (size_t)out_len, "令牌被拒，请检查 TOKEN");
    } else if (0 != status) {
        snprintf(out, (size_t)out_len, "请求被拒（HTTP %d）", status);
    } else {
        snprintf(out, (size_t)out_len, "连接失败");
    }
}

/* 读一个小段错误体（非 200 时尽力取 msg，最多 cap 字节） */
static int __read_err_body(GW_CONN_T *c, char *buf, int cap, uint32_t deadline)
{
    int n = 0;

    while (n < cap) {
        int r = __body_read(c, buf + n, 1, deadline);

        if (r <= 0) {
            break;
        }
        n += r;
    }
    return n;
}

/* ---------- 任务执行 ---------- */

/* 打开连接（DNS + socket + 可选 TLS 握手）。成功返回 true 并填 c->hc.fd/c->hc.tls。
 * 阶段2-A：连接/TLS/TOFU 全部收敛到 t5_http_open（取消钩子挂 s_quit） */
static bool __connect(GW_CONN_T *c, const GW_EP_T *ep, char *note, int note_len, uint32_t deadline)
{
    t5_http_open_cfg_t open_cfg;
    char oerr[64];

    oerr[0] = '\0';
    memset(c, 0, sizeof(*c));
    c->hc.fd = -1;
    memset(&open_cfg, 0, sizeof(open_cfg));
    open_cfg.tls = ep->tls;
    open_cfg.host = ep->host;
    open_cfg.port = ep->port;
    open_cfg.pin_kv_key = (ep->tls) ? GW_KV_PIN : NULL;
    open_cfg.connect_deadline = deadline;
    open_cfg.abort = &s_quit; /* 握手/收发的取消统一走 s_quit */
    open_cfg.log_tag = "gw";
    if (0 != t5_http_open(&c->hc, &open_cfg, oerr, sizeof(oerr))) {
        bool mm = false;

        if (ep->tls) {
            (void)t5_http_tofu_snapshot(GW_KV_PIN, NULL, 0, &mm);
        }
        if (mm) {
            snprintf(note, (size_t)note_len, "证书指纹不符，已拒绝");
        } else if ('\0' != oerr[0]) {
            snprintf(note, (size_t)note_len, "%s", oerr);
        } else {
            snprintf(note, (size_t)note_len, "TLS 握手失败");
        }
        return false;
    }
    return true;
}

/* 发请求头 + 体（含 X-T5-Token）。body 可为 NULL（GET/无体） */
static bool __send_request(GW_CONN_T *c, const GW_EP_T *ep, const char *method, const char *path,
                           const char *token, const char *body, int body_len, uint32_t deadline)
{
    char hdr[GW_HDR_MAX];
    char host_hdr[GW_EP_HOST_MAX + 8];
    int hlen = 0;

    if ((ep->tls && 443 == ep->port) || (!ep->tls && 80 == ep->port)) {
        snprintf(host_hdr, sizeof(host_hdr), "%s", ep->host);
    } else {
        snprintf(host_hdr, sizeof(host_hdr), "%s:%u", ep->host, (unsigned)ep->port);
    }

    hlen = snprintf(hdr, sizeof(hdr),
                    "%s %s%s HTTP/1.1\r\nHost: %s\r\nUser-Agent: t5-gateway/0.13\r\n"
                    "X-T5-Token: %s\r\nConnection: close\r\n",
                    method, ep->path, path, host_hdr, token);
    if (hlen < 0 || hlen >= (int)sizeof(hdr)) {
        return false;
    }
    if (NULL != body && body_len > 0) {
        int h2 = snprintf(hdr + hlen, sizeof(hdr) - (size_t)hlen,
                          "Content-Type: application/json\r\nContent-Length: %d\r\n\r\n",
                          body_len);
        if (h2 < 0 || h2 >= (int)(sizeof(hdr) - (size_t)hlen)) {
            return false;
        }
        hlen += h2;
    } else {
        /* 无体请求（ping）：头终止空行必须计入已发送字节 hlen（契约 §0：
         * HTTP/1.1 请求头以 \r\n\r\n 终止） */
        int h2 = snprintf(hdr + hlen, sizeof(hdr) - (size_t)hlen, "\r\n");

        if (h2 < 0 || h2 >= (int)(sizeof(hdr) - (size_t)hlen)) {
            return false;
        }
        hlen += h2;
    }

    if (!__send_all(c, hdr, hlen, deadline)) {
        return false;
    }
    if (NULL != body && body_len > 0) {
        if (!__send_all(c, body, body_len, deadline)) {
            return false;
        }
    }
    return true;
}

/* 清理连接资源（阶段2-A：close_notify + 关 fd + 释放 SSL 收敛到 t5_http_close）。
 * tls_up 参数保留以维持调用点不变（t5_http 内部按 hc.tls 决定 close_notify） */
static void __conn_close(GW_CONN_T *c, bool tls_up)
{
    (void)tls_up;
    if (c->hc.fd >= 0) {
        t5_http_close(&c->hc);
    }
}

/* ---------- 各任务 ---------- */

/* ping 一次（不含状态机/快照写入）：成功 true；失败把原因写进 err 并回填错误码
 * （-2=未配置/地址非法，-1=本地连接/收发失败，>0=HTTP 状态码）。
 * 拆出来的原因：自动 ping 要复用同一套探测，但绝不能碰状态机/快照——否则
 * 会和 UI 手动"测连"、备忘录转写等任务的收尾互相 ack/误判。 */
static bool __ping_once(int *err_code, char *err, size_t err_len)
{
    GW_EP_T ep;
    GW_CONN_T c;
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];
    char note[48];
    char ctype[32];
    int status = 0;
    uint32_t deadline = 0;

    memset(&c, 0, sizeof(c));
    c.hc.fd = -1;

    if (0 != gw_cfg_load(host, sizeof(host), token, sizeof(token))) {
        if (NULL != err_code) {
            *err_code = -2;
        }
        snprintf(err, err_len, "%s", "请先在设置页填写网关地址");
        return false;
    }
    if (!__ep_parse(host, &ep)) {
        if (NULL != err_code) {
            *err_code = -2;
        }
        snprintf(err, err_len, "%s", "地址格式不对");
        return false;
    }

    deadline = __now_ms() + GW_PING_TIMEOUT_MS;
    if (!__connect(&c, &ep, note, sizeof(note), deadline)) {
        if (NULL != err_code) {
            *err_code = -1;
        }
        snprintf(err, err_len, "%s", note);
        goto __fail;
    }
    if (!__send_request(&c, &ep, "GET", "/v1/ping", token, NULL, 0, deadline)) {
        if (NULL != err_code) {
            *err_code = -1;
        }
        snprintf(err, err_len, "%s", "发送失败");
        goto __fail;
    }
    if (!__read_headers(&c, &status, ctype, sizeof(ctype), deadline)) {
        if (NULL != err_code) {
            *err_code = -1;
        }
        snprintf(err, err_len, "%s", "读取响应头失败");
        goto __fail;
    }
    if (200 != status) {
        char ebody[160];
        int en = __read_err_body(&c, ebody, (int)sizeof(ebody) - 1, deadline);

        __parse_err(status, ebody, en, note, sizeof(note));
        if (NULL != err_code) {
            *err_code = status;
        }
        snprintf(err, err_len, "%s", note);
        goto __fail;
    }
    /* ping 成功：刷新可用缓存时刻 */
    s_last_ok_ms = __now_ms();
    err[0] = '\0';
    __conn_close(&c, true);
    return true;

__fail:
    __conn_close(&c, true);
    return false;
}

/* ping 任务（手动测连 / gw_ping）：探测结果落状态机与快照 */
static void __run_ping(uint32_t t0)
{
    char note[48];
    int code = 0;

    if (__ping_once(&code, note, sizeof(note))) {
        s_result = GW_RES_PING;
        __set_error(0, "");
        PR_NOTICE("gw ping ok (%u ms)", (unsigned)(__now_ms() - t0));
    } else {
        s_result = GW_RES_NONE;
        __set_error(code, note);
    }
}

/* TTS：JSON {"text":...} → 按 Content-Type 分叉 WAV（PSRAM PCM）或 JSON 错误 */
static void __run_tts(uint32_t t0)
{
    GW_EP_T ep;
    GW_CONN_T c;
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];
    char note[48];
    char ctype[32];
    char body[GW_TTS_TEXT_MAX * 2 + 64]; /* 原文最坏全转义 1200B + 包装 ~40B（与 GW_TTS_TEXT_MAX 联动） */
    char jbody[512];
    int status = 0;
    int bn = 0;
    uint32_t deadline = 0;
    uint32_t total_deadline = 0;
    uint8_t *pcm = NULL;
    uint32_t gen = s_job_gen;

    memset(&c, 0, sizeof(c));
    c.hc.fd = -1;

    if (0 != gw_cfg_load(host, sizeof(host), token, sizeof(token))) {
        __set_error(-2, "请先在设置页填写网关地址");
        goto __done;
    }
    if (!__ep_parse(host, &ep)) {
        __set_error(-2, "地址格式不对");
        goto __done;
    }

    /* 请求体：{"text":"...","voice":"","speed":1.0}（voice/speed 用服务端默认）。
     * 缓冲按 GW_TTS_TEXT_MAX 原文最坏全转义（×2）+ 包装 ~36B + NUL 计算，
     * 与 GW_TTS_TEXT_MAX 联动（改上限必须重算，否则 snprintf 截断）。 */
    {
        size_t o = 0;
        char esc[GW_TTS_TEXT_MAX * 2 + 4];
        const char *src = s_job_text;
        size_t i = 0;

        while (src[i] != '\0' && o + 2 < sizeof(esc)) {
            char ch = src[i++];

            if ('"' == ch || '\\' == ch) {
                esc[o++] = '\\';
                esc[o++] = ch;
            } else {
                esc[o++] = ch;
            }
        }
        esc[o] = '\0';
        if (snprintf(body, sizeof(body), "{\"text\":\"%s\",\"voice\":\"\",\"speed\":1.0}",
                     esc) < 0) {
            __set_error(-1, "文本编码失败");
            goto __done;
        }
    }

    deadline = __now_ms() + GW_CONNECT_TIMEOUT_MS;
    if (!__connect(&c, &ep, note, sizeof(note), deadline)) {
        __set_error(-1, note);
        goto __done;
    }
    if (!__send_request(&c, &ep, "POST", "/v1/tts", token, body, (int)strlen(body), deadline)) {
        __set_error(-1, "发送失败");
        goto __done;
    }
    if (!__read_headers(&c, &status, ctype, sizeof(ctype), deadline)) {
        __set_error(-1, "读取响应头失败");
        goto __done;
    }
    if (200 != status) {
        char ebody[200];
        int en = __read_err_body(&c, ebody, (int)sizeof(ebody) - 1, deadline);

        __parse_err(status, ebody, en, note, sizeof(note));
        __set_error(status, note);
        goto __done;
    }

    /* 按 Content-Type 分叉：audio/wav → 二进制 PCM；否则按 JSON 错误处理 */
    if (NULL != strstr(ctype, "wav")) {
        pcm = (uint8_t *)tal_psram_malloc(700 * 1024);
        if (NULL == pcm) {
            __set_error(-1, "内存不足");
            goto __done;
        }
        total_deadline = __now_ms() + GW_TOTAL_TIMEOUT_MS;
        bn = __read_body(&c, (char *)pcm, 700 * 1024, total_deadline);
        if (bn <= 0) {
            __set_error(-1, "语音数据为空");
            tal_psram_free(pcm);
            pcm = NULL;
            goto __done;
        }
        /* 服务端返回 WAV（16k/16bit/mono，ffmpeg 可能带 LIST/INFOISFT 元数据块，
         * data 块偏移不定）。板子播放契约是裸 PCM（audio_app_play_extern 收
         * 16k/16bit/mono）。按 RIFF chunk 序列定位 data 块（__wav_data_span，
         * 契约 §5），剥出头再交付，UI 侧零处理；不像 WAV 则整段当 PCM 交付
         * （兜底，不静默吞数据）。 */
        {
            size_t data_off = 0;
            size_t data_len = 0;

            if (__wav_data_span(pcm, (size_t)bn, &data_off, &data_len)) {
                if (data_len > 0 && data_off < (size_t)bn) {
                    memmove(pcm, pcm + data_off, data_len);
                    bn = (int)data_len;
                } else {
                    __set_error(-1, "语音数据为空");
                    tal_psram_free(pcm);
                    pcm = NULL;
                    goto __done;
                }
            }
            /* 非 WAV（无 RIFF/data）：整段当 PCM 交付 */
        }
        /* 锁内移交：释放上一轮残留 PCM，装入本轮 */
        tal_mutex_lock(s_lock);
        if (NULL != s_tts_buf) {
            tal_psram_free(s_tts_buf);
            s_tts_buf = NULL;
        }
        s_tts_buf = pcm;
        s_tts_len = (size_t)bn;
        s_tts_gen = gen;
        tal_mutex_unlock(s_lock);
        pcm = NULL; /* 所有权已移交 */
        s_result = GW_RES_TTS;
        __set_error(0, "");
        PR_NOTICE("gw tts ok: %d bytes pcm (%u ms)", bn, (unsigned)(__now_ms() - t0));
    } else {
        /* 非 WAV：当 JSON 错误体读（服务端可能返回 code!=0 的 JSON 说明） */
        int en = __read_body(&c, jbody, (int)sizeof(jbody) - 1, deadline);

        __parse_err(status, jbody, en, note, sizeof(note));
        __set_error(status, note);
    }

__done:
    if (NULL != pcm) {
        tal_psram_free(pcm);
    }
    __conn_close(&c, true);
}

/* ASR：WAV 直传 → JSON {"code":0,"data":{"text":...}} */
static void __run_asr(uint32_t t0)
{
    GW_EP_T ep;
    GW_CONN_T c;
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];
    char note[48];
    char ctype[32];
    /* 请求头(~150B) + WAV 直传体(≤360KB)，缓冲留 256B 头余量（栈上分配，
     * 与 llm/weather 的 PSRAM body 不同：ASR 一次性拼装后全量 send，栈 8KB
     * 够放 360KB 需 PSRAM——改用 PSRAM 防栈溢出） */
    char *body = NULL;
    int status = 0;
    int bn = 0;
    uint32_t deadline = 0;
    cJSON *root = NULL;
    cJSON *data = NULL;
    cJSON *text = NULL;

    memset(&c, 0, sizeof(c));
    c.hc.fd = -1;

    if (NULL == s_job_wav || s_job_wav_len == 0 || s_job_wav_len > GW_ASR_WAV_MAX) {
        __set_error(-2, "录音数据无效");
        goto __done;
    }
    if (0 != gw_cfg_load(host, sizeof(host), token, sizeof(token))) {
        __set_error(-2, "请先在设置页填写网关地址");
        goto __done;
    }
    if (!__ep_parse(host, &ep)) {
        __set_error(-2, "地址格式不对");
        goto __done;
    }

    /* body 缓冲走 PSRAM（头 ~150B + WAV ≤360KB，栈放不下）：请求头 + WAV 直传 */
    body = (char *)tal_psram_malloc(GW_ASR_WAV_MAX + 256);
    if (NULL == body) {
        __set_error(-1, "内存不足");
        goto __done;
    }
    {
        char hdr[192];
        char host_hdr[GW_EP_HOST_MAX + 8];
        int hlen = 0;

        /* Host 头口径与 __send_request 一致：非默认端口带 :port（契约 §1） */
        if ((ep.tls && 443 == ep.port) || (!ep.tls && 80 == ep.port)) {
            snprintf(host_hdr, sizeof(host_hdr), "%s", ep.host);
        } else {
            snprintf(host_hdr, sizeof(host_hdr), "%s:%u", ep.host, (unsigned)ep.port);
        }
        hlen = snprintf(hdr, sizeof(hdr),
                        "POST %s/v1/asr HTTP/1.1\r\nHost: %s\r\nUser-Agent: t5-gateway/0.13\r\n"
                        "X-T5-Token: %s\r\nContent-Type: audio/wav\r\nConnection: close\r\n"
                        "Content-Length: %u\r\n\r\n",
                        ep.path, host_hdr, token, (unsigned)s_job_wav_len);
        if (hlen < 0 || hlen >= (int)sizeof(hdr)) {
            __set_error(-1, "请求头过长");
            goto __done;
        }
        memcpy(body, hdr, (size_t)hlen);
        bn = hlen;
    }
    memcpy(body + bn, s_job_wav, s_job_wav_len);
    bn += (int)s_job_wav_len;

    deadline = __now_ms() + GW_CONNECT_TIMEOUT_MS;
    if (!__connect(&c, &ep, note, sizeof(note), deadline)) {
        __set_error(-1, note);
        goto __done;
    }
    if (!__send_all(&c, body, bn, deadline)) {
        __set_error(-1, "发送失败");
        goto __done;
    }
    if (!__read_headers(&c, &status, ctype, sizeof(ctype), deadline)) {
        __set_error(-1, "读取响应头失败");
        goto __done;
    }
    if (200 != status) {
        char ebody[200];
        int en = __read_err_body(&c, ebody, (int)sizeof(ebody) - 1, deadline);

        __parse_err(status, ebody, en, note, sizeof(note));
        __set_error(status, note);
        goto __done;
    }
    {
        /* ASR 整包响应缓冲（静态区，避免 8KB 工作线程栈上放 2KB）：
         * 算法见 GW_ASR_JSON_MAX 注释（500 字×3B + 转义 + 信封 ≈1956 → 2048）。
         * 原 512B 连 170 汉字都放不下，长转写被截断成坏 JSON 报"数据格式异常" */
        static char rbody[GW_ASR_JSON_MAX];
        int rbn = __read_body(&c, rbody, (int)sizeof(rbody) - 1, deadline);

        if (rbn <= 0) {
            __set_error(-1, "响应为空");
            goto __done;
        }
        rbody[rbn] = '\0';
        root = cJSON_Parse(rbody);
        if (NULL == root) {
            __set_error(-1, "数据格式异常");
            goto __done;
        }
        if (0 != __gw_json_code(root)) {
            /* 服务端在 200 里带 code!=0（理论不该出现，防御） */
            __parse_err(0, rbody, rbn, note, sizeof(note));
            __set_error(-1, note);
            goto __done;
        }
    }
    data = cJSON_GetObjectItem(root, "data");
    text = (NULL != data) ? cJSON_GetObjectItem(data, "text") : NULL;
    if (NULL == text || !cJSON_IsString(text) || NULL == text->valuestring) {
        __set_error(-1, "数据格式异常");
        goto __done;
    }
    tal_mutex_lock(s_lock);
    snprintf(s_asr_text, sizeof(s_asr_text), "%s", text->valuestring);
    s_asr_gen = s_job_gen;
    tal_mutex_unlock(s_lock);
    s_result = GW_RES_ASR;
    __set_error(0, "");
    PR_NOTICE("gw asr ok: %u chars (%u ms)", (unsigned)strlen(s_asr_text),
              (unsigned)(__now_ms() - t0));

__done:
    cJSON_Delete(root);
    if (NULL != body) {
        tal_psram_free(body);
    }
    /* 任务 WAV 副本是模块自有 PSRAM（gw_asr 提交时拷贝），消费完即释放；
     * 释放发生在置 DONE 之前（工作线程尾部），新提交在 BUSY 检查后才可能覆盖 */
    if (NULL != s_job_wav) {
        tal_psram_free(s_job_wav);
        s_job_wav = NULL;
        s_job_wav_len = 0;
    }
    __conn_close(&c, true);
}

/* IME：JSON {"py":...,"ctx":[...],"page":N,"max":9}
 *   → {"code":0,"data":{"cands":[...],"partial":[...],"more":bool,"id":"..."}}
 * 请求/响应缓冲均为模块静态（GW_IME_REQ_MAX / GW_IME_RESP_MAX，算法见常量注释）。 */
static void __run_ime(uint32_t t0)
{
    GW_EP_T ep;
    GW_CONN_T c;
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];
    char note[48];
    char ctype[32];
    int status = 0;
    uint32_t deadline = 0;
    cJSON *root = NULL;
    cJSON *data = NULL;
    cJSON *cands = NULL;
    cJSON *partial = NULL;
    cJSON *more = NULL;
    uint32_t gen = s_job_gen;

    memset(&c, 0, sizeof(c));
    c.hc.fd = -1;

    if (0 != gw_cfg_load(host, sizeof(host), token, sizeof(token))) {
        __set_error(-2, "请先在设置页填写网关地址");
        goto __done;
    }
    if (!__ep_parse(host, &ep)) {
        __set_error(-2, "地址格式不对");
        goto __done;
    }

    /* 请求体：{"py":"...","ctx":["..."],"page":N,"max":9}（契约 §4）。
     * 逐段 append 并校验 snprintf 返回值，防截断后 sizeof-o 下溢越界。 */
    {
        size_t o = 0;
        int i = 0;
        int w = 0;

        w = snprintf(s_ime_req, sizeof(s_ime_req), "{\"py\":\"%s\",\"ctx\":[", s_job_text);
        if (w < 0 || (size_t)w >= sizeof(s_ime_req)) {
            __set_error(-1, "请求体过长");
            goto __done;
        }
        o = (size_t)w;
        for (i = 0; i < s_job_ctx_n; i++) {
            char esc[GW_IME_WORD_MAX * 2 + 1];
            size_t eo = 0;
            const char *sp = s_job_ctx[i];

            while ('\0' != *sp && eo + 2 < sizeof(esc)) {
                char ch = *sp++;

                if ('"' == ch || '\\' == ch) {
                    esc[eo++] = '\\';
                }
                esc[eo++] = ch;
            }
            esc[eo] = '\0';
            w = snprintf(s_ime_req + o, sizeof(s_ime_req) - o, "%s\"%s\"", (i > 0) ? "," : "",
                         esc);
            if (w < 0 || (size_t)w >= sizeof(s_ime_req) - o) {
                __set_error(-1, "请求体过长");
                goto __done;
            }
            o += (size_t)w;
        }
        w = snprintf(s_ime_req + o, sizeof(s_ime_req) - o, "],\"page\":%d,\"max\":%d}",
                     s_job_page, GW_IME_CAND_MAX);
        if (w < 0 || (size_t)w >= sizeof(s_ime_req) - o) {
            __set_error(-1, "请求体过长");
            goto __done;
        }
        (void)w;
    }

    deadline = __now_ms() + GW_IME_TIMEOUT_MS;
    if (!__connect(&c, &ep, note, sizeof(note), deadline)) {
        __set_error(-1, note);
        goto __done;
    }
    if (!__send_request(&c, &ep, "POST", "/v1/ime", token, s_ime_req,
                        (int)strlen(s_ime_req), deadline)) {
        __set_error(-1, "发送失败");
        goto __done;
    }
    if (!__read_headers(&c, &status, ctype, sizeof(ctype), deadline)) {
        __set_error(-1, "读取响应头失败");
        goto __done;
    }
    if (200 != status) {
        char ebody[200];
        int en = __read_err_body(&c, ebody, (int)sizeof(ebody) - 1, deadline);

        __parse_err(status, ebody, en, note, sizeof(note));
        __set_error(status, note);
        goto __done;
    }
    {
        int rbn = __read_body(&c, s_ime_rbody, (int)sizeof(s_ime_rbody) - 1, deadline);

        if (rbn <= 0) {
            __set_error(-1, "响应为空");
            goto __done;
        }
        s_ime_rbody[rbn] = '\0';
        root = cJSON_Parse(s_ime_rbody);
    }
    if (NULL == root) {
        __set_error(-1, "数据格式异常");
        goto __done;
    }
    if (0 != __gw_json_code(root)) {
        __parse_err(0, s_ime_rbody, (int)strlen(s_ime_rbody), note, sizeof(note));
        __set_error(-1, note);
        goto __done;
    }
    data = cJSON_GetObjectItem(root, "data");
    if (NULL == data || !cJSON_IsObject(data)) {
        __set_error(-1, "数据格式异常");
        goto __done;
    }
    cands = cJSON_GetObjectItem(data, "cands");
    partial = cJSON_GetObjectItem(data, "partial");
    more = cJSON_GetObjectItem(data, "more");
    if (NULL == cands || !cJSON_IsArray(cands)) {
        __set_error(-1, "数据格式异常");
        goto __done;
    }
    {
        int n = cJSON_GetArraySize(cands);
        int i = 0;

        if (n > GW_IME_CAND_MAX) {
            n = GW_IME_CAND_MAX;
        }
        tal_mutex_lock(s_lock);
        s_ime_cand_n = 0;
        s_ime_more = (NULL != more && cJSON_IsTrue(more));
        for (i = 0; i < n; i++) {
            cJSON *it = cJSON_GetArrayItem(cands, i);

            if (NULL != it && cJSON_IsString(it) && NULL != it->valuestring) {
                /* 按完整 UTF-8 字符拷贝到 64B 槽（服务端 ≤60B；超长/半截防御） */
                if (0 != ime_utf8_copy(s_ime_cands[s_ime_cand_n], GW_IME_WORD_MAX,
                                       it->valuestring)) {
                    s_ime_cand_n++;
                }
            }
        }
        if (NULL != partial && cJSON_IsArray(partial)) {
            /* partial 为前缀音节数组（如 ["ni","nihao"]），以空格拼接成提示串
             * （契约 §4）。逐项写入 s_ime_partial，超宽截断 */
            size_t po = 0;
            int pn = cJSON_GetArraySize(partial);
            int pi = 0;

            s_ime_partial[0] = '\0';
            for (pi = 0; pi < pn && po < sizeof(s_ime_partial) - 1; pi++) {
                cJSON *it = cJSON_GetArrayItem(partial, pi);
                const char *sp = (NULL != it && cJSON_IsString(it) && NULL != it->valuestring)
                                     ? it->valuestring
                                     : "";

                if ('\0' != sp[0] && po > 0 && po < sizeof(s_ime_partial) - 1) {
                    s_ime_partial[po++] = ' ';
                }
                while ('\0' != *sp && po < sizeof(s_ime_partial) - 1) {
                    s_ime_partial[po++] = *sp++;
                }
                s_ime_partial[po] = '\0';
            }
            s_ime_partial[sizeof(s_ime_partial) - 1] = '\0';
        } else {
            s_ime_partial[0] = '\0';
        }
        s_ime_gen = gen;
        tal_mutex_unlock(s_lock);
    }
    s_result = GW_RES_IME;
    __set_error(0, "");
    PR_NOTICE("gw ime ok: %d cands more=%d (%u ms)", s_ime_cand_n, (int)s_ime_more,
              (unsigned)(__now_ms() - t0));

__done:
    cJSON_Delete(root);
    __conn_close(&c, true);
}

/* ---------- 工作线程 ---------- */

/* 取响应 JSON 的 code 字段（成功=0；缺失按 -1 视为错误）。root 已被调用方解析 */
static int __gw_json_code(cJSON *root)
{
    cJSON *code = cJSON_GetObjectItem(root, "code");

    if (NULL != code && cJSON_IsNumber(code)) {
        return (int)code->valuedouble;
    }
    return -1;
}

/* 各任务 DONE 时的事件区短文案（2 字，字表已核对，UI 侧直显） */
static const char *__gw_done_text(gw_result_t r)
{
    switch (r) {
    case GW_RES_PING:
        return "在线";
    case GW_RES_TTS:
        return "就绪";
    case GW_RES_ASR:
        return "转完";
    case GW_RES_IME:
        return "候选";
    default:
        return "完成";
    }
}

/* 自动 ping 一次（工作线程内，空闲时调用）：不碰状态机/快照/事件，
 * 只刷 s_last_ok_ms 与退避状态。失败日志节流（只首次与状态翻转时打）。 */
static void __auto_ping_once(void)
{
    char note[48];
    int code = 0;
    uint32_t now = __now_ms();
    bool ok = false;

    if (!gw_configured()) {
        /* 未配置：不 ping。仍要排程（否则工作线程会按 1ms 粒度空转）：复用
         * 成功路径的间隔，等用户在设置页保存后由 gw_auto_ping_kick 立即唤醒 */
        gw_ping_backoff_on_ok(&s_ping_bo, now);
        return;
    }
    ok = __ping_once(&code, note, sizeof(note));
    if (ok) {
        gw_ping_backoff_on_ok(&s_ping_bo, now);
        PR_NOTICE("gw auto ping ok, next in %us",
                  (unsigned)(GW_AUTO_PING_OK_MS / 1000u));
    } else {
        uint32_t wait = gw_ping_backoff_on_error(&s_ping_bo, now);

        PR_WARN("gw auto ping failed (%d): %s, retry in %us", code, note,
                (unsigned)(wait / 1000u));
    }
}

static void __gw_thread(void *arg)
{
    (void)arg;

    PR_NOTICE("gw thread start");
    gw_ping_backoff_reset(&s_ping_bo);
    while (1) {
        uint32_t wait = GW_AUTO_PING_POLL_MS; /* 无排程时也定期醒来（看 Wi-Fi 翻转沿） */
        bool got = false;

        /* 定时等待：到点看自动 ping 是否该发；被 __gw_post/kick 唤醒则立刻处理。
         * 用"剩余退避时长"做超时，退避 5s→15s→30s→60s 才能准时生效。 */
        if (s_auto_ping_on) {
            uint32_t now = __now_ms();
            int32_t left = (int32_t)(s_ping_bo.next_ms - now);

            if (s_ping_bo.next_ms == 0 || left <= 0) {
                wait = 1; /* 已到点：下一拍立刻判定 */
            } else if ((uint32_t)left < GW_AUTO_PING_POLL_MS) {
                wait = (uint32_t)left;
            }
        }
        got = (OPRT_OK == tal_semaphore_wait(s_sem, wait));
        if (s_quit) {
            continue;
        }
        /* 刚被 kick（开机/Wi-Fi 重连）：复位退避，立即允许一次探测 */
        if (s_auto_ping_kicked) {
            s_auto_ping_kicked = false;
            gw_ping_backoff_reset(&s_ping_bo);
        }
        /* Wi-Fi 重连翻转沿（FAIL/IDLE → ONLINE）：同样复位退避重探。放在
         * 这里而不是等调用方通知，是因为 net_app 的连接回调是 SDK 线程，
         * 不该在 SDK 回调里做网络请求；工作线程自己看状态最省事 */
        {
            NET_APP_STATE_E ns = net_app_state();

            if (NET_APP_ONLINE == ns && NET_APP_ONLINE != s_net_last) {
                gw_ping_backoff_reset(&s_ping_bo);
                PR_NOTICE("gw auto ping: wifi back online, re-probe");
            }
            s_net_last = ns;
        }
        /* 单队列：只有 __gw_post 置了 pending 才消费任务（防 kick 唤醒时误跑
         * 残留任务类型，见 s_job_pending 注释） */
        if (got && s_job_pending) {
            gw_task_type_t t = s_job_type;
            uint32_t t0 = __now_ms();

            s_job_pending = false;
            switch (t) {
            case GW_TASK_PING:
                __run_ping(t0);
                break;
            case GW_TASK_TTS:
                __run_tts(t0);
                break;
            case GW_TASK_ASR:
                __run_asr(t0);
                break;
            case GW_TASK_IME:
                __run_ime(t0);
                break;
            default:
                break;
            }
            s_elapsed_ms = __now_ms() - t0;
            /* 状态机退出：任务执行完必须离开 BUSY（GW_DONE/GW_ERROR），否则
             * UI 三处轮询（ui_settings/ui_memo/ui_kbd）永久停在"进行中"
             * （17_复核 §3.2）。esc 后由 UI 调 gw_ack() 回 IDLE。 */
            {
                const char *msg;
                bool is_err = ('\0' != s_err_text[0] || 0 != s_err_code);

                s_state = is_err ? GW_ERROR : GW_DONE;
                if (is_err) {
                    s_result = GW_RES_NONE;
                    msg = ('\0' != s_err_text[0]) ? s_err_text : "网关出错";
                    ui_notify_post(UI_NOTIFY_GW_ERROR, msg, -1);
                } else {
                    msg = __gw_done_text(s_result);
                    ui_notify_post(UI_NOTIFY_GW_DONE, msg, (int)s_result);
                }
            }
        }
        /* 队列已空闲（无在途任务）：到点就自动 ping 一次。自动 ping 不置
         * BUSY、不写快照、不发事件，与 UI 的收尾逻辑完全解耦 */
        if (s_auto_ping_on && !s_job_pending && gw_ping_backoff_allowed(&s_ping_bo, __now_ms())) {
            __auto_ping_once();
        }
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
        tal_mutex_release(s_lock);
        s_lock = NULL;
        return false;
    }

    memset(&thrd_cfg, 0, sizeof(thrd_cfg));
    thrd_cfg.stackDepth = GW_THREAD_STACK;
    thrd_cfg.priority = THREAD_PRIO_2;
    thrd_cfg.thrdname = "gw_cli";
    thrd_cfg.psram_mode = 1;

    if (OPRT_OK != tal_thread_create_and_start(&s_thrd, NULL, NULL, __gw_thread, NULL, &thrd_cfg)) {
        PR_ERR("gw thread create failed");
        tal_mutex_release(s_lock);
        tal_mutex_release(s_sem);
        s_lock = NULL;
        s_sem = NULL;
        return false;
    }

    s_thread_ok = true;
    s_inited = true;
    PR_NOTICE("gw client ready");
    return true;
}

/* ---------- 提交接口 ---------- */

/* 入队前置：忙检查 + 置任务类型/gen/BUSY（参数由调用方在 post 前填好）。
 * 返回 0 表示已置位、调用方应填 s_job_* 后调 __gw_post()；<0 表示拒绝。
 * 拆分原因：信号量 post 后工作线程可能立刻消费，故参数写入必须先于 post
 * （单提交线程=LVGL，写侧无锁；与 weather_client 的 force 标志同惯例）。 */
static int __begin(gw_task_type_t t)
{
    if (GW_BUSY == s_state) {
        return -1;
    }
    if (!__ensure_inited() || !s_thread_ok) {
        return -2;
    }
    s_job_type = t;
    s_gen++;
    s_job_gen = s_gen; /* 任务代数：TTS/IME/ASR 结果落快照时以此为过滤键
                        * （缺失则 s_job_gen 恒 0，UI 的 gen≥1 永远取不到结果，
                        * 17_复核 §3.2 / 契约 §9） */
    s_type = t;
    s_state = GW_BUSY;
    s_err_code = 0;
    s_err_text[0] = '\0';
    return 0;
}

/* post：填完参数后唤醒工作线程（gen 回填调用方，供快照过滤） */
static uint32_t __gw_post(void)
{
    s_job_pending = true; /* 先置位再 post：工作线程醒来必能看到 */
    tal_semaphore_post(s_sem);
    return s_gen;
}

int gw_ping(void)
{
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];

    if (0 != gw_cfg_load(host, sizeof(host), token, sizeof(token))) {
        return -2;
    }
    if (0 != __begin(GW_TASK_PING)) {
        return -1;
    }
    (void)__gw_post();
    return 0;
}

int gw_tts(const char *text, uint32_t *gen)
{
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];

    if (NULL == text || '\0' == text[0]) {
        return -1;
    }
    /* 板子侧硬约束：>60 字节直接拒绝（本批不做分段请求，见设计 §6） */
    if (strlen(text) > GW_TTS_TEXT_MAX) {
        return -1;
    }
    if (0 != gw_cfg_load(host, sizeof(host), token, sizeof(token))) {
        return -2;
    }
    if (0 != __begin(GW_TASK_TTS)) {
        return -1;
    }
    snprintf(s_job_text, sizeof(s_job_text), "%s", text);
    if (NULL != gen) {
        *gen = __gw_post();
    } else {
        (void)__gw_post();
    }
    return 0;
}

int gw_asr(const uint8_t *wav, size_t len, uint32_t *gen)
{
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];
    uint8_t *copy = NULL;

    if (NULL == wav || 0 == len || len > GW_ASR_WAV_MAX) {
        return -1;
    }
    if (0 != gw_cfg_load(host, sizeof(host), token, sizeof(token))) {
        return -2;
    }
    /* 提交即拷贝：调用方（ui_memo）post 后立刻释放自己的 WAV 缓冲，本模块
     * 持有独立 PSRAM 副本，工作线程消费前有效（契约 §3；修 UAF，18_复核
     * §3.3）。先分配拷贝再 __begin，避免分配失败时污染任务状态。 */
    copy = (uint8_t *)tal_psram_malloc(len);
    if (NULL == copy) {
        return -1;
    }
    memcpy(copy, wav, len);
    if (0 != __begin(GW_TASK_ASR)) {
        tal_psram_free(copy);
        return -1;
    }
    s_job_wav = copy;
    s_job_wav_len = len;
    if (NULL != gen) {
        *gen = __gw_post();
    } else {
        (void)__gw_post();
    }
    return 0;
}

int gw_ime_page(const char *py, const char *const *ctx, int ctx_n, int page, uint32_t *gen)
{
    char host[GW_HOST_MAX + 1];
    char token[GW_TOKEN_MAX + 1];
    char clean[GW_IME_PY_MAX + 1];
    size_t o = 0;
    size_t i = 0;

    if (NULL == py) {
        return -1;
    }
    /* 拼音串白名单：只收 a-z（服务端同口径），超长截断 */
    for (i = 0; py[i] != '\0' && o < sizeof(clean) - 1; i++) {
        char ch = py[i];

        if (ch >= 'a' && ch <= 'z') {
            clean[o++] = ch;
        }
    }
    clean[o] = '\0';
    if (page < 0) {
        page = 0;
    }
    if (0 != gw_cfg_load(host, sizeof(host), token, sizeof(token))) {
        return -2;
    }
    if (0 != __begin(GW_TASK_IME)) {
        return -1;
    }
    snprintf(s_job_text, sizeof(s_job_text), "%s", clean);
    s_job_page = page;
    if (NULL != ctx && ctx_n > 0) {
        int n = (ctx_n > GW_IME_CTX_MAX) ? GW_IME_CTX_MAX : ctx_n;
        int k = 0;

        s_job_ctx_n = 0;
        for (k = 0; k < n; k++) {
            if (NULL != ctx[k]) {
                (void)ime_utf8_copy(s_job_ctx[s_job_ctx_n], GW_IME_WORD_MAX, ctx[k]);
                if ('\0' != s_job_ctx[s_job_ctx_n][0]) {
                    s_job_ctx_n++;
                }
            }
        }
    } else {
        s_job_ctx_n = 0;
    }
    {
        uint32_t g = __gw_post();

        if (NULL != gen) {
            *gen = g;
        }
    }
    return 0;
}

int gw_ime(const char *py, const char *const *ctx, int ctx_n)
{
    return gw_ime_page(py, ctx, ctx_n, 0, NULL);
}

bool gw_ime_enabled(void)
{
    if (s_ime_cn < 0) {
        uint8_t *val = NULL;
        size_t len = 0;

        s_ime_cn = 0; /* 默认关：没配网关时打开只会得到失败 */
        if (OPRT_OK == tal_kv_get(GW_KV_IME, &val, &len) && NULL != val && len > 0) {
            s_ime_cn = (0 != val[0] && '0' != val[0]) ? 1 : 0;
        }
        if (NULL != val) {
            tal_kv_free(val);
        }
    }
    return (1 == s_ime_cn);
}

int gw_ime_set_enabled(bool on)
{
    const char *v = on ? "1" : "0";
    int rt = tal_kv_set(GW_KV_IME, (const uint8_t *)v, 1);

    if (OPRT_OK == rt) {
        s_ime_cn = on ? 1 : 0;
    }
    return rt;
}

/* ---------- 快照 API ---------- */

void gw_ack(void)
{
    if (GW_DONE == s_state || GW_ERROR == s_state) {
        s_state = GW_IDLE;
    }
}

bool gw_tts_pcm_take(uint8_t **buf, size_t *len, uint32_t gen)
{
    bool got = false;

    if (NULL == buf || NULL == len) {
        return false;
    }
    *buf = NULL;
    *len = 0;
    if (NULL == s_lock) {
        return false;
    }
    tal_mutex_lock(s_lock);
    if (NULL != s_tts_buf && s_tts_gen == gen) {
        *buf = s_tts_buf;
        *len = s_tts_len;
        s_tts_buf = NULL; /* 移交所有权，防重复消费 */
        got = true;
    }
    tal_mutex_unlock(s_lock);
    return got;
}

bool gw_asr_text(char *out, size_t cap, uint32_t gen)
{
    bool got = false;

    if (NULL == out || 0 == cap) {
        return false;
    }
    out[0] = '\0';
    if (NULL == s_lock) {
        return false;
    }
    tal_mutex_lock(s_lock);
    if (s_asr_gen == gen) {
        snprintf(out, cap, "%s", s_asr_text);
        got = true;
    }
    tal_mutex_unlock(s_lock);
    return got;
}

bool gw_ime_cands(char out[][GW_IME_WORD_MAX], int max, char *partial, size_t pcap,
                  bool *more, uint32_t gen)
{
    bool got = false;
    int cpyn = 0;

    if (NULL == out || max <= 0) {
        return false;
    }
    if (NULL != partial && pcap > 0) {
        partial[0] = '\0';
    }
    if (NULL != more) {
        *more = false;
    }
    if (NULL == s_lock) {
        return false;
    }
    tal_mutex_lock(s_lock);
    if (s_ime_gen == gen) {
        cpyn = s_ime_cand_n;
        if (cpyn > max) {
            cpyn = max;
        }
        {
            int i = 0;

            for (i = 0; i < cpyn; i++) {
                snprintf(out[i], GW_IME_WORD_MAX, "%s", s_ime_cands[i]);
            }
        }
        if (NULL != partial && pcap > 0) {
            snprintf(partial, pcap, "%s", s_ime_partial);
        }
        if (NULL != more) {
            *more = s_ime_more;
        }
        got = true;
    }
    tal_mutex_unlock(s_lock);
    return got;
}

void gw_status(gw_status_t *out)
{
    if (NULL == out) {
        return;
    }
    if (NULL == s_lock) {
        memset(out, 0, sizeof(*out));
        out->state = s_state;
        out->type = s_type;
        return;
    }
    tal_mutex_lock(s_lock);
    out->state = s_state;
    out->type = s_type;
    out->result = s_result;
    out->err_code = s_err_code;
    out->elapsed_ms = s_elapsed_ms;
    snprintf(out->err_text, sizeof(out->err_text), "%s", s_err_text);
    tal_mutex_unlock(s_lock);
}

bool gw_available(void)
{
    uint32_t now = __now_ms();
    uint32_t last = s_last_ok_ms;

    /* 无符号差值：now 回绕时仍正确；≤10min 视为可用（设计 §5.1） */
    return (0 != last) && ((now - last) <= GW_AVAIL_MS);
}

void gw_client_init(void)
{
    (void)__ensure_inited();
    /* 开机自动 ping：配置（gw_host/gw_token）已有则无需用户再点"测连"。
     * kick 只置位+唤醒，工作线程醒来后按 gw_configured() 决定发不发 */
    gw_auto_ping_kick();
}

/* ---------- 自动 ping ---------- */

void gw_auto_ping_kick(void)
{
    if (!__ensure_inited() || !s_thread_ok) {
        return;
    }
    s_auto_ping_on = true;
    s_auto_ping_kicked = true; /* 工作线程看到后复位退避并立即探一次 */
    tal_semaphore_post(s_sem); /* 唤醒定时等待（此时无任务，工作线程不会误跑任务） */
}

void gw_client_stop(void)
{
    s_quit = true;
}
