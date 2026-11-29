/**
 * @file http_dl.c
 * @brief 局域网 HTTP 文件下载引擎实现：tal_net 直连 + chunked/Content-Length 双模式
 *
 * 为什么不用 llm_client 的 mbedtls 那套：流式下载要的是长连接大吞吐，TLS 逐块解密
 * 对"局域网 python3 -m http.server"场景没有意义，明文 HTTP GET 即可（安全审计底线：
 * 只做客户端，无监听服务端）。v1 不做断点续传，中断保留 .part，完成后改名。
 *
 * 线程模型：常驻工作线程 while(1)+信号量领任务，绝不 return（SDK 里线程函数返回
 * 会留僵尸线程）；共享状态一把锁，UI 只读快照，绝不跨界碰 LVGL。
 */

#include "http_dl.h"
#include "net_app.h"
#include "fs_app.h" /* G5：fs_app_storage() 区分拔卡/未挂载与卡满，给不同文案 */
#include "fs_posix_shim.h"
#include "tkl_fs.h" /* tkl_fs_mkdir_r：一次建 /sdcard/t5_term/dl 整条路径 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h> /* G9：strncasecmp 在 newlib 里声明于 strings.h，显式包含 */

/* 收包缓冲 8 KB：走 PSRAM。太大占内存，太小 FATFS 写放大，8K 是均衡值 */
#define DL_BUF_SIZE        (8 * 1024)
#define DL_HDR_MAX         1536    /* 响应头上限，防异常服务器拖垮内存 */
#define DL_RECV_TIMEOUT_MS 1500    /* SO_RCVTIMEO 兜底：select 门控已保证 recv 不空等 */
#define DL_SELECT_MS       200     /* F1：recv 前 select 门控的单次等待时长 */
#define DL_STALL_MS        15000   /* 连续 15 s 无字节判断流 */
#define DL_NAME_MAX        48      /* 派生文件名上限（UTF-8 字节，48 ≈ 16 个汉字） */
#define DL_PATH_MAX        280

/* ---------- 共享状态（worker 写 / UI 读，一锁保平） ---------- */

static MUTEX_HANDLE s_lock = NULL;
static HTTP_DL_STATUS_T s_st;
static bool s_done_unseen = false;        /* 完成未看簿记（M3.4 总审，口径见 http_dl.h）：
                                           * __st 进 DONE 沿置位，ui_dl tick 观察 DONE 清除 */
static volatile bool s_stop = false;      /* 停止请求，worker 在收包循环里轮询 */
static volatile bool s_inited = false;

/* 任务传递：UI 填 URL + post 信号量，worker 串行消费，天然无竞态 */
static SEM_HANDLE s_sem = NULL;
static THREAD_HANDLE s_thrd = NULL;
static char s_url[HTTP_DL_URL_MAX + 1];
static volatile bool s_job_pending = false;

/* ---------- 状态上报 ---------- */

/* total_or_err 用指针区分"本次是否更新该字段"，避免 0 值歧义（0 = 服务器未告知长度）。
 * got/total 用 uint64（建议6）：4GB+ 文件在 exFAT 上合法，uint32 会回绕显示 */
static void __st(HTTP_DL_STATE_E st, const char *name_opt, const char *err_opt,
                 const uint64_t *total_opt, uint64_t got)
{
    if (NULL == s_lock) {
        return;
    }
    tal_mutex_lock(s_lock);
    s_st.state = st;
    if (HTTP_DL_DONE == st) {
        /* 完成沿置位（改名成功是唯一进 DONE 的路径，天然单沿；启动器红点源） */
        s_done_unseen = true;
    }
    if (HTTP_DL_CONNECT == st) {
        s_st.rate_bps = 0;       /* 新任务开始时清掉上一单的速率残值 */
        /* 建议1：CONNECT 时清掉上一单的文件名残影，否则新任务收头前
         * UI 一直显示旧名字，用户会以为下的是上一次的文件 */
        s_st.name[0] = '\0';
    }
    if (NULL != name_opt) {
        snprintf(s_st.name, sizeof(s_st.name), "%s", name_opt);
    }
    if (NULL != err_opt) {
        snprintf(s_st.err, sizeof(s_st.err), "%s", err_opt);
    } else {
        s_st.err[0] = '\0';
    }
    if (NULL != total_opt) {
        s_st.total = *total_opt;
    }
    s_st.got = got;
    tal_mutex_unlock(s_lock);
}

/* 每秒一次速率采样，UI 每秒读，节奏对齐 */
static void __st_rate(uint64_t got, uint64_t got_mark, uint32_t dt_ms)
{
    if (NULL == s_lock || 0 == dt_ms) {
        return;
    }
    tal_mutex_lock(s_lock);
    s_st.rate_bps = (uint32_t)((got - got_mark) * 1000 / dt_ms);
    tal_mutex_unlock(s_lock);
}

