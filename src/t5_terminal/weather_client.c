/**
 * @file weather_client.c
 * @brief 天气时钟数据客户端：SNTP 对时 + Open-Meteo HTTPS 拉取（TOFU 指纹固定）
 *
 * 结构对齐 llm_client.c（自建 HTTP + 树内 mbedtls + TOFU），差异点：
 * - 只做 GET，无 SSE 流；响应一次性读完再交给 cJSON。
 * - 常驻线程自带节奏（等网 -> 对时 -> 拉天气 -> 分片睡），不靠外部信号量驱动。
 * - 线程函数 while(1) 永不 return：本 SDK 的 tal_thread 在线程函数返回后需要
 *   外部 tal_thread_delete 才会回收，提前 return 会留下僵尸任务（项目 run3 教训，
 *   见 fs_app.c __fs_watch_thread 注释）。"退出"只是停干活，线程本体常驻空转。
 */

#include "weather_client.h"

#include "tal_api.h"
#include "tal_kv.h"
#include "tal_time_service.h"
#include "net_app.h"
#include "tls_lock.h" /* 跨模块 TLS 握手串行化锁（与 llm_client 共用） */

#include "cJSON.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/debug.h"
#include "mbedtls/entropy.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/sha256.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h> /* strncasecmp（逐头行匹配 Transfer-Encoding 用，同 llm_client） */

#define WEATHER_HOST     "api.open-meteo.com"
#define WEATHER_NTP_HOST "ntp.aliyun.com"
#define WEATHER_NTP_PORT 123

/* 天气接口路径（无 key）。经纬度运行时拼进 path，参数顺序固定 */
#define WEATHER_PATH_FMT \
    "/v1/forecast?latitude=%s&longitude=%s" \
    "&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m" \
    "&daily=temperature_2m_max,temperature_2m_min,weather_code" \
    "&timezone=auto&forecast_days=3"

#define WEATHER_CONNECT_TIMEOUT_MS 12000
#define WEATHER_READ_TIMEOUT_MS    8000
#define WEATHER_TOTAL_TIMEOUT_MS   20000
#define WEATHER_THREAD_STACK       (1024 * 8) /* 与 llm_client 相同：PSRAM 栈跑 mbedtls 握手已验证 */

#define WEATHER_BODY_CAP (8 * 1024) /* Open-Meteo 3 天参数响应 < 2KB，8KB 富余 */
#define WEATHER_PATH_MAX 256

#define WEATHER_REFRESH_OK_MS   (30U * 60U * 1000U) /* 上次成功后的例行刷新间隔 */
#define WEATHER_RETRY_FAIL_MS   (60U * 1000U)       /* 上次失败（有无旧数据同此）60s 退避重试 */
#define WEATHER_SNTP_OK_MS      (6U * 3600U * 1000U)/* 对时成功后 6 小时重对 */
#define WEATHER_SNTP_RETRY_MS   (60U * 1000U)       /* 对时失败 1 分钟重试 */

#define WEATHER_NTP_1900_1970 2208988800U /* NTP 秒（1900 起）到 Unix 秒（1970 起）的差 */
#define WEATHER_EPOCH_MIN     1700000000U /* 2023-11：小于它的 NTP 秒视为脏数据 */

/* ---------- 连接与 TLS 状态 ---------- */

typedef struct {
    int fd;
    bool chunked;
    uint32_t chunk_left;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
} WEATHER_CONN_T;

/* ---------- 模块状态 ---------- */

static WEATHER_DATA_T s_data;             /* 唯一数据副本，读写都持 s_lock */
static volatile uint32_t s_seq = 0;       /* 数据代数号：成功刷新 +1，UI 据此重绘 */

static MUTEX_HANDLE s_lock = NULL;        /* 保护 s_data */
static MUTEX_HANDLE s_work_lock = NULL;   /* 串行化 fetch/sntp（线程与自测探针互斥） */

static volatile bool s_quit = false;      /* 退出标志：置位后线程只空转不干活 */
static volatile bool s_force = false;     /* 外部请求尽快刷一次 */
static bool s_inited = false;
static bool s_thread_ok = false;
static THREAD_HANDLE s_thrd = NULL; /* tal_thread_create 不接受 NULL handle（返回
                                     * OPRT_INVALID_PARM）——v0.11 真机首次暴露 */

static bool s_time_ok = false;            /* SNTP 对过时（失败后仍为真：旧对时结果继续可用） */
static uint32_t s_sntp_last_try_ms = 0;
static bool s_sntp_ok_last = false;       /* 最近一次对时尝试结果：重对失败走 60s 分支而非再等 6h */
static uint32_t s_fetch_last_try_ms = 0;
static bool s_fetch_ok_last = false;      /* 最近一次拉取结果：失败退避 60s（无论有无旧数据），成功 30min */

static bool s_tried_fetch = false;        /* 开机以来是否发起过拉取（控制首刷退避） */
static bool s_net_seen = false;           /* Wi-Fi 是否在线过（状态行显示用） */

/* TLS 指纹（TOFU），语义同 llm_client 的 llm_pin */
static char s_pin_hex[80];
static bool s_pin_mismatch = false;

/* mbedTLS 运行环境，只在工作线程里初始化一次 */
static mbedtls_entropy_context s_entropy;
static mbedtls_ctr_drbg_context s_drbg;
static bool s_rng_ok = false;

