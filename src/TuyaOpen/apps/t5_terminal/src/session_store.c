/**
 * @file session_store.c
 * @brief v0.9 S1.1 会话表：单条 KV "sess_list" 存文本，字段用 '|' 分隔
 *
 * 格式（v2，每条会话可带自己的口令）：
 *   v2\n
 *   <proto>|<port>|<name>|<host>|<user>|<pass>\n   ×N（第一行最新，最多 8 行）
 * 口令字段做百分号转义（%25 / %7C / %0A / %0D / %09），避免分隔符被口令破坏。
 * 兼容读 v1（无第 6 字段）：该会话按"口令未设置"处理，主机等字段照常保留。
 *
 * 只在 LVGL 线程调用；写入是同步的（8 条记录 < 1 KB，KV 内部按块写）。
 */

#include "session_store.h"
#include "cfg_store.h" /* 阶段2-B：vnc_pass / ssh_cfg 含口令，属凭据读取收口 */
#include "tal_api.h"
#include "tal_kv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KV_KEY  "sess_list"
#define KV_HEAD "v2"
#define RECORD_MAX 360
#define BUF_LEN (16 + SESSION_MAX * (RECORD_MAX + 1))

static SESSION_T s_items[SESSION_MAX];
static int s_count = 0;
static bool s_loaded = false;
static char s_buf[BUF_LEN];

/* ---------- 工具 ---------- */

/* 分隔符与换行会让文本格式错位，统一替换成空格 */
static void sanitize(char *s)
{
    for (; s != NULL && *s != '\0'; s++) {
        if (*s == '|' || *s == '\n' || *s == '\r' || *s == '\t') {
            *s = ' ';
        }
    }
}

static void copy_field(char *dst, size_t len, const char *src)
{
    if (NULL == dst || len < 2) {
        return;
    }
    if (NULL == src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, len, "%s", src);
    sanitize(dst);
}

/* ---------- 口令字段的百分号转义 ---------- */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }

    return -1;
}