/* ---------- 文件名 ---------- */

/**
 * @brief 文件名统一字符黑名单（G4：URL 名与 Content-Disposition 名两处共用一份）
 *
 * 拦控制字符（≤0x20）、路径分隔符（/ \）、URL 结构符（? #）、引号、以及
 * FATFS/Windows 侧有语义的通配与保留符（* : < > |）。>0x7f 的字节原样放行：
 * 文件系统是 FATFS + LFN，中文（UTF-8 多字节）实测可用（项目字体自检就用中文名）。
 */
static bool __name_char_bad(unsigned char c)
{
    if (c <= 0x20) {
        return true;
    }
    return ('/' == c || '\\' == c || '?' == c || '#' == c || '"' == c || '*' == c ||
            ':' == c || '<' == c || '>' == c || '|' == c);
}

/**
 * @brief 仅在确实截断时修 UTF-8 尾部边界（S1）
 *
 * 原实现无条件剥尾巴续字节再剥孤立首字节——名字以完整汉字结尾时，最后一字
 * 的末续字节恰好匹配 0x80 掩码，会被误剥掉整个字。现在：从尾回扫最近的
 * lead byte，按其声明的序列长度判断——长度没凑齐（真被截断）才整段剥掉；
 * 序列完整则一字不剥。
 */
static void __utf8_tail_fix(char *raw, int *n)
{
    int i = *n - 1;
    unsigned char lead;
    int need;

    if (*n <= 0) {
        return;
    }
    while (i >= 0 && ((unsigned char)raw[i] & 0xc0) == 0x80) {
        i--; /* 跳过尾部续字节，找最近的 lead byte */
    }
    if (i < 0) {
        return; /* 全是续字节（异常输入）：不动，FATFS 能存，无害 */
    }
    lead = (unsigned char)raw[i];
    if (lead < 0xc0) {
        return; /* ASCII 结尾：无截断问题 */
    }
    if (lead >= 0xf8) {
        *n = i; /* 非法 lead（F8..FF）：剥掉保文件名合法 */
        raw[*n] = '\0';
        return;
    }
    need = (lead >= 0xf0) ? 4 : ((lead >= 0xe0) ? 3 : 2); /* 声明序列长度 */
    if ((*n - i) < need) {
        *n = i; /* 声明长度没凑齐 = 真截断：lead + 已进来的续字节整段剥掉 */
        raw[*n] = '\0';
    }
    /* 声明长度凑齐 = 完整序列：一字不剥 */
}

/**
 * @brief 派生名最终校验：空名 / FATFS 保留段名（"." ".."）回落默认（F2）
 *
 * 黑名单已保证名字里不可能再出现 '/' 或 '\\'（解码值与裸字符同一黑名单），
 * 因此不存在"段"的概念；这里只防整名恰好是 "." / ".."——它们在 FATFS 是
 * 保留目录项且参与相对路径语义，绝不能当普通文件名落盘。
 */
static bool __name_valid_or_default(const char *raw, int n, char *out, int out_len)
{
    if (n < 1 || 0 == strcmp(raw, ".") || 0 == strcmp(raw, "..")) {
        snprintf(out, out_len, "%s", "dl.bin");
        return false;
    }
    snprintf(out, out_len, "%s", raw);
    return true;
}

/**
 * @brief 从 URL path 末段派生落卡名：%XX 解码、去危险字符、截断时修 UTF-8 边界
 */
static void __name_from_url(const char *path, char *out, int out_len)
{
    const char *base = strrchr(path, '/');
    char raw[DL_NAME_MAX + 1];
    int n = 0;
    bool trunc = false;

    base = (NULL != base) ? base + 1 : path;
    raw[0] = '\0';

    for (const char *q = base; '\0' != *q; q++) {
        if (n >= DL_NAME_MAX) {
            trunc = true; /* 因 n==MAX 退出才算截断，才需要修边界（S1） */
            break;
        }
        if ('%' == *q && isxdigit((unsigned char)q[1]) && isxdigit((unsigned char)q[2])) {
            char hex[3] = {q[1], q[2], '\0'};
            int v = (int)strtoul(hex, NULL, 16);

            q += 2;
            /* F2：解码值与裸字符套同一黑名单。原实现只看"可打印区"，
             * %2F/%5C 会把 '/' '\' 直接写进文件名，配合 ".." 构成 ../ 穿越路径 */
            raw[n++] = __name_char_bad((unsigned char)v) ? '_' : (char)v;
        } else {
            raw[n++] = __name_char_bad((unsigned char)*q) ? '_' : *q;
        }
    }
    raw[n] = '\0';
    if (trunc) {
        __utf8_tail_fix(raw, &n);
        raw[n] = '\0';
    }

    (void)__name_valid_or_default(raw, n, out, out_len);
}