/* 哑 CA 链（永不 parse 任何证书）。why 必须存在：mbedtls 3.1.0 的
 * ssl_parse_certificate_verify（library/ssl_tls.c）在 authmode==VERIFY_REQUIRED
 * 且 conf->ca_chain==NULL 时无条件返回 MBEDTLS_ERR_SSL_CA_CHAIN_REQUIRED
 * （-0x7680，注意它不是 fatal alert，-0x7780 才是）——本模块信任判断完全由
 * __verify_cb 的 TOFU 指纹承担，链上 flags 由回调清空后 x509 验证返回 0，
 * 该检查却仍以"没有 CA 链"报错，此前所有握手（2048/4096/16K 缓冲）都倒在这
 * 一行。挂一个空链仅满足引擎的前置检查：空链构建结果为 NOT_TRUSTED，
 * __verify_cb 清 flags 后整体返回 0，行为与原 TOFU 语义一致 */
static mbedtls_x509_crt s_dummy_ca;

/* ---------- 小工具 ---------- */

static uint32_t __now_ms(void)
{
    return (uint32_t)tal_system_get_millisecond();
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

/* 浮点四舍五入取整（负数也要靠近绝对值大的方向，(int) 是向零截断） */
static int __round_f(double v)
{
    return (int)((v >= 0.0) ? (v + 0.5) : (v - 0.5));
}

/* 经纬度文本校验，等价 ^[+-]?[0-9.]{1,15}$（手写逐字符，不引 regex 库）。
 * why：KV 里的坐标会 snprintf 直接拼进请求 path，放任任意字符等于允许
 * 伪造查询参数（改接口行为/注入额外字段），必须白名单字符集。
 * 符号 1 + 数字/点 15 + '\0' = 17 字节，远小于调用方 24B 缓冲 */
static bool __coord_ok(const char *s)
{
    size_t n = 0;
    size_t i = 0;

    if (NULL == s) {
        return false;
    }
    if ('+' == s[0] || '-' == s[0]) {
        i = 1;
    }
    for (; '\0' != s[i]; i++) {
        char ch = s[i];

        if ((ch < '0' || ch > '9') && '.' != ch) {
            return false;
        }
        n++;
    }

    return (n >= 1 && n <= 15);
}

/* ---------- 天气代码 -> 中文描述 ---------- */

/**
 * WMO weather code 官方含义 -> 简短中文。字表全部取自 GB2312 一级常用字
 * （lv_font_cjk_16 的覆盖范围），生僻字（如"霾"是二级字）一律不用。
 */
static const char *__code_desc(int code)
{
    switch (code) {
    case 0:
        return "晴";
    case 1:
        return "大部晴朗";
    case 2:
        return "局部多云";
    case 3:
        return "阴";
    case 45:
    case 48:
        return "雾";
    case 51:
    case 53:
        return "毛毛雨";
    case 55:
        return "浓毛毛雨";
    case 56:
    case 57:
        return "冻毛毛雨";
    case 61:
        return "小雨";
    case 63:
        return "中雨";
    case 65:
        return "大雨";
    case 66:
    case 67:
        return "冻雨";
    case 71:
        return "小雪";
    case 73:
        return "中雪";
    case 75:
        return "大雪";
    case 77:
        return "雪粒";
    case 80:
        return "小阵雨";
    case 81:
        return "阵雨";
    case 82:
        return "强阵雨";
    case 85:
        return "小阵雪";
    case 86:
        return "阵雪";
    case 95:
        return "雷阵雨";
    case 96:
    case 99:
        return "雷雨冰雹";
    default:
        return "未知";
    }
}

/* 波 2b：给 UI 的 3 天简报现象文字（复用内部映射表，字表同源零新增字） */
const char *weather_code_desc(int code)
{
    return __code_desc(code);
}

/* ---------- 人话建议（床头闭环：出门一句话） ---------- */

/**
 * WMO code + 当前温度 -> 一句行动建议（完整句，UI 直显；空串=温和天气不出行）。
 * 优先级：雨雪（出门动作明确）> 温度分档兜底。字表全部 GB2312 一级常用字 +
 * 全角逗号（lv_font_cjk_16 标点集内），与 __code_desc 同源核对（font_audit）。
 */
const char *weather_daily_advice(int code, int temp)
{
    if (code >= 95) {
        return "今天有雷雨，记得带伞";
    }
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) {
        return "今天有雨，记得带伞";
    }
    if ((code >= 71 && code <= 77) || 85 == code || 86 == code) {
        return "今天有雪，路滑慢行";
    }
    if (temp < 0) {
        return "今天零下，注意防寒";
    }
    if (temp < 10) {
        return "今天较凉，加件外套";
    }
    if (temp > 28) {
        return "今天较热，注意防暑";
    }
    return "";
}

/* ---------- SNTP 对时（自写，UDP 123，一次一来回） ---------- */

/**
 * @brief 发一次 NTP 请求并对时。成功返回 0 并把系统时间设为 UTC epoch。
 *
 * 只取服务器 Transmit Timestamp（包偏移 40..43），不做往返延迟补偿：
 * 对"分钟级显示"的时钟页，几十毫秒的网络延迟无关紧要，换来代码最短。
 * 防伪造包：响应必须来自目标服务器:123（源校验），且 originate（24..31）
 * 回带请求 transmit（40..47）——未对时时系统时刻不可信，nonce 只用于
 * 回带一致性校验，不参与对时结果（取舍见函数内注释）。
 */
