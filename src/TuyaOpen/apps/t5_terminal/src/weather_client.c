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
#include "t5_http.h"  /* 公共 HTTP/TLS 传输层（阶段2-A：收敛连接/TLS/收发/头解析/TOFU） */

#include "cJSON.h"
#include "mbedtls/debug.h" /* 仅 T5_HTTP_TLS_DEBUG 下用到；保留 include 兼容旧注释 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h> /* strncasecmp（逐头行匹配 Transfer-Encoding 用） */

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
/* 12KB：线程栈上有 1280 字节的响应头缓冲（__fetch_once 的 hdr），还要跑 mbedtls
 * 握手链，8KB 余量偏紧；项目里出现过一次原因未确认的重启，加栈排除栈溢出嫌疑 */
#define WEATHER_THREAD_STACK       (1024 * 12)

#define WEATHER_BODY_CAP (8 * 1024) /* Open-Meteo 3 天参数响应 < 2KB，8KB 富余 */
#define WEATHER_PATH_MAX 256

#define WEATHER_REFRESH_OK_MS   (30U * 60U * 1000U) /* 上次成功后的例行刷新间隔 */
#define WEATHER_RETRY_FAIL_MS   (60U * 1000U)       /* 上次失败（有无旧数据同此）60s 退避重试 */
#define WEATHER_SNTP_OK_MS      (6U * 3600U * 1000U)/* 对时成功后 6 小时重对 */
#define WEATHER_SNTP_RETRY_MS   (60U * 1000U)       /* 对时失败 1 分钟重试 */

#define WEATHER_NTP_1900_1970 2208988800U /* NTP 秒（1900 起）到 Unix 秒（1970 起）的差 */
#define WEATHER_EPOCH_MIN     1700000000U /* 2023-11：小于它的 NTP 秒视为脏数据 */

/* ---------- 连接与 TLS 状态（阶段2-A：传输骨架收敛到 t5_http） ---------- */