/**
 * @brief 解析 Content-Disposition 里的 filename（带引号/不带引号都收）
 *
 * 覆盖最常见形态 filename="a.zip"；没有这个头或名字非法时上层回落 URL 名。
 * newlib 没有 strcasestr，手工大小写不敏感定位。
 */
static void __name_from_disposition(const char *hdr, char *out, int out_len)
{
    const char *p = hdr;
    char raw[DL_NAME_MAX + 1];
    int n = 0;
    bool trunc = false;

    out[0] = '\0';
    while ('\0' != *p) {
        if (0 == strncasecmp(p, "filename", 8)) {
            p += 8;
            break;
        }
        p++;
    }
    if ('\0' == *p) {
        return;
    }
    while (' ' == *p) {
        p++;
    }
    if ('=' != *p) {
        return;
    }
    p++;
    while (' ' == *p) {
        p++;
    }
    if ('"' == *p) {
        p++;
    }
    for (; '\0' != *p; p++) {
        char c = *p;

        if (n >= DL_NAME_MAX) {
            trunc = true; /* 与 URL 名同一截断判定（S1） */
            break;
        }
        if ('\r' == c || '\n' == c || '"' == c) {
            break; /* 行尾或引号闭合 */
        }
        /* G4：黑名单与 URL 名完全一致，坏字符替换 '_'（原实现只拦 / \，
         * 且把坏字符直接丢掉，两处规则不一致） */
        raw[n++] = __name_char_bad((unsigned char)c) ? '_' : c;
    }
    raw[n] = '\0';
    if (trunc) {
        __utf8_tail_fix(raw, &n);
        raw[n] = '\0';
    }

    /* 非法名（空 / "." / ".."）保持 out 为空串，上层回落 URL 名 */
    if (n >= 1 && 0 != strcmp(raw, ".") && 0 != strcmp(raw, "..")) {
        snprintf(out, out_len, "%s", raw);
    }
}

/**
 * @brief 在 dl 目录里选不重名的最终路径：name.ext / name_1.ext ...
 *
 * 建议2：.part 也参与查重——上次中断留下的 xxx.part 不被新任务悄悄截断覆盖
 * （规格要求中断保留 .part 供用户在文件页处置），同名重下自动挪到 xxx_1。
 */
static int __name_unique(const char *name, char *final_out, size_t out_len, char *part_out,
                         size_t part_len)
{
    char cand[DL_PATH_MAX];
    const char *dot = strrchr(name, '.');
    size_t stem = (NULL != dot && dot != name) ? (size_t)(dot - name) : strlen(name);
    const char *ext = (NULL != dot && dot != name) ? dot : "";

    for (int i = 0; i <= 99; i++) {
        int n;
        BOOL_T exist_f = FALSE;
        BOOL_T exist_p = FALSE;
        /* 查询出错按"不存在"乐观处理（与初版语义一致）：目录刚建好等场景
         * 不至于把 100 个候选全跳掉误报"重名超限" */
        bool f_gone;
        bool p_gone;

        if (0 == i) {
            n = snprintf(cand, sizeof(cand), "%s/%s", HTTP_DL_DIR, name);
        } else {
            n = snprintf(cand, sizeof(cand), "%s/%.*s_%d%s", HTTP_DL_DIR, (int)stem, name, i, ext);
        }
        if (n < 0 || (size_t)n >= sizeof(cand) || (size_t)n >= out_len ||
            (size_t)n + 6 >= part_len) {
            return -1;
        }
        snprintf(part_out, part_len, "%s.part", cand);
        f_gone = (OPRT_OK != tal_fs_is_exist(cand, &exist_f)) || (FALSE == exist_f);
        p_gone = (OPRT_OK != tal_fs_is_exist(part_out, &exist_p)) || (FALSE == exist_p);
        if (f_gone && p_gone) {
            snprintf(final_out, out_len, "%s", cand);
            return 0;
        }
    }

    return -1;
}

/* ---------- 带停止/断流检测的数据源 ---------- */

typedef struct {
    int fd;
    uint32_t last_ms;
} DL_SRC_T;