static int __sntp_once(char *note, int note_len)
{
    uint8_t pkt[48];
    uint32_t nonce = 0; /* 请求 transmit 秒（NTP 纪元），响应 originate 应回带 */
    TUYA_IP_ADDR_T addr;
    TUYA_IP_ADDR_T peer_addr;
    uint16_t peer_port;
    int fd = -1;
    int n = 0;
    uint32_t sec = 0;
    TIME_T epoch = 0;
    int rt = -1;

    snprintf(note, note_len, "对时中");

    if (OPRT_OK != tal_net_gethostbyname(WEATHER_NTP_HOST, &addr)) {
        snprintf(note, note_len, "对时失败(域名)");
        return -1;
    }

    fd = tal_net_socket_create(PROTOCOL_UDP);
    if (fd < 0) {
        snprintf(note, note_len, "对时失败(socket)");
        return -1;
    }
    /* 超时选项设失败就直接放弃：没有 SO_RCVTIMEO 的 recvfrom 可能永久阻塞工作线程 */
    if (OPRT_OK != tal_net_set_timeout(fd, 5000, TRANS_RECV) ||
        OPRT_OK != tal_net_set_timeout(fd, 5000, TRANS_SEND)) {
        snprintf(note, note_len, "对时失败(选项)");
        goto __out;
    }

    /* LI=0, VN=3, Mode=3(client) => 0x1B，其余全 0 */
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x1B;
    /* Transmit Timestamp（40..47）：当前系统时刻换算 NTP 纪元当 nonce。
     * 未对时时该值可能错得离谱也没关系——RFC 4330 要求服务器把请求 transmit
     * 原样回填进响应 originate，我们只拿它做一致性校验（丢弃过期/重放/拼凑包） */
    nonce = (uint32_t)tal_time_get_posix() + WEATHER_NTP_1900_1970;
    pkt[40] = (uint8_t)(nonce >> 24);
    pkt[41] = (uint8_t)(nonce >> 16);
    pkt[42] = (uint8_t)(nonce >> 8);
    pkt[43] = (uint8_t)nonce; /* 小数部分（44..47）保持 0 */

    if ((int)sizeof(pkt) != (int)tal_net_send_to(fd, pkt, sizeof(pkt), addr, WEATHER_NTP_PORT)) {
        snprintf(note, note_len, "对时失败(发送)");
        goto __out;
    }

    n = (int)tal_net_recvfrom(fd, pkt, sizeof(pkt), &peer_addr, &peer_port);
    if (n < (int)sizeof(pkt)) {
        snprintf(note, note_len, "对时失败(超时)");
        goto __out;
    }

    /* 源校验：IPv4 地址必须等于请求目标且源端口 123，防无关 UDP 包混入。
     * 取舍说明：时戳回带 + 源地址双校验已能挡住伪造/重放；不做往返延迟
     * 补偿与 stratum 检查（分钟级显示用不上）。
     * TUYA_IP_ADDR_T 在本工程 IPv6 关闭时就是 uint32_t（tuya_cloud_types.h），
     * 直接整型比较；勿用 TUYA_IP_ADDR_GET_IP4——它只在未启用的 P2P 组件头里 */
    if (peer_addr != addr || WEATHER_NTP_PORT != peer_port) {
        snprintf(note, note_len, "对时失败(来源)");
        goto __out;
    }
    /* 回带校验：originate（24..31）== 请求 transmit（秒相等 + 小数全 0）。
     * 若真机遇到不回带 originate 的非标服务器（主流 NTP 如 ntp.aliyun.com
     * 都按 RFC 4330 回带），这里会报"不匹配"，届时退化为仅源地址校验 */
    if ((((uint32_t)pkt[24] << 24) | ((uint32_t)pkt[25] << 16) | ((uint32_t)pkt[26] << 8) |
         (uint32_t)pkt[27]) != nonce ||
        (0 != pkt[28] || 0 != pkt[29] || 0 != pkt[30] || 0 != pkt[31])) {
        snprintf(note, note_len, "对时失败(不匹配)");
        goto __out;
    }

    /* Transmit Timestamp 秒部分，大端，在 40..43 */
    sec = ((uint32_t)pkt[40] << 24) | ((uint32_t)pkt[41] << 16) |
          ((uint32_t)pkt[42] << 8) | (uint32_t)pkt[43];
    if (sec < WEATHER_NTP_1900_1970) {
        snprintf(note, note_len, "对时失败(脏数据)");
        goto __out;
    }
    epoch = (TIME_T)(sec - WEATHER_NTP_1900_1970);
    if (epoch < (TIME_T)WEATHER_EPOCH_MIN) {
        snprintf(note, note_len, "对时失败(时间异常)");
        goto __out;
    }

    /* 写系统时间：来源参数 0（外部源），此后 tal_time_get_posix 可用 */
    if (OPRT_OK != tal_time_set_posix(epoch, 0)) {
        snprintf(note, note_len, "对时失败(设置)");
        goto __out;
    }

    s_time_ok = true;
    PR_NOTICE("weather sntp: %u (utc)", (unsigned)epoch);
    note[0] = '\0'; /* 约定：成功清空 note，调用方以空串判定成功 */
    rt = 0;

__out:
    if (fd >= 0) {
        (void)tal_net_close(fd);
    }
    return rt;
}

/* ---------- TLS（TOFU），与 llm_client.c 同构 ---------- */

static int __bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    WEATHER_CONN_T *c = (WEATHER_CONN_T *)ctx;
    int n = tal_net_send(c->fd, (const void *)buf, (uint32_t)len);

    return (n < 0) ? MBEDTLS_ERR_NET_SEND_FAILED : n;
}

static int __bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    WEATHER_CONN_T *c = (WEATHER_CONN_T *)ctx;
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