/* 本模块只用 HTTPS，连接对象即 t5_http 连接（不再自持 mbedtls 上下文）。 */
typedef struct {
    t5_http_conn_t hc;
    bool chunked;
    uint32_t chunk_left;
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

/* ---------- 传输（收敛到 t5_http，阶段2-A） ----------
 * 本模块恒用 HTTPS：TLS 握手、TOFU 指纹固定、BIO 收发、连接超时全部由 t5_http
 * 承担；本层只保留 chunked 状态机与 HTTP 头解析的调用包装。 */

/* 把 t5_http 读结果码映射到旧 __net_read 口径：>0 / 0 EOF / 负值=错误/超时 */
static int __net_read(WEATHER_CONN_T *c, char *buf, int len, uint32_t deadline)
{
    return t5_http_recv(&c->hc, buf, (size_t)len, deadline);
}

/* 分块编码解码（本层状态机），底层字节流走 t5_http_recv */
static int __body_read(WEATHER_CONN_T *c, char *buf, int len, uint32_t deadline)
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

/* 发送全部：底层走 t5_http_send。返回 0 成功；负值为底层错误码
 * （-1 链路错误 / -3 deadline 到点），调用方写进失败 note 便于从日志直接定位 */
static int __send_all(WEATHER_CONN_T *c, const char *buf, int len, uint32_t deadline)
{
    return t5_http_send(&c->hc, buf, (size_t)len, deadline);
}

/* 读响应头：状态码 / chunked（底层字节流走 t5_http_recv） */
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
    char *body = NULL;
    char path[WEATHER_PATH_MAX];
    char lat[24];
    char lon[24];
    char req[512];
    int status = 0;
    int bn = 0;
    int sret = 0;
    uint32_t deadline = 0;
    uint32_t total_deadline = 0;
    bool got = false;

    memset(&c, 0, sizeof(c));
    c.hc.fd = -1;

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

    /* 阶段2-A：HTTPS 连接 + TLS 握手 + TOFU 全部收敛到 t5_http（本模块无 abort） */
    {
        t5_http_open_cfg_t open_cfg;
        char oerr[64];

        oerr[0] = '\0';
        memset(&open_cfg, 0, sizeof(open_cfg));
        open_cfg.tls = true;
        open_cfg.host = WEATHER_HOST;
        open_cfg.port = 443;
        open_cfg.pin_kv_key = WEATHER_KV_PIN;
        open_cfg.connect_deadline = __now_ms() + T5_HTTP_CONNECT_TIMEOUT_MS;
        open_cfg.abort = NULL; /* 天气无取消能力 */
        open_cfg.log_tag = "weather";
        if (0 != t5_http_open(&c.hc, &open_cfg, oerr, sizeof(oerr))) {
            bool mm = false;

            (void)t5_http_tofu_snapshot(WEATHER_KV_PIN, NULL, 0, &mm);
            if (mm) {
                snprintf(note, note_len, "证书指纹不符");
            } else if (s_quit) {
                snprintf(note, note_len, "已取消");
            } else if ('\0' != oerr[0] && 0 == strncmp(oerr, "域名", 2)) {
                snprintf(note, note_len, "域名解析失败");
            } else {
                snprintf(note, note_len, '\0' != oerr[0] ? oerr : "TLS 握手失败", oerr);
            }
            goto __cleanup;
        }
    }

    /* send 与读响应头共用读超时 deadline。why 必须先赋值：t5_http_send 对
     * (int32_t)(deadline - now) <= 0 直接判超时返回 -3，deadline 恒 0 等于
     * 请求一发就失败（v0.13 真机"发送失败"根因：阶段2-A 收敛时漏赋值） */
    deadline = __now_ms() + WEATHER_READ_TIMEOUT_MS;

    /* HTTP/1.1 + Connection: close：读完 body 服务器会关连接，EOF 即完成 */
    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: t5-weather/0.1\r\n"
             "Accept: application/json\r\nConnection: close\r\n\r\n",
             path, WEATHER_HOST);
    sret = __send_all(&c, req, (int)strlen(req), deadline);
    if (0 != sret) {
        snprintf(note, note_len, "发送失败(%d)", sret);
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
    if (c.hc.fd >= 0) {
        /* 阶段2-A：关连接（close_notify + 关 fd + 释放 SSL）收敛到 t5_http_close。
         * 明文/TLS 由 t5_http 内部按 hc.tls 决定 close_notify，天气恒 TLS */
        t5_http_close(&c.hc);
    }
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
        PR_DEBUG("weather: fetch begin"); /* 卡死排障：有 begin 没结果 = 卡在拉取里 */
        __fetch_once(note, sizeof(note));
        PR_DEBUG("weather: fetch done (%s)", ('\0' == note[0]) ? "ok" : note); /* 对账：与 begin 配对，卡死时只缺 done */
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

bool weather_client_localtime(TIME_T utc, POSIX_TM_S *tm)
{
    WEATHER_DATA_T d;
    TIME_T local;
    long off = 28800; /* 天气快照未到时按默认东八区（与 s_data.utc_off_sec 初值一致） */

    if (NULL == tm) {
        return false;
    }
    if (weather_client_snapshot(&d)) {
        off = d.utc_off_sec;
    }
    /* TIME_T 无符号：负偏移按模 2^32 回绕，gmtime_r 结果仍正确 */
    local = (TIME_T)(utc + (TIME_T)off);
    return (NULL != tal_time_gmtime_r(&local, tm));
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

/* 下面两个接口给配置页"指纹查看/重置"按钮用（尚未接 UI，见 INTEGRATION.md）。
 * 阶段2-A：指纹状态收敛到 t5_http 分区（WEATHER_KV_PIN），不再持 s_work_lock。
 * 说明：原实现返回 KV 内裸 64 位 hex，收敛后 t5_http_tofu_snapshot 回填人话短文本
 * （"指纹 xxxx…"，与 llm 一致）；该接口尚未接 UI，展示口径统一无副作用。 */
const char *weather_pin_text(void)
{
    static char buf[80];

    t5_http_tofu_snapshot(WEATHER_KV_PIN, buf, sizeof(buf), NULL);
    return buf;
}

void weather_forget_pin(void)
{
    t5_http_tofu_forget(WEATHER_KV_PIN);
    PR_NOTICE("weather pin cleared");
}