/**
 * @brief 收一口数据：select 门控 + 停止/断流检测（F1 重写）
 *
 * 为什么必须 select 门控：tkl_net_recv 对阻塞 socket 是"先 select(timeout=NULL)
 * 无限等可读，再 recv"——SO_RCVTIMEO 只作用于 recv 本身，管不到那一步 select。
 * 原实现直接调 tal_net_recv，服务器不发数据（或半开连接）时会永远卡死在
 * tkl_net_recv 内部的 select 里，s_stop 与 15s 断流判定都轮不到执行。
 *
 * 新控制流：
 *   1. 查 s_stop          → -2（用户停止，≤200ms 内响应）
 *   2. 查断流计时          → -3（15s 无任何字节）
 *   3. tal_net_select(200ms 门控)
 *        <0 → -1（链路异常）
 *        =0 → 回循环头重查 1/2（这一步让停止/断流真正生效）
 *        >0 → 有数据可读
 *   4. recv（此时不会空等）：>0 刷新 last_ms 返回；0 = 对端优雅关闭；
 *      <0 = 链路错误
 *
 * 返回：>0 字节数；0 对端优雅关闭（EOF）；-1 链路错误；-2 用户停止；-3 断流超时
 */
static int __src_read(DL_SRC_T *s, uint8_t *buf, int want)
{
    while (1) {
        TUYA_FD_SET_T rf;
        int sel;
        int r;

        if (s_stop) {
            return -2;
        }
        if ((uint32_t)tal_system_get_millisecond() - s->last_ms > DL_STALL_MS) {
            return -3;
        }

        tal_net_fd_zero(&rf);
        tal_net_fd_set(s->fd, &rf);
        sel = tal_net_select(s->fd + 1, &rf, NULL, NULL, DL_SELECT_MS);
        if (sel < 0) {
            return -1; /* select 出错（fd 异常等）：按链路错误退出 */
        }
        if (0 == sel) {
            continue; /* 门控到点没数据：回循环头重查停止/断流 */
        }

        r = tal_net_recv(s->fd, buf, (uint32_t)want);
        if (r > 0) {
            s->last_ms = (uint32_t)tal_system_get_millisecond();
            return r;
        }
        if (0 == r) {
            return 0; /* 对端优雅关闭（EOF）：完成判定交给调用方按模式区分 */
        }
        return -1;
    }
}

/* ---------- 响应头 ---------- */

typedef struct {
    int status;
    uint64_t total;       /* 0 = 未知（建议6：uint64 支持 4GB+ 的 Content-Length） */
    bool chunked;
    char clr_name[DL_NAME_MAX + 1]; /* Content-Disposition 文件名（可空） */
} DL_HDR_T;

/**
 * @brief 逐字节收头直到 \r\n\r\n（同 llm_client 手法）
 *
 * G1：__src_read 的错误码原样透传（-1 链路错 / -2 停止 / -3 断流），
 * 调用方据此给不同的状态与文案；-4 头超长、-5 状态行非法是本层自有码。
 * 逐字节读恰好停在 "\r\n\r\n" 末字节，头缓冲之后不存在已消费的体数据。
 *
 * @return 0 成功；-1 链路断开/错误；-2 用户停止；-3 断流；-4 头超长；-5 状态行非法
 */
static int __hdr_read(DL_SRC_T *s, char *hdr, int cap, DL_HDR_T *info)
{
    int hn = 0;

    memset(info, 0, sizeof(*info));

    while (1) {
        uint8_t ch = 0;
        int r = __src_read(s, &ch, 1);

        if (r < 0) {
            return r; /* -1/-2/-3 原样透传（G1） */
        }
        if (0 == r) {
            return -1; /* 头没收完对端就关连接：按链路断处理 */
        }
        hdr[hn++] = (char)ch;
        if (hn >= 4 && 0 == memcmp(hdr + hn - 4, "\r\n\r\n", 4)) {
            break;
        }
        if (hn >= cap - 1) {
            return -4;
        }
    }
    hdr[hn] = '\0';

    {
        const char *sp = strchr(hdr, ' ');

        if (NULL != sp) {
            info->status = atoi(sp + 1);
        }
        if (info->status < 100 || info->status > 599) {
            return -5;
        }
    }

    {
        const char *p = strstr(hdr, "\r\n");

        while (NULL != p) {
            const char *line = p + 2;
            const char *le = strstr(line, "\r\n");

            if (NULL == le) {
                break;
            }
            if (0 == strncasecmp(line, "Content-Length:", 15)) {
                char tmp[24];
                const char *v = line + 15;
                size_t vn = (size_t)(le - v);

                while (vn > 0 && ' ' == *v) {
                    v++;
                    vn--;
                }
                if (vn < sizeof(tmp)) {
                    memcpy(tmp, v, vn);
                    tmp[vn] = '\0';
                    info->total = (uint64_t)strtoull(tmp, NULL, 10); /* 建议6：4GB+ 长度 */
                }
            } else if (0 == strncasecmp(line, "Transfer-Encoding:", 18)) {
                const char *v = line + 18;
                char lower[24];
                size_t i = 0;

                /* newlib 无 strcasestr，小写拷贝后子串判断（llm_client 同款） */
                for (i = 0; i < sizeof(lower) - 1 && '\0' != v[i] && '\r' != v[i] && '\n' != v[i];
                     i++) {
                    lower[i] = (char)((v[i] >= 'A' && v[i] <= 'Z') ? (v[i] + 32) : v[i]);
                }
                lower[i] = '\0';
                if (NULL != strstr(lower, "chunked")) {
                    info->chunked = true;
                }
            } else if (0 == strncasecmp(line, "Content-Disposition:", 20)) {
                __name_from_disposition(line, info->clr_name, sizeof(info->clr_name));
            }
            p = le;
        }
    }

    return 0;
}