/* mbedtls 内部调试输出（threshold 3）：直接透传到日志，仅握手期产生几十行。
 * debug.h 在 MBEDTLS_DEBUG_C（ENABLE_MBEDTLS_DEBUG=1，tuya_kconfig.h:215 经
 * tuya_tls_config.h 合成生效）下才有函数声明，勿删 include */
static void __mbedtls_dbg(void *ctx, int level, const char *file, int line, const char *str)
{
    (void)ctx;
    (void)level;
    PR_DEBUG_RAW("%s:%04d: %s", file, line, str);
}

/**
 * @brief TOFU 证书校验：首次记录指纹（KV weather_pin），之后只接受同一指纹
 *
 * 与 llm_client 相同的安全模型：不做 CA 链校验（设备无根证书包），
 * 等价于 SSH 的 known_hosts。open-meteo 换证书后需调 weather_forget_pin()。
 */
static int __verify_cb(void *data, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
    char hex[65];

    (void)data;
    *flags = 0; /* 清掉链校验失败位，信任判断只靠指纹 */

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
        PR_ERR("weather tls: fingerprint mismatch, handshake rejected");
        return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
    }

    /* 首次：记录指纹到 KV（固定 host，不再存 host 前缀） */
    snprintf(s_pin_hex, sizeof(s_pin_hex), "%s", hex);
    {
        (void)tal_kv_set(WEATHER_KV_PIN, (const uint8_t *)hex, strlen(hex));
    }
    PR_NOTICE("weather tls: pinned new certificate %.16s", hex);

    return 0;
}

static void __pin_load(void)
{
    char val[80];

    s_pin_hex[0] = '\0';
    s_pin_mismatch = false;

    if (!__kv_str(WEATHER_KV_PIN, val, sizeof(val))) {
        return;
    }
    /* 只存 64 位十六进制指纹；长度不符视为脏数据按未设置处理 */
    if (64 == strlen(val)) {
        snprintf(s_pin_hex, sizeof(s_pin_hex), "%s", val);
    }
}

static bool __tls_handshake(WEATHER_CONN_T *c, uint32_t deadline)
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
    mbedtls_ssl_conf_dbg(&c->conf, __mbedtls_dbg, NULL);
    mbedtls_debug_set_threshold(3); /* 仅握手期输出，例行刷新 30min 一次可忽略 */

    if (0 != mbedtls_ssl_setup(&c->ssl, &c->conf)) {
        return false;
    }
    mbedtls_ssl_set_hostname(&c->ssl, WEATHER_HOST);
    mbedtls_ssl_set_bio(&c->ssl, c, __bio_send, __bio_recv, NULL);

    /* 跨模块握手串行化：mbedtls 全局 RNG/entropy 与 SSL context 非并发安全，
     * 与 llm_client 的握手共用 tls_lock。只锁本段（conf 已设置完、即将进入
     * mbedtls_ssl_handshake），握手结束即释放——后续读写各用独立 connection
     * context，不共享，无需持锁。锁失败（极端 boot 兜底）降级为不加锁直接握手，
     * 与原行为一致，不阻断天气拉取 */
    bool locked = (OPRT_OK == tls_handshake_lock());

    for (;;) {
        if (s_quit) {
            if (locked) {
                tls_handshake_unlock();
            }
            return false;
        }
        if ((int32_t)(deadline - __now_ms()) <= 0) {
            PR_ERR("weather tls: handshake timeout");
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
        PR_ERR("weather tls: handshake failed: -0x%04x", (unsigned)(-rt));
        if (locked) {
            tls_handshake_unlock();
        }
        return false;
    }
}

/* ---------- 读 ---------- */