/* 只转义会破坏文本格式的字符，其余原样保留（口令里的可打印字符不变） */
static void pct_encode(const char *src, char *dst, size_t len)
{
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;

    if (NULL == dst || len < 2) {
        return;
    }
    for (; NULL != src && '\0' != *src && o + 4 < len; src++) {
        unsigned char c = (unsigned char)*src;

        if ('%' == c || '|' == c || '\n' == c || '\r' == c || '\t' == c) {
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 0x0F];
        } else {
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
}

static void pct_decode(const char *src, char *dst, size_t len)
{
    size_t o = 0;

    if (NULL == dst || len < 2) {
        return;
    }
    while (NULL != src && '\0' != *src && o + 1 < len) {
        if ('%' == *src && '\0' != src[1] && '\0' != src[2]) {
            int hi = hex_val(src[1]);
            int lo = hex_val(src[2]);

            if (hi >= 0 && lo >= 0) {
                dst[o++] = (char)((hi << 4) | lo);
                src += 3;
                continue;
            }
        }
        dst[o++] = *src++;
    }
    dst[o] = '\0';
}

/* 把一行拆成最多 5 个字段，允许字段为空（不能用 strtok，它会吞空字段） */
static int split_record(char *line, char *out[], int max)
{
    int n = 0;
    char *p = line;

    while (n < max) {
        out[n++] = p;
        p = strchr(p, '|');
        if (NULL == p) {
            break;
        }
        *p = '\0';
        p++;
    }

    return n;
}

static void store_load(void)
{
    static char val[BUF_LEN + 1]; /* 会话表整串（含每条会话口令），走 cfg_store */
    size_t len = 0;
    char *p = NULL;
    char *nl = NULL;
    int ver = 1;

    s_loaded = true;
    s_count = 0;

    val[0] = '\0';
    if (CFG_STORE_OK != cfg_store_get_cred(KV_KEY, val, sizeof(val), &len) || 0 == len) {
        return;
    }
    /* 头行 v1 / v2；v2 起每行多一个口令字段 */
    if (len < 2 || 'v' != val[0]) {
        PR_ERR("SESS: bad kv header, reset list");
        return;
    }
    ver = atoi(val + 1);
    if (ver < 1 || ver > 2) {
        PR_ERR("SESS: unknown kv version %d, reset list", ver);
        return;
    }

    /* KV 解密后末尾已补 '\0'，直接按文本切行 */
    nl = strchr(val, '\n');
    if (NULL == nl) {
        return;
    }
    p = nl + 1;

    while ('\0' != *p && s_count < SESSION_MAX) {
        char *f[6] = {0};
        int nf = 0;
        long port = 0;
        SESSION_T *it = NULL;

        nl = strchr(p, '\n');
        if (NULL != nl) {
            *nl = '\0';
        }
        nf = split_record(p, f, (ver >= 2) ? 6 : 5);
        if (nf < 5 || '\0' == f[3][0]) {
            /* 坏行（字段缺失或 host 为空）直接跳过，不影响其它记录 */
            if (NULL == nl) {
                break;
            }
            p = nl + 1;
            continue;
        }

        port = atol(f[1]);
        if (port < 0 || port > 65535) {
            port = 0;
        }

        it = &s_items[s_count];
        memset(it, 0, sizeof(*it));
        it->proto = (atoi(f[0]) == SESSION_PROTO_VNC) ? SESSION_PROTO_VNC : SESSION_PROTO_SSH;
        it->port = (uint16_t)port;
        copy_field(it->name, sizeof(it->name), f[2]);
        copy_field(it->host, sizeof(it->host), f[3]);
        copy_field(it->user, sizeof(it->user), f[4]);
        if (nf >= 6) {
            /* 口令字段单独解码，不做 sanitize（已用百分号转义保护） */
            pct_decode(f[5], it->pass, sizeof(it->pass));
        }
        if ('\0' == it->name[0]) {
            copy_field(it->name, sizeof(it->name), it->host);
        }
        s_count++;

        if (NULL == nl) {
            break;
        }
        p = nl + 1;
    }

    PR_NOTICE("SESS: loaded %d session(s), fmt v%d", s_count, ver);
}

static void store_save(void)
{
    int n = 0;

    if (s_count <= 0) {
        (void)cfg_store_set_cred(KV_KEY, NULL, 0); /* 空表 = 删除（整串含每条会话口令） */
        return;
    }

    n = snprintf(s_buf, sizeof(s_buf), "%s\n", KV_HEAD);
    for (int i = 0; i < s_count && n > 0 && (size_t)n < sizeof(s_buf); i++) {
        char ep[SESSION_PASS_LEN * 3 + 1];
        int w = 0;

        pct_encode(s_items[i].pass, ep, sizeof(ep));
        w = snprintf(s_buf + n, sizeof(s_buf) - (size_t)n, "%u|%u|%s|%s|%s|%s\n",
                     (unsigned)s_items[i].proto, (unsigned)s_items[i].port,
                     s_items[i].name, s_items[i].host, s_items[i].user, ep);

        if (w < 0 || (size_t)w >= sizeof(s_buf) - (size_t)n) {
            PR_ERR("SESS: kv buffer full at %d", i);
            break;
        }
        n += w;
    }
    /* 去掉末行换行，减小体积 */
    if (n > 0 && s_buf[n - 1] == '\n') {
        s_buf[n - 1] = '\0';
    }

    if (CFG_STORE_OK != cfg_store_set_cred(KV_KEY, s_buf, strlen(s_buf))) {
        PR_ERR("SESS: kv write failed");
    }
}

static int find_item(const SESSION_T *s)
{
    for (int i = 0; i < s_count; i++) {
        if (s_items[i].proto == s->proto && s_items[i].port == s->port &&
            0 == strcmp(s_items[i].host, s->host) && 0 == strcmp(s_items[i].user, s->user)) {
            return i;
        }
    }

    return -1;
}

/* ---------- 对外接口 ---------- */

int session_store_init(void)
{
    if (!s_loaded) {
        store_load();
    }

    return 0;
}

int session_store_count(void)
{
    (void)session_store_init();

    return s_count;
}

int session_store_get(int idx, SESSION_T *out)
{
    (void)session_store_init();
    if (NULL == out || idx < 0 || idx >= s_count) {
        return -1;
    }
    *out = s_items[idx];

    return 0;
}

int session_store_add(const SESSION_T *s)
{
    SESSION_T it;
    int idx = 0;

    (void)session_store_init();
    if (NULL == s || '\0' == s->host[0] ||
        (s->proto != SESSION_PROTO_SSH && s->proto != SESSION_PROTO_VNC)) {
        return -1;
    }

    memset(&it, 0, sizeof(it));
    it.proto = s->proto;
    it.port = s->port;
    copy_field(it.name, sizeof(it.name), s->name);
    copy_field(it.host, sizeof(it.host), s->host);
    copy_field(it.user, sizeof(it.user), s->user);
    /* 口令不做 sanitize：落盘时会百分号转义，原样保留才能连得上 */
    if (s->pass[0] != '\0') {
        snprintf(it.pass, sizeof(it.pass), "%s", s->pass);
    }
    if ('\0' == it.name[0]) {
        copy_field(it.name, sizeof(it.name), it.host);
    }

    idx = find_item(&it);
    if (idx >= 0) {
        /* 已存在：提升到最前，其余保持相对顺序 */
        memmove(&s_items[1], &s_items[0], sizeof(SESSION_T) * (size_t)idx);
        s_items[0] = it;
    } else {
        if (s_count == SESSION_MAX) {
            s_count--;
        }
        memmove(&s_items[1], &s_items[0], sizeof(SESSION_T) * (size_t)s_count);
        s_count++;
        s_items[0] = it;
    }

    store_save();

    return 0;
}

int session_store_remove(int idx)
{
    (void)session_store_init();
    if (idx < 0 || idx >= s_count) {
        return -1;
    }
    memmove(&s_items[idx], &s_items[idx + 1], sizeof(SESSION_T) * (size_t)(s_count - idx - 1));
    s_count--;
    store_save();

    return 0;
}

int session_store_touch(int idx)
{
    SESSION_T it;

    (void)session_store_init();
    if (idx < 0 || idx >= s_count) {
        return -1;
    }
    if (0 == idx) {
        return 0;
    }
    it = s_items[idx];
    memmove(&s_items[1], &s_items[0], sizeof(SESSION_T) * (size_t)idx);
    s_items[0] = it;
    store_save();

    return 0;
}

const char *session_store_proto_text(uint8_t proto)
{
    if (SESSION_PROTO_RDP == proto) {
        return "RDP";
    }
    return (SESSION_PROTO_VNC == proto) ? "VNC" : "SSH";
}

int session_store_cred(uint8_t proto, char *pass, uint32_t len, bool *use_key)
{
    size_t n = 0;
    char buf[257];
    char *line[5] = {0};
    int nl = 0;
    char *p = NULL;

    if (NULL == pass || len < 2) {
        return -1;
    }
    pass[0] = '\0';
    if (NULL != use_key) {
        *use_key = false;
    }

    /* RDP 走 xrdp 的 VNC 后端，凭据与 VNC 共用同一槽位 */
    if (SESSION_PROTO_VNC == proto || SESSION_PROTO_RDP == proto) {
        /* VNC 口令属凭据：经 cfg_store 读（二进制安全，无值返回非 0） */
        if (CFG_STORE_OK != cfg_store_get_cred("vnc_pass", buf, sizeof(buf), &n)) {
            return -1;
        }
        snprintf(pass, len, "%s", buf);
        return 0;
    }

    /* ssh_cfg 含 SSH 密码：整串属凭据，经 cfg_store 读 */
    if (CFG_STORE_OK != cfg_store_get_cred("ssh_cfg", buf, sizeof(buf), &n)) {
        return -1;
    }

    /* host\nport\nuser\npass\nuse_key */
    line[nl++] = buf;
    p = buf;
    while ('\0' != *p && nl < 5) {
        if ('\n' == *p) {
            *p = '\0';
            line[nl++] = p + 1;
        }
        p++;
    }
    if (nl >= 4) {
        snprintf(pass, len, "%s", line[3]);
    }
    if (nl >= 5 && NULL != use_key) {
        *use_key = (atoi(line[4]) != 0);
    }

    return 0;
}

int session_store_cred_for(const SESSION_T *s, char *pass, uint32_t len, bool *use_key)
{
    uint8_t proto = SESSION_PROTO_VNC;
    int rt = -1;

    if (NULL == pass || len < 2) {
        return -1;
    }
    if (NULL != s) {
        proto = s->proto;
    }

    rt = session_store_cred(proto, pass, len, use_key);
    if (NULL != s && '\0' != s->pass[0]) {
        snprintf(pass, len, "%s", s->pass);
        rt = 0;
    }

    return rt;
}