/* ---------- URL 解析 ---------- */

/**
 * @brief 解析 http://host[:port]/path，只收明文；0 成功，负值 = 各类非法
 */
static int __url_parse(const char *url, char *host, int host_len, uint16_t *port, char *path,
                       int path_len)
{
    const char *p = NULL;
    const char *slash = NULL;
    const char *colon = NULL;
    size_t host_n = 0;
    char port_buf[8] = {0};

    if (NULL == url || '\0' == url[0] || NULL == host || NULL == port || NULL == path) {
        return -1;
    }
    if (0 != strncmp(url, "http://", 7)) {
        return -2; /* 安全底线：只允许明文 http，https/ftp 一律拒 */
    }
    if (strlen(url) > HTTP_DL_URL_MAX) {
        return -3;
    }
    /* 不允许空白/控制字符：既防手误，也防请求行注入 */
    for (const char *q = url; '\0' != *q; q++) {
        if ((unsigned char)*q < 0x21 || (unsigned char)*q > 0x7e) {
            return -4;
        }
    }

    p = url + 7;
    slash = strchr(p, '/');
    colon = strchr(p, ':');
    host_n = (NULL != slash) ? (size_t)(slash - p) : strlen(p);
    if (NULL != colon && (NULL == slash || colon < slash)) {
        size_t pn = 0;

        host_n = (size_t)(colon - p);
        pn = strlen(colon + 1);
        if (pn >= sizeof(port_buf)) {
            return -5;
        }
        snprintf(port_buf, sizeof(port_buf), "%s", colon + 1);
    }
    if (0 == host_n || host_n >= (size_t)host_len) {
        return -6;
    }
    memcpy(host, p, host_n);
    host[host_n] = '\0';

    *port = 80;
    if ('\0' != port_buf[0]) {
        char *end = NULL;
        unsigned long v = strtoul(port_buf, &end, 10);

        if (NULL == end || '\0' != *end || 0 == v || v > 65535) {
            return -7;
        }
        *port = (uint16_t)v;
    }

    if (NULL == slash) {
        snprintf(path, path_len, "%s", "/");
    } else {
        if (strlen(slash) >= (size_t)path_len) {
            return -8;
        }
        snprintf(path, path_len, "%s", slash);
    }

    return 0;
}

/* ---------- 单次下载任务（在 worker 线程里跑） ---------- */