/* 返回 >0 数据，0 EOF，-1 连接错误，-3 超时 */
static int __net_read(WEATHER_CONN_T *c, char *buf, int len, uint32_t deadline)
{
    for (;;) {
        if (s_quit) {
            return -1;
        }
        if ((int32_t)(deadline - __now_ms()) <= 0) {
            return -3;
        }
        {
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
    }
}

/* 分块编码解码；返回同 __net_read，另：-4 分块格式错误 */
static int __body_read(WEATHER_CONN_T *c, char *buf, int len, uint32_t deadline)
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

static bool __send_all(WEATHER_CONN_T *c, const char *buf, int len, uint32_t deadline)
{
    int sent = 0;

    while (sent < len) {
        if (s_quit || (int32_t)(deadline - __now_ms()) <= 0) {
            return false;
        }
        {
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
        }
    }

    return true;
}

/* 解析响应头：状态码 / chunked（逐字节找 \r\n\r\n，与 llm_client 相同的保守写法） */
static bool __read_headers(WEATHER_CONN_T *c, int *status, uint32_t deadline)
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
        /* 逐头行匹配 Transfer-Encoding（与 llm_client __read_headers 同写法），
         * 替换旧"前 512 字节整体小写搜索"方案——旧法在 TE 头位于前段之外时漏判，
         * chunked 被当长度不明流读会拖满 20s 总超时才靠 EOF 收尾。
         * newlib 没有 strcasestr：命中候选头后只把值段（≤23 字节）手工小写再 strstr，
         * 每行 24B 栈开销比整头小写小，且全头无遗漏 */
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

/* ---------- JSON 解析 ---------- */

/**
 * @brief 解析 Open-Meteo 响应并落库（锁内）
 * @return 0 成功；-1 结构不合预期
 */
static int __apply_json(const char *body)
{
    cJSON *root = NULL;
    cJSON *cur = NULL;
    cJSON *daily = NULL;
    cJSON *off = NULL;
    int rt = -1;
    int daily_n = 0;
    double temp = 0.0;
    double wind = 0.0;
    long hum = 0;
    long code = 0;
    long utc_off = 28800; /* 默认东八区；取不到响应字段时兜底（默认城市即北京） */
    /* 先解析到局部数组，最后锁内一次性落库：snapshot 拷贝时不会读到半新半旧 */
    int dmax[WEATHER_DAILY_MAX];
    int dmin[WEATHER_DAILY_MAX];
    int dcode[WEATHER_DAILY_MAX];

    root = cJSON_Parse(body);
    if (NULL == root) {
        return -1;
    }

    cur = cJSON_GetObjectItem(root, "current");
    daily = cJSON_GetObjectItem(root, "daily");
    off = cJSON_GetObjectItem(root, "utc_offset_seconds");
    if (NULL == cur || NULL == daily) {
        goto __out;
    }
    if (NULL != off && cJSON_IsNumber(off)) {
        utc_off = (long)off->valuedouble;
        /* 时区偏移合理范围 ±14h；出界按兜底值，防服务端异常值打乱时间显示 */
        if (utc_off < -14 * 3600 || utc_off > 14 * 3600) {
            utc_off = 28800;
        }
    }

    {
        cJSON *t = cJSON_GetObjectItem(cur, "temperature_2m");
        cJSON *h = cJSON_GetObjectItem(cur, "relative_humidity_2m");
        cJSON *w = cJSON_GetObjectItem(cur, "weather_code");
        cJSON *ws = cJSON_GetObjectItem(cur, "wind_speed_10m");

        if (NULL == t || NULL == h || NULL == w || NULL == ws ||
            !cJSON_IsNumber(t) || !cJSON_IsNumber(h) || !cJSON_IsNumber(w) ||
            !cJSON_IsNumber(ws)) {
            goto __out;
        }
        temp = t->valuedouble;
        hum = (long)h->valuedouble;
        code = (long)w->valuedouble;
        wind = ws->valuedouble;
    }

    {
        cJSON *tmax = cJSON_GetObjectItem(daily, "temperature_2m_max");
        cJSON *tmin = cJSON_GetObjectItem(daily, "temperature_2m_min");
        cJSON *dcod = cJSON_GetObjectItem(daily, "weather_code");

        if (NULL != tmax && NULL != tmin && NULL != dcod && cJSON_IsArray(tmax) &&
            cJSON_IsArray(tmin) && cJSON_IsArray(dcod)) {
            int na = cJSON_GetArraySize(tmax);
            int nb = cJSON_GetArraySize(tmin);
            int nc = cJSON_GetArraySize(dcod);
            int i = 0;

            daily_n = na;
            if (nb < daily_n) {
                daily_n = nb;
            }
            if (nc < daily_n) {
                daily_n = nc;
            }
            if (daily_n > WEATHER_DAILY_MAX) {
                daily_n = WEATHER_DAILY_MAX;
            }
            for (i = 0; i < daily_n; i++) {
                cJSON *a = cJSON_GetArrayItem(tmax, i);
                cJSON *b = cJSON_GetArrayItem(tmin, i);
                cJSON *d = cJSON_GetArrayItem(dcod, i);

                if (NULL == a || NULL == b || NULL == d || !cJSON_IsNumber(a) ||
                    !cJSON_IsNumber(b) || !cJSON_IsNumber(d)) {
                    daily_n = i; /* 中途缺项按已解析数量算，不整单作废 */
                    break;
                }
                dmax[i] = __round_f(a->valuedouble);
                dmin[i] = __round_f(b->valuedouble);
                dcode[i] = (int)d->valuedouble;
            }
        }
    }

    /* 锁内落库：UI 的 snapshot 与本函数互斥 */
    tal_mutex_lock(s_lock);
    for (int i = 0; i < daily_n; i++) {
        s_data.daily_max[i] = dmax[i];
        s_data.daily_min[i] = dmin[i];
        s_data.daily_code[i] = dcode[i];
    }
    s_data.cur_temp = __round_f(temp);
    s_data.cur_hum = (int)hum;
    s_data.cur_wind = __round_f(wind);
    s_data.cur_code = (int)code;
    snprintf(s_data.cur_desc, sizeof(s_data.cur_desc), "%s", __code_desc((int)code));
    s_data.daily_n = daily_n;
    s_data.utc_off_sec = (int)utc_off;
    s_data.valid = true;
    s_data.fail_note[0] = '\0';
    if (s_time_ok) {
        /* 用 tal_time_get_posix()（系统时刻）记录"此刻"：s_epoch 只在 SNTP 成功
         * 时更新、是对时点而非刷新点，拿它当"上次成功时刻"会把 UI 状态行的
         * "更新 HH:MM" 与超龄判断都钉死在对时时刻（审查项 3） */
        s_data.last_ok = (TIME_T)tal_time_get_posix();
    }
    s_seq++;
    tal_mutex_unlock(s_lock);

    PR_NOTICE("weather ok: %dC %s wind=%dkm hum=%d%% days=%d off=%ds", s_data.cur_temp,
              s_data.cur_desc, s_data.cur_wind, s_data.cur_hum, daily_n, (int)utc_off);
    rt = 0;

__out:
    cJSON_Delete(root);
    return rt;
}

/* ---------- 一次 HTTPS GET ---------- */

/**
 * @brief 拉一次天气。任何一步失败只记 note 不重试（重试节奏由外层退避控制），
 *        成功过的旧数据保留在 s_data，UI 一直有东西可显示。
 */
static void __fetch_once(char *note, int note_len)
{
    WEATHER_CONN_T c;
    TUYA_IP_ADDR_T addr;
    char *body = NULL;
    char path[WEATHER_PATH_MAX];
    char lat[24];
    char lon[24];
    char req[512];
    bool tls_up = false; /* 只有握手成功过才允许 close_notify（连接没建立时发关包无意义）。
                          * ssl_free/config_free 不用它门控，见 __cleanup 注释 */
    int status = 0;
    int bn = 0;
    uint32_t deadline = 0;
    uint32_t total_deadline = 0;
    bool got = false;

    memset(&c, 0, sizeof(c));
    c.fd = -1;

    /* KV 值不合法（缺失/含非法字符/超长）一律回退默认坐标，防脏数据进 URL */
    if (!__kv_str(WEATHER_KV_LAT, lat, sizeof(lat)) || !__coord_ok(lat)) {
        snprintf(lat, sizeof(lat), "%.4f", (double)WEATHER_DEFAULT_LAT);
    }
    if (!__kv_str(WEATHER_KV_LON, lon, sizeof(lon)) || !__coord_ok(lon)) {
        snprintf(lon, sizeof(lon), "%.4f", (double)WEATHER_DEFAULT_LON);
    }
    snprintf(path, sizeof(path), WEATHER_PATH_FMT, lat, lon);

    body = (char *)tal_psram_malloc(WEATHER_BODY_CAP);
    if (NULL == body) {
        /* PSRAM 不足时降级：不放内部堆硬撑（内部堆只剩 ~158KB，TLS 握手要留余量），
         * 直接本轮放弃，UI 继续显示旧数据 */
        snprintf(note, note_len, "内存不足");
        PR_ERR("weather: body psram alloc failed");
        return;
    }

    __pin_load();

    if (!s_rng_ok) {
        mbedtls_entropy_init(&s_entropy);
        mbedtls_ctr_drbg_init(&s_drbg);
        if (0 != mbedtls_ctr_drbg_seed(&s_drbg, mbedtls_entropy_func, &s_entropy, NULL, 0)) {
            snprintf(note, note_len, "随机源失败");
            goto __cleanup;
        }
        mbedtls_x509_crt_init(&s_dummy_ca); /* 哑 CA 链：见其声明处注释 */
        s_rng_ok = true;
    }

    if (OPRT_OK != tal_net_gethostbyname(WEATHER_HOST, &addr)) {
        snprintf(note, note_len, "域名解析失败");
        goto __cleanup;
    }

    c.fd = tal_net_socket_create(PROTOCOL_TCP);
    if (c.fd < 0) {
        snprintf(note, note_len, "socket 创建失败");
        goto __cleanup;
    }
    (void)tal_net_set_timeout(c.fd, WEATHER_READ_TIMEOUT_MS, TRANS_RECV);
    (void)tal_net_set_timeout(c.fd, 5000, TRANS_SEND);

    deadline = __now_ms() + WEATHER_CONNECT_TIMEOUT_MS;
    if (0 != tal_net_connect(c.fd, addr, 443)) {
        snprintf(note, note_len, "连接失败");
        goto __cleanup;
    }

    if (!__tls_handshake(&c, deadline)) {
        if (s_pin_mismatch) {
            snprintf(note, note_len, "证书指纹不符");
        } else if (s_quit) {
            snprintf(note, note_len, "已取消");
        } else {
            snprintf(note, note_len, "TLS 握手失败");
        }
        goto __cleanup;
    }
    tls_up = true;

    /* HTTP/1.1 + Connection: close：读完 body 服务器会关连接，EOF 即完成 */
    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: t5-weather/0.1\r\n"
             "Accept: application/json\r\nConnection: close\r\n\r\n",
             path, WEATHER_HOST);
    if (!__send_all(&c, req, (int)strlen(req), deadline)) {
        snprintf(note, note_len, "发送失败");
        goto __cleanup;
    }

    if (!__read_headers(&c, &status, deadline)) {
        snprintf(note, note_len, "响应头失败");
        goto __cleanup;
    }
    if (200 != status) {
        snprintf(note, note_len, "HTTP %d", status);
        PR_ERR("weather: http status %d", status);
        goto __cleanup;
    }

    /* 读 body：正常 <2KB；Connection: close 保证 EOF，20s 总超时兜底 */
    total_deadline = __now_ms() + WEATHER_TOTAL_TIMEOUT_MS;
    while (bn < WEATHER_BODY_CAP - 1) {
        int r = __body_read(&c, body + bn, WEATHER_BODY_CAP - 1 - bn, total_deadline);

        if (0 == r) {
            got = true;
            break;
        }
        if (r < 0) {
            /* 超时但已有部分数据也尝试解析（尽力而为）；纯错误则放弃 */
            if (-3 == r && bn > 0) {
                got = true;
            }
            break;
        }
        bn += r;
    }
    if (!got || 0 == bn) {
        snprintf(note, note_len, "响应为空");
        goto __cleanup;
    }
    body[bn] = '\0';

    if (0 != __apply_json(body)) {
        snprintf(note, note_len, "数据格式异常");
        goto __cleanup;
    }

__cleanup:
    if (NULL != body) {
        tal_psram_free(body);
    }
    if (c.fd >= 0) {
        if (tls_up) {
            (void)mbedtls_ssl_close_notify(&c.ssl);
        }
        (void)tal_net_close(c.fd);
    }
    /* ssl_free/config_free 无条件执行（模式同 llm_client 的 c.tls 门控，但本文件
     * TLS 恒用，门控反而漏）：__tls_handshake 入口必做 ssl_init/config_init，
     * 握手未进入的早期失败路径上上下文已被 memset 清零、成员全 NULL，
     * free 未 setup 的上下文是安全空操作；若按 tls_up 门控，"ssl_setup 成功但
     * 握手失败"的路径会漏掉 ssl_free，泄漏两个 TLS 收发缓冲（各约 10KB 内部堆） */
    mbedtls_ssl_free(&c.ssl);
    mbedtls_ssl_config_free(&c.conf);
    /* 失败也把 last_fail 记上（锁内），状态行能显示"上次成功 + 最近失败"。
     * 时刻取 tal_time_get_posix()（失败发生的此刻），不用 s_epoch（对时点），
     * 语义对齐 last_ok（审查项 3） */
    if (s_lock != NULL) {
        tal_mutex_lock(s_lock);
        if ('\0' != note[0]) {
            snprintf(s_data.fail_note, sizeof(s_data.fail_note), "%s", note);
            if (s_time_ok) {
                s_data.last_fail = (TIME_T)tal_time_get_posix();
            }
        }
        tal_mutex_unlock(s_lock);
    }
}