static void __do_job(void)
{
    char host[96];
    char path[HTTP_DL_URL_MAX + 1];
    char hdr[DL_HDR_MAX];
    char final_path[DL_PATH_MAX];
    char part_path[DL_PATH_MAX];
    uint8_t *buf = NULL;
    int fd = -1;
    uint16_t port = 80;
    TUYA_IP_ADDR_T addr = 0;
    DL_HDR_T info;
    DL_SRC_T src;
    TUYA_FILE file = NULL;
    uint64_t got = 0; /* 建议6：uint64 支持 4GB+ 文件 */
    const char *name_shown = "";
    /* 体收发结果码：0 成功 1 用户停止 2 断流超时 3 连接中断 4 写卡失败（错误已报） */
    int body_ret = 3;

    if (0 != __url_parse(s_url, host, sizeof(host), &port, path, sizeof(path))) {
        __st(HTTP_DL_ERROR, NULL, "URL 不合法（只收 http://）", NULL, 0);
        return;
    }

    __st(HTTP_DL_CONNECT, NULL, NULL, NULL, 0);

    if (OPRT_OK != tal_net_gethostbyname(host, &addr)) {
        __st(HTTP_DL_ERROR, NULL, "域名解析失败", NULL, 0);
        return;
    }
    fd = tal_net_socket_create(PROTOCOL_TCP);
    if (fd < 0) {
        __st(HTTP_DL_ERROR, NULL, "建 socket 失败", NULL, 0);
        return;
    }
    /* F1：recv 的"不空等"由 __src_read 里的 select 门控保证（SO_RCVTIMEO 管不到
     * tkl_net_recv 内部 timeout=NULL 的 select）；这里的 SO_RCVTIMEO 保留作兜底，
     * 发送仍 5 s */
    (void)tal_net_set_timeout(fd, DL_RECV_TIMEOUT_MS, TRANS_RECV);
    (void)tal_net_set_timeout(fd, 5000, TRANS_SEND);
    if (0 != tal_net_connect(fd, addr, port)) {
        __st(HTTP_DL_ERROR, NULL, "连接失败（服务器没开？）", NULL, 0);
        goto __cleanup;
    }

    /* 发 GET。Connection: close 简化生命周期，python http.server 正常配合 */
    {
        char req[512];
        int rn = snprintf(req, sizeof(req),
                          "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: t5-dl/1.0\r\n"
                          "Accept: */*\r\nConnection: close\r\n\r\n",
                          path, host);
        int sent = 0;

        if (rn <= 0 || rn >= (int)sizeof(req)) {
            __st(HTTP_DL_ERROR, NULL, "URL 过长", NULL, 0);
            goto __cleanup;
        }
        while (sent < rn) {
            if (s_stop) {
                /* 停止要显式置状态：__cleanup 不负责报状态，否则 UI 停在"连接中" */
                __st(HTTP_DL_ABORTED, NULL, "已停止", NULL, 0);
                goto __cleanup;
            }
            int w = tal_net_send(fd, req + sent, (uint32_t)(rn - sent));

            if (w <= 0) {
                __st(HTTP_DL_ERROR, NULL, "发送请求失败", NULL, 0);
                goto __cleanup;
            }
            sent += w;
        }
    }

    /* 收响应头：G1 按错误码区分停止/断流/错误，不再笼统报"接收失败" */
    memset(&src, 0, sizeof(src));
    src.fd = fd;
    src.last_ms = (uint32_t)tal_system_get_millisecond();
    {
        int hr = __hdr_read(&src, hdr, sizeof(hdr), &info);

        if (0 != hr) {
            if (-2 == hr) {
                __st(HTTP_DL_ABORTED, NULL, "已停止", NULL, 0);
            } else if (-3 == hr) {
                __st(HTTP_DL_ERROR, NULL, "响应头接收超时（断流）", NULL, 0);
            } else if (-4 == hr) {
                __st(HTTP_DL_ERROR, NULL, "响应头超长", NULL, 0);
            } else if (-5 == hr) {
                __st(HTTP_DL_ERROR, NULL, "响应行非法", NULL, 0);
            } else {
                __st(HTTP_DL_ERROR, NULL, "响应头接收失败", NULL, 0);
            }
            goto __cleanup;
        }
    }

    if (info.status >= 300 && info.status < 400) {
        __st(HTTP_DL_ERROR, NULL, "服务器重定向，请填直链", NULL, 0);
        goto __cleanup;
    }
    if (200 != info.status) {
        char err[96];

        snprintf(err, sizeof(err), "HTTP %d（路径或端口不对？）", info.status);
        __st(HTTP_DL_ERROR, NULL, err, NULL, 0);
        goto __cleanup;
    }

        /* 目录不存在就建（幂等）：/sdcard/t5_term 通常已有，dl 子目录首次创建 */
        tkl_fs_mkdir_r(HTTP_DL_DIR);

        /* read-until-close：无长度无 chunked 时按"关连接即收完"处理 */
    {
        bool read_to_close = (!info.chunked && 0 == info.total);
        char url_name[DL_NAME_MAX + 1];
        uint64_t rate_mark = got;
        uint32_t ms_mark = (uint32_t)tal_system_get_millisecond();
        uint32_t chunk_left = 0;
        bool ok = false;

        __name_from_url(path, url_name, sizeof(url_name));
        name_shown = ('\0' != info.clr_name[0]) ? info.clr_name : url_name;

        if (info.chunked) {
            info.total = 0; /* chunked 长度未知，UI 显示"已收 KB" */
        }
        __st(HTTP_DL_CONNECT, name_shown, NULL, &info.total, 0);

        if (0 != __name_unique(name_shown, final_path, sizeof(final_path), part_path,
                               sizeof(part_path))) {
            __st(HTTP_DL_ERROR, name_shown, "重名次数超限", NULL, 0);
            goto __cleanup;
        }

        file = tal_fopen(part_path, "w");
        if (NULL == file) {
            /* G5：拔卡/未挂载 与 卡满/只读 文案区分，帮用户第一时间分清原因 */
            if (FS_APP_STORAGE_TF != fs_app_storage()) {
                __st(HTTP_DL_ERROR, name_shown, "TF 卡未挂载或已拔出", NULL, 0);
            } else {
                __st(HTTP_DL_ERROR, name_shown, "写卡失败（卡满或只读？）", NULL, 0);
            }
            goto __cleanup;
        }

        __st(HTTP_DL_RUN, NULL, NULL, NULL, 0);

        while (1) {
            int want = DL_BUF_SIZE;
            int r = 0;

            /* chunked：块边界处理。块间 CRLF 由空行跳过逻辑吃掉（同 llm_client） */
            if (info.chunked && 0 == chunk_left) {
                char line[16];
                int ln = 0;
                bool term = false;

                while (1) {
                    uint8_t ch = 0;
                    int c = __src_read(&src, &ch, 1);

                    if (c < 0) {
                        body_ret = (-3 == c) ? 2 : ((-2 == c) ? 1 : 3);
                        goto __body_end;
                    }
                    if (0 == c) {
                        body_ret = 3;
                        goto __body_end;
                    }
                    if ('\n' == ch) {
                        line[ln] = '\0';
                        if (0 == ln || ('\r' == line[0] && 1 == ln)) {
                            ln = 0; /* 块尾 CRLF / 空行，继续读下一块大小 */
                            continue;
                        }
                        break;
                    }
                    if (ln < (int)sizeof(line) - 1) {
                        line[ln++] = (char)ch;
                    } else {
                        body_ret = 3; /* 块大小行异常长，流已错位 */
                        goto __body_end;
                    }
                }
                {
                    char *semi = strchr(line, ';');
                    unsigned long v = 0;

                    if (NULL != semi) {
                        *semi = '\0'; /* 容忍 chunk 扩展字段 */
                    }
                    v = strtoul(line, NULL, 16);
                    if (0 == v) {
                        term = true; /* 0 块 = 结束；尾随头不读，直接关连接 */
                    } else {
                        chunk_left = (uint32_t)v;
                    }
                }
                if (term) {
                    ok = true;
                    break;
                }
            }

            if (info.chunked && chunk_left < (uint32_t)want) {
                want = (int)chunk_left;
            }

            r = __src_read(&src, buf, want);
            if (r < 0) {
                body_ret = (-3 == r) ? 2 : ((-2 == r) ? 1 : 3);
                goto __body_end;
            }
            if (0 == r) {
                /* F1：select 门控后 recv==0 只在对端优雅关闭（EOF）时出现。
                 * read-until-close 模式：有数据 + 对端关连接 = 正常收尾 */
                if (read_to_close && got > 0) {
                    ok = true;
                    break;
                }
                body_ret = 3; /* Content-Length/chunked 模式提前 EOF = 连接中断 */
                goto __body_end;
            }

            if ((int)tal_fwrite(buf, r, file) != r) {
                body_ret = 4; /* 写卡失败，文案统一在 __body_end 报，避免中途半截状态 */
                goto __body_end;
            }
            got += (uint64_t)r;
            if (info.chunked) {
                chunk_left -= (uint32_t)r;
            }

            /* 每秒一次进度/速率采样 */
            {
                uint32_t now = (uint32_t)tal_system_get_millisecond();

                if (now - ms_mark >= 1000) {
                    __st_rate(got, rate_mark, now - ms_mark);
                    __st(HTTP_DL_RUN, NULL, NULL, &info.total, got);
                    rate_mark = got;
                    ms_mark = now;
                }
            }

            /* Content-Length 模式收满即完成（多收视为服务器异常，按完成截断） */
            if (!info.chunked && 0 != info.total && got >= info.total) {
                ok = true;
                break;
            }
        }

    __body_end:
        if (ok) {
            /* .part -> 最终名。先 fsync 再改名：改名后卡上就是完整文件 */
            tal_fsync(file);
            tal_fclose(file);
            file = NULL;
            if (0 != tal_fs_rename(part_path, final_path)) {
                /* FATFS rename 目标已存在时会失败；__name_unique 已避开重名，
                 * 走到这里只可能是热拔卡之类的外部异常 */
                __st(HTTP_DL_ERROR, NULL, "完成但改名失败", &info.total, got);
                PR_ERR("dl rename %s -> %s failed", part_path, final_path);
            } else {
                PR_NOTICE("dl done %s %llu bytes", final_path, (unsigned long long)got);
                __st(HTTP_DL_DONE, NULL, NULL, &info.total, got);
            }
            body_ret = 0;
        }

        if (NULL != file) {
            tal_fclose(file);
            file = NULL;
            /* 失败/中止：保留 .part 供用户在文件页处置（规格要求不删） */
            if (1 == body_ret) {
                __st(HTTP_DL_ABORTED, NULL, "已停止，保留 .part", &info.total, got);
            } else if (2 == body_ret) {
                __st(HTTP_DL_ERROR, NULL, "接收超时（断流）", &info.total, got);
            } else if (4 == body_ret) {
                /* G5：拔卡与卡满分开报（fs_app_storage 在拔卡后会离开 TF 态） */
                if (FS_APP_STORAGE_TF != fs_app_storage()) {
                    __st(HTTP_DL_ERROR, NULL, "写卡失败（TF 卡已拔出）", &info.total, got);
                } else {
                    __st(HTTP_DL_ERROR, NULL, "写卡失败（卡满？）", &info.total, got);
                }
            } else if (3 == body_ret) {
                __st(HTTP_DL_ABORTED, NULL, "连接中断，保留 .part", &info.total, got);
            }
        }
    }

__cleanup:
    if (NULL != file) {
        tal_fclose(file);
    }
    if (fd >= 0) {
        tal_net_close(fd);
        fd = -1;
    }
}