/* ---------- 工作节奏 ---------- */

/**
 * @brief 单个工作分片：等网 -> 对时 -> 拉天气
 *
 * 节奏由"上次尝试结果"驱动：从未试/失败 -> 60s；成功 -> 6h（对时）/30min（拉取）。
 * 由线程每 500ms 调一次。对时与拉取都持 s_work_lock：自测探针 probe 也在
 * 这把锁上等，保证任何时候最多一个 HTTPS/SNTP 在跑（mbedtls 环境非并发安全）。
 */
static void __work_tick(void)
{
    uint32_t now = __now_ms();
    char note[32];

    /* 没联网就什么都不做；net_app_state() 是只读枚举，线程里轮询安全 */
    if (NET_APP_ONLINE != net_app_state()) {
        if (s_net_seen) {
            s_net_seen = false;
            PR_NOTICE("weather: wifi offline, idle");
        }
        return;
    }
    if (!s_net_seen) {
        s_net_seen = true;
        PR_NOTICE("weather: wifi online, start working");
    }

    if (OPRT_OK != tal_mutex_lock(s_work_lock)) {
        return;
    }

    /* 对时：开机联网后立即试一次；上次失败 60s 重试；上次成功 6h 重对
     * （无符号差值比较，ms 回绕安全）。why 用 s_sntp_ok_last 而非 s_time_ok
     * 控制节奏：6h 后的重对一旦失败，不能等下一个 6h（时钟会漂移 12h+），
     * 要走 60s 分支；s_time_ok 只表示"系统时间对过时"，失败后仍为真 */
    if (0 == s_sntp_last_try_ms ||
        (now - s_sntp_last_try_ms) >=
            (s_sntp_ok_last ? WEATHER_SNTP_OK_MS : WEATHER_SNTP_RETRY_MS)) {
        s_sntp_last_try_ms = now;
        note[0] = '\0';
        if (0 != __sntp_once(note, sizeof(note))) {
            s_sntp_ok_last = false;
            PR_WARN("weather: sntp failed (%s), retry in %us", note,
                    (unsigned)(WEATHER_SNTP_RETRY_MS / 1000));
        } else {
            s_sntp_ok_last = true;
        }
    }

    /* 拉天气：force 插队；首刷立即；上次失败 60s 退避（有无旧数据同此节奏——
     * 失败多为断网/限流，60s 重试代价可接受，最坏 1440 次/天仍远低于免费档
     * 1 万次/天限流）；上次成功 30min 例行刷新 */
    if (s_force || !s_tried_fetch ||
        (now - s_fetch_last_try_ms) >=
            (s_fetch_ok_last ? WEATHER_REFRESH_OK_MS : WEATHER_RETRY_FAIL_MS)) {
        s_force = false;
        s_tried_fetch = true;
        s_fetch_last_try_ms = now;
        note[0] = '\0';
        __fetch_once(note, sizeof(note));
        s_fetch_ok_last = ('\0' == note[0]); /* 约定：成功=空 note */
        if ('\0' != note[0]) {
            PR_WARN("weather: fetch failed (%s), retry in %us", note,
                    (unsigned)(WEATHER_RETRY_FAIL_MS / 1000));
        }
    }

    tal_mutex_unlock(s_work_lock);
}

/* ---------- 线程 ---------- */

/**
 * 线程函数永不 return：tal_thread 线程函数返回后无人调 tal_thread_delete 会留
 * 僵尸任务（项目 run3 泄漏教训）。"退出"只是置 s_quit 让它停止干活，线程本体
 * 常驻 500ms 空转，与 fs_app.c 的巡检线程同一写法。
 */
static void __weather_thread(void *arg)
{
    (void)arg;

    PR_NOTICE("weather thread start");

    while (1) {
        if (!s_quit) {
            __work_tick();
        }
        tal_system_sleep(500);
    }
}

/* ---------- 对外 ---------- */

void weather_client_init(void)
{
    THREAD_CFG_T thrd_cfg;

    if (s_inited) {
        return;
    }
    memset(&s_data, 0, sizeof(s_data));
    s_data.utc_off_sec = 28800; /* 默认东八区，成功刷新后会被响应值覆盖 */

    if (OPRT_OK != tal_mutex_create_init(&s_lock)) {
        PR_ERR("weather: lock create failed");
        return;
    }
    if (OPRT_OK != tal_mutex_create_init(&s_work_lock)) {
        PR_ERR("weather: work lock create failed");
        /* 失败回滚：销毁已建锁并清指针，保证重入 init 不累积泄漏；
         * snapshot/pin 系列接口对 NULL 锁都有判空兜底 */
        tal_mutex_release(s_lock);
        s_lock = NULL;
        return;
    }

    memset(&thrd_cfg, 0, sizeof(thrd_cfg));
    thrd_cfg.stackDepth = WEATHER_THREAD_STACK;
    thrd_cfg.priority = THREAD_PRIO_2;
    thrd_cfg.thrdname = "weather_cli";
    thrd_cfg.psram_mode = 1; /* PSRAM 栈：8KB 不占内部 SRAM（同 llm/selftest 线程写法） */

    if (OPRT_OK != tal_thread_create_and_start(&s_thrd, NULL, NULL, __weather_thread, NULL,
                                               &thrd_cfg)) {
        PR_ERR("weather: thread create failed");
        /* 线程没起来就没有并发方，锁全部回收、指针清空，init 可安全重试 */
        tal_mutex_release(s_work_lock);
        tal_mutex_release(s_lock);
        s_work_lock = NULL;
        s_lock = NULL;
        return;
    }
    s_thread_ok = true;
    s_inited = true;

    PR_NOTICE("weather client ready (lat/lon from kv or default beijing)");
}