/* ---------- 常驻下载线程 ---------- */

static void __dl_thread(void *arg)
{
    (void)arg;

    /* 铁律：线程函数绝不 return（返回即僵尸线程），while(1) + 信号量领活 */
    while (1) {
        uint8_t *buf = NULL;

        tal_semaphore_wait_forever(s_sem);
        if (!s_job_pending) {
            continue;
        }

        /* 缓冲每次任务现取现还：平时不占 PSRAM，失败给明确文案而非硬崩 */
        buf = (uint8_t *)tal_psram_malloc(DL_BUF_SIZE);
        if (NULL == buf) {
            PR_ERR("dl psram malloc %d failed", DL_BUF_SIZE);
            __st(HTTP_DL_ERROR, NULL, "内存不足，稍后再试", NULL, 0);
            s_job_pending = false;
            continue;
        }

        __do_job();

        tal_psram_free(buf);
        buf = NULL;
        s_job_pending = false;
    }
}

/* ---------- 对外 ---------- */

int http_dl_init(void)
{
    THREAD_CFG_T cfg;
    OPERATE_RET rt = OPRT_OK;

    if (s_inited) {
        return OPRT_OK;
    }

    memset(&s_st, 0, sizeof(s_st));
    s_st.state = HTTP_DL_IDLE;

    rt = tal_mutex_create_init(&s_lock);
    if (OPRT_OK != rt) {
        return rt;
    }
    rt = tal_semaphore_create_init(&s_sem, 0, 1);
    if (OPRT_OK != rt) {
        tal_mutex_release(s_lock);
        s_lock = NULL;
        return rt;
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.stackDepth = 8 * 1024; /* 项目铁律：8KB 栈 + PSRAM 栈 */
    cfg.priority = THREAD_PRIO_2;
    cfg.thrdname = "http_dl";
    cfg.psram_mode = 1;

    rt = tal_thread_create_and_start(&s_thrd, NULL, NULL, __dl_thread, NULL, &cfg);
    if (OPRT_OK != rt) {
        tal_semaphore_release(s_sem);
        s_sem = NULL;
        tal_mutex_release(s_lock);
        s_lock = NULL;
        return rt;
    }

    s_inited = true;
    PR_NOTICE("DL engine ready dir=%s", HTTP_DL_DIR);

    return OPRT_OK;
}

int http_dl_start(const char *url)
{
    if (!s_inited || NULL == s_lock) {
        return OPRT_COM_ERROR;
    }
    if (NULL == url || 0 != strncmp(url, "http://", 7) || strlen(url) > HTTP_DL_URL_MAX) {
        return OPRT_INVALID_PARM;
    }
    if (NET_APP_ONLINE != net_app_state()) {
        return OPRT_COM_ERROR; /* UI 已先提示，这里兜底 */
    }
    if (s_job_pending) {
        return OPRT_COM_ERROR;
    }

    s_stop = false;
    snprintf(s_url, sizeof(s_url), "%s", url);
    s_job_pending = true;
    tal_semaphore_post(s_sem);

    return OPRT_OK;
}

void http_dl_stop(void)
{
    s_stop = true;
}

bool http_dl_status(HTTP_DL_STATUS_T *out)
{
    if (NULL == out || NULL == s_lock) {
        return false;
    }
    tal_mutex_lock(s_lock);
    *out = s_st;
    tal_mutex_unlock(s_lock);

    return true;
}

/* "完成未看"簿记读写（口径见 http_dl.h）：与 __st 同锁，引擎线程置位/
 * UI 线程读写无竞态。未初始化时恒"无"（引擎不可用本就无下载可言） */
bool http_dl_has_unseen_done(void)
{
    bool unseen = false;

    if (NULL == s_lock) {
        return false;
    }
    tal_mutex_lock(s_lock);
    unseen = s_done_unseen;
    tal_mutex_unlock(s_lock);

    return unseen;
}

void http_dl_mark_done_seen(void)
{
    if (NULL == s_lock) {
        return;
    }
    tal_mutex_lock(s_lock);
    s_done_unseen = false;
    tal_mutex_unlock(s_lock);
}

bool http_dl_busy(void)
{
    HTTP_DL_STATUS_T st;

    if (!http_dl_status(&st)) {
        return false;
    }

    return (HTTP_DL_CONNECT == st.state || HTTP_DL_RUN == st.state);
}