void weather_client_stop(void)
{
    s_quit = true;
}

bool weather_client_snapshot(WEATHER_DATA_T *out)
{
    if (NULL == out) {
        return false;
    }
    if (NULL == s_lock) {
        return false;
    }
    tal_mutex_lock(s_lock);
    *out = s_data;
    tal_mutex_unlock(s_lock);

    return true;
}

uint32_t weather_client_seq(void)
{
    return s_seq; /* 32 位读近似原子，UI 只用它判断"变没变"，无需加锁 */
}

bool weather_time_synced(void)
{
    return s_time_ok;
}

TIME_T weather_time_posix(void)
{
    if (!s_time_ok) {
        return 0;
    }
    /* 对时之后系统时间就是准的，直接读系统时间（差值仍是分钟级显示可接受） */
    return tal_time_get_posix();
}

void weather_client_force_refresh(void)
{
    s_force = true;
}

int weather_selftest_probe(char *note, int note_len)
{
    char sn[24]; /* 对时失败原因 */
    char fn[32]; /* 拉天气失败原因 */
    int rt = -1;

    if (NULL == note || note_len <= 0) {
        return -1;
    }
    note[0] = '\0';

    if (!s_inited || !s_thread_ok) {
        snprintf(note, note_len, "未初始化");
        return -1;
    }
    /* 与工作线程互斥：谁拿到锁谁执行，另一方本轮放弃 */
    if (OPRT_OK != tal_mutex_lock(s_work_lock)) {
        snprintf(note, note_len, "锁异常");
        return -1;
    }
    if (NET_APP_ONLINE != net_app_state()) {
        snprintf(note, note_len, "Wi-Fi 未连接");
        tal_mutex_unlock(s_work_lock);
        return -1;
    }

    /* 两步分开记原因：天气成功即使对时失败也算探针通过（判定以数据为准），
     * 同时避免把对时失败误记进 s_data.fail_note（__fetch_once 以 note 非空记失败） */
    sn[0] = '\0';
    fn[0] = '\0';
    __sntp_once(sn, sizeof(sn));
    __fetch_once(fn, sizeof(fn));
    if ('\0' == fn[0]) {
        rt = 0;
        if ('\0' != sn[0]) {
            snprintf(note, note_len, "天气 ok，对时失败(%s)", sn);
        } else {
            snprintf(note, note_len, "ok");
        }
    } else {
        snprintf(note, note_len, "%s", fn);
    }
    tal_mutex_unlock(s_work_lock);

    return rt;
}

/* 下面两个接口给配置页"指纹查看/重置"按钮用（本次 wip 尚未接 UI，见
 * INTEGRATION.md 集成阶段待办）。两处都持 s_work_lock 与工作线程互斥：
 * 工作线程在 __pin_load（fetch 开头重读 KV）/握手 __verify_cb（写 s_pin_hex）
 * 时都在这把锁内。注意：若恰逢一次 fetch 进行中，拿锁最长会阻塞一整次
 * 请求的时间（最坏 ~45s），UI 侧接入时应在空闲时机调用，勿放进 1s 定时器 */
const char *weather_pin_text(void)
{
    const char *p = "";

    /* 返回共享缓冲指针，调用方只读、取到后立即使用，勿长期保存；
     * 锁只保证"取指针"瞬间与写方互斥，锁外读期间的一致性靠调用时机约定 */
    if (NULL != s_work_lock && OPRT_OK == tal_mutex_lock(s_work_lock)) {
        p = ('\0' != s_pin_hex[0]) ? s_pin_hex : "";
        tal_mutex_unlock(s_work_lock);
    }

    return p;
}

void weather_forget_pin(void)
{
    bool locked = (NULL != s_work_lock) && (OPRT_OK == tal_mutex_lock(s_work_lock));

    /* s_work_lock 为 NULL：init 未完成、本就无并发方，无锁直接清；
     * 拿锁失败则整体放弃——"KV 删了、内存指纹还在"的半清状态会让下次握手
     * 处于 TOFU 重置态，不如明确失败让调用者重试 */
    if (NULL != s_work_lock && !locked) {
        PR_ERR("weather: forget pin aborted, work lock broken");
        return;
    }

    (void)tal_kv_del(WEATHER_KV_PIN);
    s_pin_hex[0] = '\0';
    s_pin_mismatch = false;
    PR_NOTICE("weather pin cleared");

    if (locked) {
        tal_mutex_unlock(s_work_lock);
    }
}
