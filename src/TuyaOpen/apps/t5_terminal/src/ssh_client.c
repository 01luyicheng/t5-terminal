/**
 * @file ssh_client.c
 * @brief P4 SSH-2.0 客户端实现
 *
 * 支持：ecdh-sha2-nistp256 密钥交换、ecdsa-sha2-nistp256 / rsa-sha2-256 主机密钥、
 * aes128-ctr 加密、hmac-sha2-256 完整性、password / publickey 认证、单 session 通道。
 */
#include "ssh_client.h"

#include "key_app.h"
#include "tal_api.h"
#include "tal_kv.h"
#include "tal_network.h"

#include "mbedtls/aes.h"
#include "mbedtls/asn1.h"
#include "mbedtls/base64.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/entropy.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/sha256.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/******************************************************************************
 *                                 常量与消息号
 ******************************************************************************/
#define SSH_MSG_DISCONNECT          1
#define SSH_MSG_IGNORE              2
#define SSH_MSG_UNIMPLEMENTED       3
#define SSH_MSG_DEBUG               4
#define SSH_MSG_SERVICE_REQUEST     5
#define SSH_MSG_SERVICE_ACCEPT      6
#define SSH_MSG_KEXINIT             20
#define SSH_MSG_NEWKEYS             21
#define SSH_MSG_KEX_ECDH_INIT       30
#define SSH_MSG_KEX_ECDH_REPLY      31
#define SSH_MSG_USERAUTH_REQUEST    50
#define SSH_MSG_USERAUTH_FAILURE    51
#define SSH_MSG_USERAUTH_SUCCESS    52
#define SSH_MSG_USERAUTH_BANNER     53
#define SSH_MSG_USERAUTH_EXT_INFO   55
#define SSH_MSG_USERAUTH_PK_OK      60
#define SSH_MSG_GLOBAL_REQUEST      80
#define SSH_MSG_REQUEST_SUCCESS     81
#define SSH_MSG_REQUEST_FAILURE     82
#define SSH_MSG_CHANNEL_OPEN        90
#define SSH_MSG_CHANNEL_OPEN_CONFIRMATION 91
#define SSH_MSG_CHANNEL_OPEN_FAILURE 92
#define SSH_MSG_CHANNEL_WINDOW_ADJUST 93
#define SSH_MSG_CHANNEL_DATA        94
#define SSH_MSG_CHANNEL_EXTENDED_DATA 95
#define SSH_MSG_CHANNEL_EOF         96
#define SSH_MSG_CHANNEL_CLOSE       97
#define SSH_MSG_CHANNEL_REQUEST     98
#define SSH_MSG_CHANNEL_SUCCESS     99
#define SSH_MSG_CHANNEL_FAILURE     100

#define SSH_VERSION_STRING  "SSH-2.0-T5Terminal_0.2"
/* 本 SDK 的 mbedTLS 编译选项未启用 CURVE25519（见 tuya_tls_config.h），
 * 因此改用同样被 OpenSSH 默认支持的 ecdh-sha2-nistp256。 */
#define SSH_KEX_ALGS        "ecdh-sha2-nistp256"
#define SSH_HOSTKEY_ALGS    "ecdsa-sha2-nistp256,rsa-sha2-256"
#define SSH_ENC_ALGS        "aes128-ctr"
#define SSH_MAC_ALGS        "hmac-sha2-256"
#define SSH_COMP_ALGS       "none"
#define SSH_KEX_INFO_TEXT   "ecdh-sha2-nistp256 / aes128-ctr / hmac-sha2-256"

#define SSH_RX_CAP      (8 * 1024)
#define SSH_TX_CAP      (8 * 1024)
#define SSH_SIGN_CAP    (512)
#define SSH_KDF_CAP     (256)
#define SSH_TX_HDR      (5)
#define SSH_TX_TAIL     (64)   /* padding + MAC 预留 */
#define SSH_WINDOW      (64 * 1024)
#define SSH_MAX_PKT     (32 * 1024)
#define SSH_SEND_CHUNK  (4 * 1024)
#define SSH_DEFAULT_PORT 22
#define SSH_IO_TIMEOUT_MS 500
#define SSH_HS_TIMEOUT_MS 30000
#define SSH_IDLE_TIMEOUT_MS 10000

#define SSH_KV_SEED "vmlkasdh93dlvlcy"
#define SSH_KV_KEY  "dflfuap134ddlduq"

/******************************************************************************
 *                                  全局状态
 ******************************************************************************/
typedef struct {
    mbedtls_aes_context aes_tx;
    mbedtls_aes_context aes_rx;
    mbedtls_md_context_t md_tx;
    mbedtls_md_context_t md_rx;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_context entropy;
} SSH_CRYPTO_T;

typedef struct {
    uint8_t *p;
    uint32_t len;
    uint32_t cap;
    int err;
} SSH_WR_T;

typedef struct {
    const uint8_t *p;
    uint32_t len;
    uint32_t off;
} SSH_RD_T;

static bool s_inited = false;
static volatile SSH_CLIENT_STATE_E s_state = SSH_ST_IDLE;
static volatile bool s_abort = false;
static volatile bool s_thread_alive = false;
static THREAD_HANDLE s_thread = NULL;
static SEM_HANDLE s_exit_sem = NULL;
static MUTEX_HANDLE s_tx_lock = NULL;

static SSH_CFG_T s_cfg;
static SSH_DATA_CB s_data_cb = NULL;

static SSH_CRYPTO_T *s_crypto = NULL;
static uint8_t *s_rx_buf = NULL;
static uint8_t *s_tx_buf = NULL;
static uint8_t *s_sign_buf = NULL;
static uint8_t *s_kdf_buf = NULL;

static int s_fd = -1;
static char s_last_error[128];
/* 与 s_last_error 同时刻写入的类别码：界面按枚举选文案/决定是否重连，
 * 不去匹配错误串里的英文（错误串只给人看日志） */
static volatile SSH_ERR_KIND_E s_err_kind = SSH_ERR_NONE;
static char s_hostkey_fp[80];
static char s_hostkey_type[24];
/* 本次连接是否第一次见该主机的密钥（__ssh_check_hostkey 写入，open 时清零） */
static bool s_hostkey_new = false;

static volatile uint32_t s_rx_bytes = 0;
static uint32_t s_tcp_ms = 0;
static uint32_t s_hs_ms = 0;
static uint32_t s_first_byte_ms = 0;
static uint32_t s_hs_start = 0;
static uint32_t s_shell_time = 0;
static int s_last_auth = 0;

/* 传输层 */
static uint32_t s_tx_seq = 0;
static uint32_t s_rx_seq = 0;
static bool s_enc_on = false;
static bool s_dec_on = false;
static bool s_mac_tx_on = false;
static bool s_mac_rx_on = false;
static size_t s_tx_nc_off = 0;
static size_t s_rx_nc_off = 0;
static uint8_t s_iv_c2s[16];
static uint8_t s_iv_s2c[16];
static uint8_t s_tx_stream[16];
static uint8_t s_rx_stream[16];
static uint8_t s_mac_key_tx[32];
static uint8_t s_mac_key_rx[32];

/* 密钥交换中间数据 */
static char s_v_c[32];
static char s_v_s[256];
static uint8_t s_i_c[512];
static uint32_t s_i_c_len = 0;
static uint8_t s_i_s[2048];
static uint32_t s_i_s_len = 0;
static uint8_t s_k_s[1024];
static uint32_t s_k_s_len = 0;
static uint8_t s_session_id[32];
static uint8_t s_k_mpint[40];
static uint32_t s_k_mpint_len = 0;

/* 通道 */
static uint32_t s_remote_chan = 0;
static bool s_chan_open = false;   /* 服务器分配的 channel id 可以是 0，不能用 0 判断是否已打开 */
static volatile uint32_t s_remote_window = 0;
static uint32_t s_remote_maxpkt = 0;
static uint32_t s_local_window = 0;  /* 本端剩余接收窗口，低于一半时补发 msg 93 */

/******************************************************************************
 *                                  基础工具
 ******************************************************************************/
static uint32_t __ssh_now(void)
{
    return (uint32_t)tal_system_get_millisecond();
}

static uint32_t __ssh_rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void __wr_init(SSH_WR_T *w, uint8_t *p, uint32_t cap)
{
    w->p = p;
    w->len = 0;
    w->cap = cap;
    w->err = 0;
}

static void __wr_bytes(SSH_WR_T *w, const void *data, uint32_t len)
{
    if (w->err) {
        return;
    }
    if (w->len + len > w->cap) {
        w->err = -1;
        return;
    }
    memcpy(w->p + w->len, data, len);
    w->len += len;
}

static void __wr_u8(SSH_WR_T *w, uint8_t v)
{
    __wr_bytes(w, &v, 1);
}

static void __wr_u32(SSH_WR_T *w, uint32_t v)
{
    uint8_t b[4];

    b[0] = (uint8_t)(v >> 24);
    b[1] = (uint8_t)(v >> 16);
    b[2] = (uint8_t)(v >> 8);
    b[3] = (uint8_t)v;
    __wr_bytes(w, b, 4);
}

static void __wr_str(SSH_WR_T *w, const void *data, uint32_t len)
{
    __wr_u32(w, len);
    __wr_bytes(w, data, len);
}

static void __wr_cstr(SSH_WR_T *w, const char *s)
{
    __wr_str(w, s, (uint32_t)strlen(s));
}

static int __rd_u32(SSH_RD_T *r, uint32_t *v)
{
    /* 减法比较：off+4 可能回绕，改用 n > len - off 形式防 32 位溢出 */
    if (4 > r->len - r->off) {
        return -1;
    }
    *v = __ssh_rd32(r->p + r->off);
    r->off += 4;
    return 0;
}

static int __rd_str(SSH_RD_T *r, const uint8_t **data, uint32_t *len)
{
    uint32_t n;

    if (0 != __rd_u32(r, &n)) {
        return -1;
    }
    /* off + n 会被恶意 n 回绕绕过上界检查，改用减法比较防越界读/DoS */
    if (n > r->len - r->off) {
        return -1;
    }
    *data = r->p + r->off;
    *len = n;
    r->off += n;
    return 0;
}

static int __rd_mpi(SSH_RD_T *r, mbedtls_mpi *x)
{
    const uint8_t *data = NULL;
    uint32_t len = 0;

    if (0 != __rd_str(r, &data, &len)) {
        return -1;
    }
    if (0 != mbedtls_mpi_read_binary(x, data, len)) {
        return -1;
    }
    return 0;
}

static bool __name_list_has(const uint8_t *list, uint32_t len, const char *name)
{
    uint32_t i = 0;
    size_t nlen = strlen(name);

    while (i < len) {
        uint32_t j = i;

        while (j < len && ',' != list[j]) {
            j++;
        }
        if ((size_t)(j - i) == nlen && 0 == memcmp(list + i, name, nlen)) {
            return true;
        }
        i = j + 1;
    }
    return false;
}

static void __ssh_set_err_v(SSH_ERR_KIND_E kind, const char *fmt, va_list ap)
{
    vsnprintf(s_last_error, sizeof(s_last_error), fmt, ap);
    s_err_kind = kind;

    PR_ERR("ssh error: %s", s_last_error);
    s_state = SSH_ST_ERROR;
}

/* 显式类别：网络断开、指纹不符、认证被拒、服务器主动拒绝等"界面需要区别
 * 对待"的失败用它；协议/解析/内存类失败走下面的默认类别 */
static void __ssh_set_err_k(SSH_ERR_KIND_E kind, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    __ssh_set_err_v(kind, fmt, ap);
    va_end(ap);
}

/* 大多数调用点（解析失败、算法不支持、加解密/内存错误）都是协议类 */
static void __ssh_set_err(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    __ssh_set_err_v(SSH_ERR_PROTO, fmt, ap);
    va_end(ap);
}

/******************************************************************************
 *                              加解密 / 完整性
 ******************************************************************************/
static int __ssh_hmac(mbedtls_md_context_t *ctx, const uint8_t *key, uint32_t seq,
                      const uint8_t *data, uint32_t len, uint8_t *out)
{
    uint8_t hdr[4];

    hdr[0] = (uint8_t)(seq >> 24);
    hdr[1] = (uint8_t)(seq >> 16);
    hdr[2] = (uint8_t)(seq >> 8);
    hdr[3] = (uint8_t)seq;

    if (0 != mbedtls_md_hmac_starts(ctx, key, 32) ||
        0 != mbedtls_md_hmac_update(ctx, hdr, 4) ||
        0 != mbedtls_md_hmac_update(ctx, data, len) ||
        0 != mbedtls_md_hmac_finish(ctx, out)) {
        return -1;
    }
    return 0;
}

/**
 * @brief 把 ECDH 共享值（mpi，天然大端）导出为定长大端字节
 *
 * ecdh-sha2-nistp256 的 K 是 P-256 上共享点的 x 坐标，RFC 5656 要求
 * 按 32 字节定长编码后作为 mpint；短于 32 字节时高位补 0。
 */
static int __ecdh_secret_to_be(const mbedtls_mpi *z, uint8_t *be, uint32_t bytes, uint32_t *len)
{
    if (0 != mbedtls_mpi_write_binary(z, be, bytes)) {
        return -1;
    }
    *len = bytes;
    return 0;
}

/**
 * @brief 按 mpint 规则编码：去前导零，最高位为 1 时补 0x00
 * @return 编码后总长度（含 4 字节长度字段）
 */
static uint32_t __ssh_mpint_encode(uint8_t *out, const uint8_t *be, uint32_t len)
{
    uint32_t i = 0;
    uint32_t n;

    while (i + 1 < len && 0x00 == be[i]) {
        i++;
    }
    n = len - i;

    if (n > 0 && (be[i] & 0x80)) {
        out[0] = 0;
        out[1] = 0;
        out[2] = 0;
        out[3] = (uint8_t)(n + 1);
        out[4] = 0x00;
        memcpy(out + 5, be + i, n);
        return n + 5;
    }

    out[0] = 0;
    out[1] = 0;
    out[2] = 0;
    out[3] = (uint8_t)n;
    memcpy(out + 4, be + i, n);
    return n + 4;
}

/******************************************************************************
 *                              网络收发 / 包层
 ******************************************************************************/
/* 临时调试：把交换哈希的每个输入分块 base64 打到日志，便于在主机上离线复算。
 * 定位完成后删除（宏设为 0 即可，编译器会优化掉）。 */
#define SSH_HASH_DEBUG 0

#if SSH_HASH_DEBUG
static void __ssh_dbg_b64(const char *tag, const uint8_t *d, uint32_t n)
{
    char b64[224];
    size_t o = 0;
    uint32_t i = 0;

    while (i < n || 0 == i) {
        uint32_t chunk = (n - i > 160) ? 160 : (n - i);
        o = 0;
        if (0 != mbedtls_base64_encode((unsigned char *)b64, sizeof(b64), &o,
                                       d + i, chunk)) {
            return;
        }
        b64[o] = '\0';
        PR_NOTICE("HDBG %s[%u/%u]=%s", tag, i, n, b64);
        if (0 == n) {
            break;
        }
        i += chunk;
    }
}
#endif

static uint8_t *__ssh_payload_area(uint32_t *cap)
{
    *cap = SSH_TX_CAP - SSH_TX_HDR - SSH_TX_TAIL;
    return s_tx_buf + SSH_TX_HDR;
}

static int __ssh_send_raw(const void *buf, uint32_t len)
{
    uint32_t sent = 0;

    while (sent < len) {
        int n = tal_net_send(s_fd, (const uint8_t *)buf + sent, (size_t)(len - sent));

        if (n <= 0) {
            __ssh_set_err_k(SSH_ERR_NETWORK, "tcp send failed");
            return OPRT_COM_ERROR;
        }
        sent += (uint32_t)n;
    }
    return OPRT_OK;
}

static int __ssh_read_exact(uint8_t *dst, uint32_t n, uint32_t timeout_ms)
{
    uint32_t got = 0;
    uint32_t start = __ssh_now();

    while (got < n) {
        int r;

        if (s_abort) {
            return OPRT_COM_ERROR;
        }

        r = tal_net_recv(s_fd, dst + got, (size_t)(n - got));
        if (r > 0) {
            got += (uint32_t)r;
            continue;
        }
        if (0 == r) {
            __ssh_set_err_k(SSH_ERR_NETWORK, "peer closed connection");
            return OPRT_COM_ERROR;
        }
        /* recv 超时（socket 设了 500 ms），未到总超时就继续等 */
        if ((__ssh_now() - start) >= timeout_ms) {
            if (got > 0) {
                /* 半包状态下超时无法重新对齐字节流，只能按连接异常处理 */
                __ssh_set_err_k(SSH_ERR_NETWORK, "packet timeout after %u bytes",
                                (unsigned int)got);
                return OPRT_COM_ERROR;
            }
            return OPRT_TIMEOUT;
        }
    }
    return OPRT_OK;
}

/**
 * @brief 用当前 tx 缓冲里的 payload 组装并发送一个 SSH 包
 * @param[in] plen payload 长度（payload 必须写在 s_tx_buf + 5）
 */
static int __ssh_packet_commit(uint32_t plen)
{
    uint8_t *p = s_tx_buf;
    uint32_t bs;
    uint32_t pad;
    uint32_t body;
    uint8_t mac[32];
    int rt;

    if (plen > (uint32_t)(SSH_TX_CAP - SSH_TX_HDR - SSH_TX_TAIL)) {
        return OPRT_INVALID_PARM;
    }

    bs = s_enc_on ? 16 : 8;
    pad = bs - ((plen + 5) % bs);
    if (pad < 4) {
        pad += bs;
    }

    body = 1 + plen + pad; /* packet_length：padding_length + payload + padding */
    if (4 + body + (s_mac_tx_on ? 32 : 0) > SSH_TX_CAP) {
        return OPRT_INVALID_PARM;
    }

    p[0] = (uint8_t)(body >> 24);
    p[1] = (uint8_t)(body >> 16);
    p[2] = (uint8_t)(body >> 8);
    p[3] = (uint8_t)body;
    p[4] = (uint8_t)pad;

    if (0 != mbedtls_ctr_drbg_random(&s_crypto->drbg, p + 5 + plen, pad)) {
        __ssh_set_err("rng failed for padding");
        return OPRT_COM_ERROR;
    }

    /* MAC 覆盖明文整包（包含 length 字段），必须在加密前算好 */
    if (s_mac_tx_on) {
        if (0 != __ssh_hmac(&s_crypto->md_tx, s_mac_key_tx, s_tx_seq, p, 4 + body, mac)) {
            __ssh_set_err("tx hmac failed");
            return OPRT_COM_ERROR;
        }
    }

    /* 加密覆盖整包：4 字节 packet_length 也要加密（RFC 4253 §6.3） */
    if (s_enc_on) {
        if (0 != mbedtls_aes_crypt_ctr(&s_crypto->aes_tx, 4 + body, &s_tx_nc_off,
                                       s_iv_c2s, s_tx_stream, p, p)) {
            __ssh_set_err("tx encrypt failed");
            return OPRT_COM_ERROR;
        }
    }

    if (s_mac_tx_on) {
        memcpy(p + 4 + body, mac, 32);
    }

    rt = __ssh_send_raw(p, 4 + body + (s_mac_tx_on ? 32 : 0));
    if (OPRT_OK != rt) {
        return rt;
    }

    s_tx_seq++;
    return OPRT_OK;
}

static int __ssh_send_packet(uint32_t plen)
{
    int rt;

    tal_mutex_lock(s_tx_lock);
    rt = __ssh_packet_commit(plen);
    tal_mutex_unlock(s_tx_lock);
    return rt;
}

static int __ssh_recv_packet(uint8_t **payload, uint32_t *plen, uint32_t timeout_ms)
{
    uint8_t *p = s_rx_buf;
    uint32_t pklen;
    uint32_t pad;
    int rt;

    /* 加密开启后 packet_length 也在密文里，必须先解出第一个分组才能知道包长。
     * aes128-ctr 的整包长度恒为 16 的倍数，因此先读 16 字节再解密是安全的。 */
    if (s_dec_on) {
        rt = __ssh_read_exact(p, 16, timeout_ms);
        if (OPRT_OK != rt) {
            return rt;
        }
        if (0 != mbedtls_aes_crypt_ctr(&s_crypto->aes_rx, 16, &s_rx_nc_off,
                                       s_iv_s2c, s_rx_stream, p, p)) {
            __ssh_set_err("rx decrypt failed");
            return OPRT_COM_ERROR;
        }
    } else {
        rt = __ssh_read_exact(p, 4, timeout_ms);
        if (OPRT_OK != rt) {
            return rt;
        }
    }

    pklen = __ssh_rd32(p);
    if (pklen < 5 || pklen > (uint32_t)(SSH_RX_CAP - 4 - 32)) {
        __ssh_set_err("bad packet length %u", (unsigned int)pklen);
        return OPRT_COM_ERROR;
    }
    if (s_dec_on && ((4 + pklen) < 16 || 0 != ((4 + pklen) & 0x0F))) {
        __ssh_set_err("bad encrypted packet length %u", (unsigned int)pklen);
        return OPRT_COM_ERROR;
    }

    if (s_dec_on) {
        uint32_t rest = 4 + pklen - 16;

        if (rest > 0) {
            rt = __ssh_read_exact(p + 16, rest, timeout_ms);
            if (OPRT_OK != rt) {
                return rt;
            }
            if (0 != mbedtls_aes_crypt_ctr(&s_crypto->aes_rx, rest, &s_rx_nc_off,
                                           s_iv_s2c, s_rx_stream, p + 16, p + 16)) {
                __ssh_set_err("rx decrypt failed");
                return OPRT_COM_ERROR;
            }
        }
    } else {
        rt = __ssh_read_exact(p + 4, pklen, timeout_ms);
        if (OPRT_OK != rt) {
            return rt;
        }
    }

    if (s_mac_rx_on) {
        uint8_t mac[32];
        uint8_t calc[32];

        rt = __ssh_read_exact(mac, 32, timeout_ms);
        if (OPRT_OK != rt) {
            return rt;
        }
        if (0 != __ssh_hmac(&s_crypto->md_rx, s_mac_key_rx, s_rx_seq,
                            p, 4 + pklen, calc)) {
            __ssh_set_err("rx hmac failed");
            return OPRT_COM_ERROR;
        }
        if (0 != memcmp(mac, calc, 32)) {
            __ssh_set_err("packet mac mismatch");
            return OPRT_COM_ERROR;
        }
    }

    s_rx_seq++;

    pad = p[4];
    /* pklen>=5 保证 pklen-2 不下溢；padding_length 自身 +1 字节 payload 必须放得下 */
    if (pad > pklen - 2) {
        __ssh_set_err("bad padding length %u", (unsigned int)pad);
        return OPRT_COM_ERROR;
    }

    *payload = p + 5;
    *plen = pklen - pad - 1;
    return OPRT_OK;
}

/******************************************************************************
 *                               版本与 KEXINIT
 ******************************************************************************/
static int __ssh_do_version(void)
{
    char line[256];
    bool got = false;
    int rt;

    s_hs_start = __ssh_now();

    rt = __ssh_send_raw(SSH_VERSION_STRING "\r\n", (uint32_t)strlen(SSH_VERSION_STRING) + 2);
    if (OPRT_OK != rt) {
        return rt;
    }

    while (!got) {
        uint32_t i = 0;
        uint32_t start = __ssh_now();

        for (;;) {
            uint8_t ch;

            rt = __ssh_read_exact(&ch, 1, SSH_HS_TIMEOUT_MS);
            if (OPRT_OK != rt) {
                __ssh_set_err_k(SSH_ERR_NETWORK, "version exchange timeout");
                return rt;
            }
            if ('\n' == ch) {
                break;
            }
            if ('\r' == ch) {
                continue;
            }
            if (i + 1 < sizeof(line)) {
                line[i++] = (char)ch;
            }
            if ((__ssh_now() - start) > SSH_HS_TIMEOUT_MS) {
                __ssh_set_err("version line too long");
                return OPRT_TIMEOUT;
            }
        }
        line[i] = '\0';

        /* 服务器可能先发欢迎行，跳过直到 SSH- 开头的版本行 */
        if (0 == strncmp(line, "SSH-2.0-", 8) || 0 == strncmp(line, "SSH-1.99-", 9)) {
            got = true;
        } else if ('\0' != line[0]) {
            PR_NOTICE("server banner: %s", line);
        }
    }

    snprintf(s_v_c, sizeof(s_v_c), "%s", SSH_VERSION_STRING);
    snprintf(s_v_s, sizeof(s_v_s), "%s", line);
    PR_NOTICE("ssh version: cv=%s sv=%s", s_v_c, s_v_s);
    return OPRT_OK;
}

static int __ssh_do_kexinit(void)
{
    uint8_t *pl = NULL;
    uint32_t plen = 0;
    uint32_t cap;
    SSH_WR_T w;
    SSH_RD_T r;
    const uint8_t *kex = NULL;
    const uint8_t *hostkey = NULL;
    const uint8_t *enc_c2s = NULL;
    const uint8_t *enc_s2c = NULL;
    const uint8_t *mac_c2s = NULL;
    const uint8_t *mac_s2c = NULL;
    const uint8_t *comp_c2s = NULL;
    const uint8_t *comp_s2c = NULL;
    uint32_t kex_len = 0;
    uint32_t hostkey_len = 0;
    uint32_t enc_c2s_len = 0;
    uint32_t enc_s2c_len = 0;
    uint32_t mac_c2s_len = 0;
    uint32_t mac_s2c_len = 0;
    uint32_t comp_c2s_len = 0;
    uint32_t comp_s2c_len = 0;
    uint32_t i;
    int rt;

    /* 构造并保存 I_C */
    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_KEXINIT);
    {
        uint8_t cookie[16];

        if (0 != mbedtls_ctr_drbg_random(&s_crypto->drbg, cookie, sizeof(cookie))) {
            __ssh_set_err("rng failed for cookie");
            return OPRT_COM_ERROR;
        }
        __wr_bytes(&w, cookie, sizeof(cookie));
    }
    __wr_cstr(&w, SSH_KEX_ALGS);
    __wr_cstr(&w, SSH_HOSTKEY_ALGS);
    __wr_cstr(&w, SSH_ENC_ALGS);
    __wr_cstr(&w, SSH_ENC_ALGS);
    __wr_cstr(&w, SSH_MAC_ALGS);
    __wr_cstr(&w, SSH_MAC_ALGS);
    __wr_cstr(&w, SSH_COMP_ALGS);
    __wr_cstr(&w, SSH_COMP_ALGS);
    __wr_str(&w, "", 0);
    __wr_str(&w, "", 0);
    __wr_u8(&w, 0);  /* first_kex_packet_follows */
    __wr_u32(&w, 0); /* reserved */

    if (w.err || w.len > sizeof(s_i_c)) {
        __ssh_set_err("build kexinit overflow");
        return OPRT_COM_ERROR;
    }
    memcpy(s_i_c, w.p, w.len);
    s_i_c_len = w.len;

    rt = __ssh_send_packet(w.len);
    if (OPRT_OK != rt) {
        return rt;
    }

    /* 收 I_S，必须也是 KEXINIT */
    for (i = 0; i < 3; i++) {
        rt = __ssh_recv_packet(&pl, &plen, SSH_HS_TIMEOUT_MS);
        if (OPRT_OK != rt) {
            __ssh_set_err_k(SSH_ERR_NETWORK, "wait kexinit failed");
            return rt;
        }
        if (SSH_MSG_DISCONNECT == pl[0]) {
            __ssh_set_err_k(SSH_ERR_REFUSED, "server disconnect during kexinit");
            return OPRT_COM_ERROR;
        }
        if (SSH_MSG_KEXINIT == pl[0]) {
            break;
        }
    }
    if (i >= 3) {
        __ssh_set_err("kexinit not received");
        return OPRT_COM_ERROR;
    }

    if (plen < 36) {
        __ssh_set_err("server kexinit too small (%u)", (unsigned int)plen);
        return OPRT_COM_ERROR;
    }
    if (plen > sizeof(s_i_s)) {
        /* OpenSSH 默认算法列表很长，缓冲不够时这里会直接失败（需与 s_i_s 容量同步） */
        __ssh_set_err("server kexinit too large (%u > %u)", (unsigned int)plen,
                      (unsigned int)sizeof(s_i_s));
        return OPRT_COM_ERROR;
    }
    memcpy(s_i_s, pl, plen);
    s_i_s_len = plen;

    /* 解析服务器 name-list：cookie 是 16 字节原始随机数据，不带长度前缀 */
    r.p = s_i_s + 1;
    r.len = s_i_s_len - 1;
    r.off = 16;

    if (0 != __rd_str(&r, &kex, &kex_len) ||
        0 != __rd_str(&r, &hostkey, &hostkey_len) ||
        0 != __rd_str(&r, &enc_c2s, &enc_c2s_len) ||
        0 != __rd_str(&r, &enc_s2c, &enc_s2c_len) ||
        0 != __rd_str(&r, &mac_c2s, &mac_c2s_len) ||
        0 != __rd_str(&r, &mac_s2c, &mac_s2c_len) ||
        0 != __rd_str(&r, &comp_c2s, &comp_c2s_len) ||
        0 != __rd_str(&r, &comp_s2c, &comp_s2c_len)) {
        __ssh_set_err("parse kexinit failed");
        return OPRT_COM_ERROR;
    }

    if (!__name_list_has(kex, kex_len, SSH_KEX_ALGS)) {
        __ssh_set_err("kex not supported by server");
        return OPRT_COM_ERROR;
    }
    if (!__name_list_has(enc_c2s, enc_c2s_len, SSH_ENC_ALGS) ||
        !__name_list_has(enc_s2c, enc_s2c_len, SSH_ENC_ALGS)) {
        __ssh_set_err("aes128-ctr not supported by server");
        return OPRT_COM_ERROR;
    }
    if (!__name_list_has(mac_c2s, mac_c2s_len, SSH_MAC_ALGS) ||
        !__name_list_has(mac_s2c, mac_s2c_len, SSH_MAC_ALGS)) {
        __ssh_set_err("hmac-sha2-256 not supported by server");
        return OPRT_COM_ERROR;
    }
    if (!__name_list_has(comp_c2s, comp_c2s_len, SSH_COMP_ALGS) ||
        !__name_list_has(comp_s2c, comp_s2c_len, SSH_COMP_ALGS)) {
        __ssh_set_err("none compression not supported by server");
        return OPRT_COM_ERROR;
    }
    if (!__name_list_has(hostkey, hostkey_len, "ecdsa-sha2-nistp256") &&
        !__name_list_has(hostkey, hostkey_len, "rsa-sha2-256")) {
        __ssh_set_err("no supported host key algorithm");
        return OPRT_COM_ERROR;
    }

    PR_NOTICE("kex negotiated: %s / %s / %s", SSH_KEX_ALGS, SSH_ENC_ALGS, SSH_MAC_ALGS);
    return OPRT_OK;
}

/******************************************************************************
 *                               ECDH 与验签
 ******************************************************************************/
static int __ssh_parse_ecdsa_sig(const uint8_t *sig, uint32_t len,
                                 mbedtls_mpi *r, mbedtls_mpi *s)
{
    unsigned char *p = (unsigned char *)sig;
    const unsigned char *end = sig + len;
    size_t seq_len = 0;

    /* 标准 RFC 5656：string 内是 Ecdsa-Sig-Value 的 DER */
    if (0 == mbedtls_asn1_get_tag(&p, end, &seq_len,
                                  MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) &&
        0 == mbedtls_asn1_get_mpi(&p, end, r) &&
        0 == mbedtls_asn1_get_mpi(&p, end, s)) {
        return 0;
    }

    /* 兼容两段 mpint 的写法：string(r) + string(s) */
    {
        SSH_RD_T rr;
        const uint8_t *b1 = NULL;
        const uint8_t *b2 = NULL;
        uint32_t l1 = 0;
        uint32_t l2 = 0;

        rr.p = sig;
        rr.len = len;
        rr.off = 0;
        if (0 != __rd_str(&rr, &b1, &l1) || 0 != __rd_str(&rr, &b2, &l2)) {
            return -1;
        }
        if (0 != mbedtls_mpi_read_binary(r, b1, l1) ||
            0 != mbedtls_mpi_read_binary(s, b2, l2)) {
            return -1;
        }
    }
    return 0;
}

static int __ssh_verify_rsa(const mbedtls_mpi *n, const mbedtls_mpi *e,
                            const uint8_t *hash, const uint8_t *sig, uint32_t sig_len)
{
    mbedtls_pk_context pk;
    int ret;

    mbedtls_pk_init(&pk);
    ret = mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA));
    if (0 != ret) {
        mbedtls_pk_free(&pk);
        return OPRT_COM_ERROR;
    }

    ret = mbedtls_rsa_import(mbedtls_pk_rsa(pk), n, NULL, NULL, NULL, e);
    if (0 != ret) {
        mbedtls_pk_free(&pk);
        return OPRT_COM_ERROR;
    }

    /* ssh-rsa / rsa-sha2-256 都是 PKCS#1 v1.5 + SHA256 */
    ret = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, 32, sig, sig_len);
    mbedtls_pk_free(&pk);

    return (0 == ret) ? OPRT_OK : OPRT_COM_ERROR;
}

static int __ssh_verify_signature(const uint8_t *ks, uint32_t ks_len,
                                  const uint8_t *sig_blob, uint32_t sig_blob_len,
                                  const uint8_t *hash, uint32_t hash_len)
{
    SSH_RD_T r;
    SSH_RD_T sr;
    const uint8_t *type = NULL;
    const uint8_t *curve = NULL;
    const uint8_t *q = NULL;
    const uint8_t *alg = NULL;
    const uint8_t *sig = NULL;
    uint32_t type_len = 0;
    uint32_t curve_len = 0;
    uint32_t q_len = 0;
    uint32_t alg_len = 0;
    uint32_t sig_len = 0;
    mbedtls_ecp_group grp;
    mbedtls_ecp_point pt;
    mbedtls_mpi r_mpi;
    mbedtls_mpi s_mpi;
    mbedtls_mpi e_mpi;
    mbedtls_mpi n_mpi;
    uint8_t dig[32];
    int rt = OPRT_COM_ERROR;

    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&pt);
    mbedtls_mpi_init(&r_mpi);
    mbedtls_mpi_init(&s_mpi);
    mbedtls_mpi_init(&e_mpi);
    mbedtls_mpi_init(&n_mpi);

    r.p = ks;
    r.len = ks_len;
    r.off = 0;
    if (0 != __rd_str(&r, &type, &type_len) || type_len > 23) {
        __ssh_set_err("bad host key blob");
        goto out;
    }
    snprintf(s_hostkey_type, sizeof(s_hostkey_type), "%.*s", (int)type_len,
             (const char *)type);

    sr.p = sig_blob;
    sr.len = sig_blob_len;
    sr.off = 0;
    if (0 != __rd_str(&sr, &alg, &alg_len) || 0 != __rd_str(&sr, &sig, &sig_len)) {
        __ssh_set_err("bad signature blob");
        goto out;
    }

    if (19 == alg_len && 0 == memcmp(alg, "ecdsa-sha2-nistp256", 19)) {
        if (19 != type_len || 0 != memcmp(type, "ecdsa-sha2-nistp256", 19)) {
            __ssh_set_err("host key type mismatch");
            goto out;
        }
        if (0 != __rd_str(&r, &curve, &curve_len) ||
            0 != __rd_str(&r, &q, &q_len)) {
            __ssh_set_err("bad ecdsa host key");
            goto out;
        }
        if (0 != mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) ||
            0 != mbedtls_ecp_point_read_binary(&grp, &pt, q, q_len) ||
            0 != mbedtls_ecp_check_pubkey(&grp, &pt)) {
            __ssh_set_err("bad ecdsa public point");
            goto out;
        }
        if (0 != __ssh_parse_ecdsa_sig(sig, sig_len, &r_mpi, &s_mpi)) {
            __ssh_set_err("bad ecdsa signature encoding");
            goto out;
        }
        /* OpenSSH 对“待签数据”先做一次 SHA256 再走 ECDSA，因此传入的 H 还要再哈希一次 */
        if (0 != mbedtls_sha256(hash, hash_len, dig, 0)) {
            __ssh_set_err("verify digest failed");
            goto out;
        }
        if (0 == mbedtls_ecdsa_verify(&grp, dig, 32, &pt, &r_mpi, &s_mpi)) {
            rt = OPRT_OK;
        } else {
            __ssh_set_err("ecdsa verify failed");
        }
    } else if ((11 == alg_len && 0 == memcmp(alg, "rsa-sha2-256", 11)) ||
               (7 == alg_len && 0 == memcmp(alg, "ssh-rsa", 7))) {
        if (7 != type_len || 0 != memcmp(type, "ssh-rsa", 7)) {
            __ssh_set_err("host key type mismatch");
            goto out;
        }
        if (0 != __rd_mpi(&r, &e_mpi) || 0 != __rd_mpi(&r, &n_mpi)) {
            __ssh_set_err("bad rsa host key");
            goto out;
        }
        if (0 != mbedtls_sha256(hash, hash_len, dig, 0)) {
            __ssh_set_err("verify digest failed");
            goto out;
        }
        rt = __ssh_verify_rsa(&n_mpi, &e_mpi, dig, sig, sig_len);
        if (OPRT_OK != rt) {
            __ssh_set_err("rsa signature verify failed");
        }
    } else {
        __ssh_set_err("unsupported signature algorithm");
    }

out:
    mbedtls_ecp_group_free(&grp);
    mbedtls_ecp_point_free(&pt);
    mbedtls_mpi_free(&r_mpi);
    mbedtls_mpi_free(&s_mpi);
    mbedtls_mpi_free(&e_mpi);
    mbedtls_mpi_free(&n_mpi);

    if (OPRT_OK == rt) {
        PR_NOTICE("host key verified: %s", s_hostkey_type);
    }
    return rt;
}

/* 本客户端能协商出的主机密钥类型（顺序无关，只用于"忘记/是否存过"两处
 * 无法列举 KV 的场景；与 __ssh_verify_signature 接受的两类保持同步） */
static const char *const s_hostkey_types[] = {"ecdsa-sha2-nistp256", "ssh-rsa"};

/* KV 键名 hostkey_<host>_<type>；host 的 ':' 换成 '_'（带端口的写法与旧键同口径）。
 * type 传 NULL 得到旧版键名 hostkey_<host>（升级前只记主机，不区类型）。
 *
 * 为什么按类型分键：服务器同时开 ECDSA 与 RSA 时，两次连接可能协商出不同
 * 类型，K_S（进而指纹）自然不同；只按主机存会把正常情形误报成"密钥变了"。 */
static void __ssh_hostkey_kv_key(char *buf, size_t cap, const char *host, const char *type)
{
    size_t pos;
    size_t i;

    snprintf(buf, cap, "hostkey_");
    pos = strlen(buf);
    for (i = 0; host[i] && pos + 1 < cap; i++) {
        buf[pos++] = (':' == host[i]) ? '_' : host[i];
    }
    if (NULL != type && '\0' != type[0]) {
        if (pos + 1 < cap) {
            buf[pos++] = '_';
        }
        for (i = 0; type[i] && pos + 1 < cap; i++) {
            buf[pos++] = type[i];
        }
    }
    buf[pos] = '\0';
}

/* KV 里的指纹与本次握手的一致？KV 值不带结尾 0，按长度比 */
static bool __ssh_hostkey_fp_same(const uint8_t *val, size_t len)
{
    return (len == strlen(s_hostkey_fp)) && (0 == memcmp(val, s_hostkey_fp, len));
}

static int __ssh_check_hostkey(void)
{
    char kv_key[128];
    char legacy_key[96];
    uint8_t *val = NULL;
    size_t len = 0;
    int rt;

    __ssh_hostkey_kv_key(kv_key, sizeof(kv_key), s_cfg.host, s_hostkey_type);
    __ssh_hostkey_kv_key(legacy_key, sizeof(legacy_key), s_cfg.host, NULL);

    /* 1) 新键（主机+类型）存在就以它为准 */
    rt = tal_kv_get(kv_key, &val, &len);
    if (0 == rt && NULL != val && len > 0) {
        bool same = __ssh_hostkey_fp_same(val, len);

        tal_kv_free(val);
        if (!same) {
            __ssh_set_err_k(SSH_ERR_HOSTKEY, "HOST KEY CHANGED for %s", s_cfg.host);
            return OPRT_COM_ERROR;
        }
        PR_NOTICE("host key matched kv (%s)", s_hostkey_type);
        return OPRT_OK;
    }
    if (NULL != val) {
        tal_kv_free(val);
        val = NULL;
    }

    /* 2) 新键不存在、旧键（类型未知）存在：相同则通过并把新键写上（迁移），
     *    不同一律算不符——旧记录是用户当初信过的指纹，宁可让用户再确认一次，
     *    也不悄悄换成新的（可能是真重装，也可能是中间人换了类型来绕过） */
    rt = tal_kv_get(legacy_key, &val, &len);
    if (0 == rt && NULL != val && len > 0) {
        bool same = __ssh_hostkey_fp_same(val, len);

        tal_kv_free(val);
        val = NULL;
        if (!same) {
            __ssh_set_err_k(SSH_ERR_HOSTKEY, "HOST KEY CHANGED for %s", s_cfg.host);
            return OPRT_COM_ERROR;
        }
        if (0 == tal_kv_set(kv_key, (const uint8_t *)s_hostkey_fp, strlen(s_hostkey_fp))) {
            PR_NOTICE("host key migrated to %s", kv_key);
        } else {
            PR_ERR("migrate host key to %s failed", kv_key);
        }
        /* 迁移等于"这台主机早已被信任过"，不按首次记录提示 */
        return OPRT_OK;
    }
    if (NULL != val) {
        tal_kv_free(val);
    }

    /* 3) 首次见到这台主机：只写新键。旧键不删（KV 无法列举，且新键存在后
     *    旧键不再参与判断） */
    rt = tal_kv_set(kv_key, (const uint8_t *)s_hostkey_fp, strlen(s_hostkey_fp));
    if (0 != rt) {
        PR_ERR("save host key fp failed: %d", rt);
    } else {
        s_hostkey_new = true;
        PR_NOTICE("new host key %s (%s)", s_hostkey_fp, s_hostkey_type);
    }
    return OPRT_OK;
}

static int __ssh_do_ecdh(void)
{
    mbedtls_ecp_group grp;
    mbedtls_mpi d;
    mbedtls_mpi z;
    mbedtls_ecp_point q;
    mbedtls_ecp_point qs;
    uint8_t qc[65];
    size_t qc_len = 0;
    uint8_t kbe[32];
    uint32_t kbe_len = 0;
    uint8_t *pl = NULL;
    uint32_t plen = 0;
    uint32_t cap;
    SSH_WR_T w;
    SSH_RD_T r;
    const uint8_t *ks = NULL;
    const uint8_t *qs_buf = NULL;
    const uint8_t *sig = NULL;
    uint32_t ks_len = 0;
    uint32_t qs_len = 0;
    uint32_t sig_len = 0;
    uint8_t *hbuf;
    uint32_t hcap;
    uint32_t i;
    int rt = OPRT_COM_ERROR;

    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&z);
    mbedtls_ecp_point_init(&q);
    mbedtls_ecp_point_init(&qs);

    if (0 != mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1)) {
        __ssh_set_err("load nistp256 failed");
        goto out;
    }
    if (0 != mbedtls_ecdh_gen_public(&grp, &d, &q, mbedtls_ctr_drbg_random, &s_crypto->drbg)) {
        __ssh_set_err("nistp256 gen key failed");
        goto out;
    }
    if (0 != mbedtls_ecp_point_write_binary(&grp, &q, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                            &qc_len, qc, sizeof(qc)) ||
        65 != qc_len) {
        __ssh_set_err("nistp256 public key encoding failed");
        goto out;
    }

    /* KEX_ECDH_INIT：string Q_C */
    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_KEX_ECDH_INIT);
    __wr_str(&w, qc, (uint32_t)qc_len);
    if (w.err) {
        __ssh_set_err("build ecdh init overflow");
        goto out;
    }
    rt = __ssh_send_packet(w.len);
    if (OPRT_OK != rt) {
        goto out;
    }

    /* 等 KEX_ECDH_REPLY，容忍 IGNORE / DEBUG */
    for (i = 0; i < 3; i++) {
        rt = __ssh_recv_packet(&pl, &plen, SSH_HS_TIMEOUT_MS);
        if (OPRT_OK != rt) {
            __ssh_set_err_k(SSH_ERR_NETWORK, "wait ecdh reply failed");
            goto out;
        }
        if (SSH_MSG_DISCONNECT == pl[0]) {
            __ssh_set_err_k(SSH_ERR_REFUSED, "server disconnect during ecdh");
            goto out;
        }
        if (SSH_MSG_KEX_ECDH_REPLY == pl[0]) {
            break;
        }
    }
    if (i >= 3) {
        __ssh_set_err("ecdh reply not received");
        rt = OPRT_COM_ERROR;
        goto out;
    }

    r.p = pl;
    r.len = plen;
    r.off = 1; /* 跳过消息号 */
    if (0 != __rd_str(&r, &ks, &ks_len) ||
        0 != __rd_str(&r, &qs_buf, &qs_len) ||
        0 != __rd_str(&r, &sig, &sig_len)) {
        __ssh_set_err("parse ecdh reply failed");
        rt = OPRT_COM_ERROR;
        goto out;
    }

    if (ks_len > sizeof(s_k_s)) {
        __ssh_set_err("host key blob too large");
        rt = OPRT_COM_ERROR;
        goto out;
    }
    memcpy(s_k_s, ks, ks_len);
    s_k_s_len = ks_len;

    if (0 != mbedtls_ecp_point_read_binary(&grp, &qs, qs_buf, qs_len) ||
        0 != mbedtls_ecp_check_pubkey(&grp, &qs)) {
        __ssh_set_err("server nistp256 public key invalid");
        rt = OPRT_COM_ERROR;
        goto out;
    }
    if (0 != mbedtls_ecdh_compute_shared(&grp, &z, &qs, &d,
                                         mbedtls_ctr_drbg_random, &s_crypto->drbg)) {
        __ssh_set_err("nistp256 shared secret failed");
        rt = OPRT_COM_ERROR;
        goto out;
    }
    if (0 != __ecdh_secret_to_be(&z, kbe, 32, &kbe_len)) {
        __ssh_set_err("nistp256 secret encode failed");
        rt = OPRT_COM_ERROR;
        goto out;
    }
    s_k_mpint_len = __ssh_mpint_encode(s_k_mpint, kbe, kbe_len);

#if SSH_HASH_DEBUG
    {
        /* 导出临时私钥 d，便于离线用 x(d*Q_S) 复算 K，判断 ECDH 是否正确 */
        uint8_t db[64];
        uint32_t dlen = (uint32_t)mbedtls_mpi_size(&d);

        if (dlen > sizeof(db)) {
            dlen = sizeof(db);
        }
        (void)mbedtls_mpi_write_binary(&d, db, dlen);
        __ssh_dbg_b64("D", db, dlen);
    }
#endif

    /* H = SHA256(V_C || V_S || I_C || I_S || K_S || Q_C || Q_S || K)
     * 所有字段都按 RFC 4251 §5 的 string 编码（4 字节长度前缀）；K 本身是 mpint。
     * 已用 paramiko/OpenSSH 实测对齐：版本串也必须带长度前缀。 */
    hbuf = s_tx_buf + SSH_TX_HDR;
    hcap = SSH_TX_CAP - SSH_TX_HDR - SSH_TX_TAIL;
    __wr_init(&w, hbuf, hcap);
    __wr_str(&w, (const uint8_t *)s_v_c, (uint32_t)strlen(s_v_c));
    __wr_str(&w, (const uint8_t *)s_v_s, (uint32_t)strlen(s_v_s));
    __wr_str(&w, s_i_c, s_i_c_len);
    __wr_str(&w, s_i_s, s_i_s_len);
    __wr_str(&w, s_k_s, s_k_s_len);
    __wr_str(&w, qc, (uint32_t)qc_len);
    __wr_str(&w, qs_buf, qs_len);
    __wr_bytes(&w, s_k_mpint, s_k_mpint_len);
    if (w.err) {
        __ssh_set_err("build exchange hash overflow");
        rt = OPRT_COM_ERROR;
        goto out;
    }

    if (0 != mbedtls_sha256(hbuf, w.len, s_session_id, 0)) {
        __ssh_set_err("sha256 exchange hash failed");
        rt = OPRT_COM_ERROR;
        goto out;
    }

#if SSH_HASH_DEBUG
    {
        uint8_t kh[96];
        uint32_t kh_len = s_k_mpint_len;

        if (kh_len > sizeof(kh)) {
            kh_len = sizeof(kh);
        }
        memcpy(kh, s_k_mpint, kh_len);

        /* 已知向量自检：SHA256("abc") 应为 ba7816bf8f01cfea414140de5dae2223... */
        {
            uint8_t tv[32];

            mbedtls_sha256((const uint8_t *)"abc", 3, tv, 0);
            PR_NOTICE("HDBG HLEN=%u TV=%02x%02x%02x%02x%02x%02x%02x%02x", (unsigned int)w.len,
                      tv[0], tv[1], tv[2], tv[3], tv[4], tv[5], tv[6], tv[7]);
            PR_NOTICE("HDBG HB0=%02x%02x%02x%02x HB_END=%02x%02x%02x%02x", hbuf[0], hbuf[1],
                      hbuf[2], hbuf[3], hbuf[w.len - 4], hbuf[w.len - 3], hbuf[w.len - 2],
                      hbuf[w.len - 1]);
        }

        __ssh_dbg_b64("VC", (const uint8_t *)s_v_c, (uint32_t)strlen(s_v_c));
        __ssh_dbg_b64("VS", (const uint8_t *)s_v_s, (uint32_t)strlen(s_v_s));
        __ssh_dbg_b64("IC", s_i_c, s_i_c_len);
        __ssh_dbg_b64("IS", s_i_s, s_i_s_len);
        __ssh_dbg_b64("KS", s_k_s, s_k_s_len);
        __ssh_dbg_b64("QC", qc, (uint32_t)qc_len);
        __ssh_dbg_b64("QS", qs_buf, qs_len);
        __ssh_dbg_b64("K", kh, kh_len);
        __ssh_dbg_b64("SIG", sig, sig_len);
        __ssh_dbg_b64("H", s_session_id, 32);
    }
#endif

    if (OPRT_OK != __ssh_verify_signature(s_k_s, s_k_s_len, sig, sig_len,
                                          s_session_id, 32)) {
        rt = OPRT_COM_ERROR;
        goto out;
    }

    /* 指纹 = "SHA256:" + base64(SHA256(K_S))，base64 去掉 '=' 填充 */
    {
        uint8_t hk[32];
        char b64[64];
        size_t b64_len = 0;

        if (0 != mbedtls_sha256(s_k_s, s_k_s_len, hk, 0)) {
            __ssh_set_err("host key hash failed");
            rt = OPRT_COM_ERROR;
            goto out;
        }
        if (0 != mbedtls_base64_encode((unsigned char *)b64, sizeof(b64), &b64_len,
                                       hk, sizeof(hk))) {
            __ssh_set_err("host key fp base64 failed");
            rt = OPRT_COM_ERROR;
            goto out;
        }
        while (b64_len > 0 && '=' == b64[b64_len - 1]) {
            b64_len--;
        }
        b64[b64_len] = '\0';
        snprintf(s_hostkey_fp, sizeof(s_hostkey_fp), "SHA256:%s", b64);
    }
    PR_NOTICE("host key: type=%s fp=%s", s_hostkey_type, s_hostkey_fp);

    if (OPRT_OK != __ssh_check_hostkey()) {
        rt = OPRT_COM_ERROR;
        goto out;
    }

    rt = OPRT_OK;

out:
    mbedtls_ecp_group_free(&grp);
    mbedtls_mpi_free(&d);
    mbedtls_mpi_free(&z);
    mbedtls_ecp_point_free(&q);
    mbedtls_ecp_point_free(&qs);
    return rt;
}

/******************************************************************************
 *                              密钥派生与 NEWKEYS
 ******************************************************************************/
static int __ssh_kdf(uint8_t letter, uint8_t *out, uint32_t need)
{
    uint8_t block[32];
    SSH_WR_T w;
    uint32_t done = 0;
    uint32_t copy;

    if (need > sizeof(block)) {
        /* 目前所有长度（16/32）都不超过一个 SHA256 输出，做一个保险 */
        need = sizeof(block);
    }

    __wr_init(&w, s_kdf_buf, SSH_KDF_CAP);
    __wr_bytes(&w, s_k_mpint, s_k_mpint_len);
    __wr_bytes(&w, s_session_id, 32);
    __wr_u8(&w, letter);
    __wr_bytes(&w, s_session_id, 32);
    if (w.err) {
        return OPRT_COM_ERROR;
    }
    if (0 != mbedtls_sha256(w.p, w.len, block, 0)) {
        return OPRT_COM_ERROR;
    }

    copy = need;
    if (copy > sizeof(block)) {
        copy = sizeof(block);
    }
    memcpy(out, block, copy);
    done = copy;

    /* 需要更多字节时按 RFC 4253 §7.2：HASH(K || H || K1 || K2 ...) 扩展 */
    while (done < need) {
        __wr_init(&w, s_kdf_buf, SSH_KDF_CAP);
        __wr_bytes(&w, s_k_mpint, s_k_mpint_len);
        __wr_bytes(&w, s_session_id, 32);
        __wr_bytes(&w, out, done);
        if (w.err) {
            return OPRT_COM_ERROR;
        }
        if (0 != mbedtls_sha256(w.p, w.len, block, 0)) {
            return OPRT_COM_ERROR;
        }
        copy = need - done;
        if (copy > sizeof(block)) {
            copy = sizeof(block);
        }
        memcpy(out + done, block, copy);
        done += copy;
    }
    return OPRT_OK;
}

static int __ssh_do_newkeys(void)
{
    uint8_t key[32];
    uint8_t *pl = NULL;
    uint32_t plen = 0;
    uint32_t cap;
    SSH_WR_T w;
    uint32_t i;
    int rt;

    /* A/B: IV，C/D: AES-128 key，E/F: HMAC key */
    if (OPRT_OK != __ssh_kdf('A', s_iv_c2s, 16) ||
        OPRT_OK != __ssh_kdf('B', s_iv_s2c, 16)) {
        __ssh_set_err("derive iv failed");
        return OPRT_COM_ERROR;
    }
    if (OPRT_OK != __ssh_kdf('C', key, 16)) {
        __ssh_set_err("derive enc key c2s failed");
        return OPRT_COM_ERROR;
    }
    if (0 != mbedtls_aes_setkey_enc(&s_crypto->aes_tx, key, 128)) {
        __ssh_set_err("set tx aes key failed");
        return OPRT_COM_ERROR;
    }
    if (OPRT_OK != __ssh_kdf('D', key, 16)) {
        __ssh_set_err("derive enc key s2c failed");
        return OPRT_COM_ERROR;
    }
    if (0 != mbedtls_aes_setkey_enc(&s_crypto->aes_rx, key, 128)) {
        __ssh_set_err("set rx aes key failed");
        return OPRT_COM_ERROR;
    }
    if (OPRT_OK != __ssh_kdf('E', s_mac_key_tx, 32) ||
        OPRT_OK != __ssh_kdf('F', s_mac_key_rx, 32)) {
        __ssh_set_err("derive mac key failed");
        return OPRT_COM_ERROR;
    }

    s_tx_nc_off = 0;
    s_rx_nc_off = 0;
    memset(s_tx_stream, 0, sizeof(s_tx_stream));
    memset(s_rx_stream, 0, sizeof(s_rx_stream));

    /* NEWKEYS 本身用旧密钥发送 */
    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_NEWKEYS);
    if (w.err) {
        __ssh_set_err("build newkeys overflow");
        return OPRT_COM_ERROR;
    }
    rt = __ssh_send_packet(w.len);
    if (OPRT_OK != rt) {
        return rt;
    }

    s_mac_tx_on = true;
    s_enc_on = true;

    /* 等服务器的 NEWKEYS，收到后才启用解密 */
    for (i = 0; i < 4; i++) {
        rt = __ssh_recv_packet(&pl, &plen, SSH_HS_TIMEOUT_MS);
        if (OPRT_OK != rt) {
            __ssh_set_err_k(SSH_ERR_NETWORK, "wait newkeys failed");
            return rt;
        }
        if (SSH_MSG_DISCONNECT == pl[0]) {
            __ssh_set_err_k(SSH_ERR_REFUSED, "server disconnect before newkeys");
            return OPRT_COM_ERROR;
        }
        if (SSH_MSG_NEWKEYS == pl[0]) {
            break;
        }
        PR_NOTICE("ignore pre-newkeys msg %u", (unsigned int)pl[0]);
    }
    if (i >= 4) {
        __ssh_set_err("newkeys not received");
        return OPRT_COM_ERROR;
    }

    s_dec_on = true;
    s_mac_rx_on = true;
    s_hs_ms = __ssh_now() - s_hs_start;
    PR_NOTICE("kex done, handshake %u ms", (unsigned int)s_hs_ms);
    return OPRT_OK;
}

/******************************************************************************
 *                                  认证
 ******************************************************************************/
static int __ssh_do_service(void)
{
    uint8_t *pl = NULL;
    uint32_t plen = 0;
    uint32_t cap;
    SSH_WR_T w;
    SSH_RD_T r;
    const uint8_t *svc = NULL;
    uint32_t svc_len = 0;
    uint32_t i;
    int rt;

    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_SERVICE_REQUEST);
    __wr_cstr(&w, "ssh-userauth");
    if (w.err) {
        __ssh_set_err("build service request overflow");
        return OPRT_COM_ERROR;
    }
    rt = __ssh_send_packet(w.len);
    if (OPRT_OK != rt) {
        return rt;
    }

    for (i = 0; i < 8; i++) {
        rt = __ssh_recv_packet(&pl, &plen, 10000);
        if (OPRT_OK != rt) {
            __ssh_set_err_k(SSH_ERR_NETWORK, "wait service accept failed");
            return rt;
        }
        if (SSH_MSG_DISCONNECT == pl[0]) {
            __ssh_set_err_k(SSH_ERR_REFUSED, "server disconnect on service request");
            return OPRT_COM_ERROR;
        }
        if (SSH_MSG_SERVICE_ACCEPT == pl[0]) {
            r.p = pl;
            r.len = plen;
            r.off = 1;
            if (0 == __rd_str(&r, &svc, &svc_len)) {
                PR_NOTICE("service accepted: %.*s", (int)svc_len, (const char *)svc);
            }
            return OPRT_OK;
        }
        PR_NOTICE("wait service accept, got msg %u", (unsigned int)pl[0]);
    }

    __ssh_set_err("service accept not received");
    return OPRT_COM_ERROR;
}

/* 记下"认证被拒"的类别与文案，但不切状态：公钥失败还要回落密码，不能在这里
 * 把会话判死；最终失败由密码路径或 __ssh_do_auth_all 收尾 */
static void __ssh_note_auth_failure(void)
{
    s_err_kind = SSH_ERR_AUTH;
    snprintf(s_last_error, sizeof(s_last_error), "authentication failed");
}

static void __ssh_log_auth_failure(const uint8_t *pl, uint32_t plen)
{
    SSH_RD_T r;
    const uint8_t *list = NULL;
    uint32_t list_len = 0;

    r.p = pl;
    r.len = plen;
    r.off = 1;
    if (0 == __rd_str(&r, &list, &list_len)) {
        PR_ERR("userauth failure, allowed methods: %.*s", (int)list_len, (const char *)list);
    } else {
        PR_ERR("userauth failure");
    }
    __ssh_note_auth_failure();
}

static int __ssh_auth_password(void)
{
    uint8_t *pl = NULL;
    uint32_t plen = 0;
    uint32_t cap;
    SSH_WR_T w;
    uint32_t i;
    int rt;

    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_USERAUTH_REQUEST);
    __wr_cstr(&w, s_cfg.user);
    __wr_cstr(&w, "ssh-connection");
    __wr_cstr(&w, "password");
    __wr_u8(&w, 0); /* FALSE：不要求修改密码 */
    __wr_cstr(&w, s_cfg.password);
    if (w.err) {
        __ssh_set_err("build password request overflow");
        return OPRT_COM_ERROR;
    }

    rt = __ssh_send_packet(w.len);
    if (OPRT_OK != rt) {
        return rt;
    }

    for (i = 0; i < 8; i++) {
        rt = __ssh_recv_packet(&pl, &plen, 15000);
        if (OPRT_OK != rt) {
            __ssh_set_err_k(SSH_ERR_NETWORK, "password auth wait failed");
            return rt;
        }
        switch (pl[0]) {
        case SSH_MSG_USERAUTH_SUCCESS:
            s_last_auth = 1;
            PR_NOTICE("password auth ok");
            return OPRT_OK;
        case SSH_MSG_USERAUTH_FAILURE:
            __ssh_log_auth_failure(pl, plen);
            return OPRT_COM_ERROR;
        case SSH_MSG_USERAUTH_BANNER: {
            SSH_RD_T r;
            const uint8_t *msg = NULL;
            uint32_t msg_len = 0;

            r.p = pl;
            r.len = plen;
            r.off = 1;
            if (0 == __rd_str(&r, &msg, &msg_len)) {
                PR_NOTICE("banner: %.*s", (int)msg_len, (const char *)msg);
            }
            break;
        }
        case SSH_MSG_DISCONNECT:
            __ssh_set_err_k(SSH_ERR_REFUSED, "server disconnect during password auth");
            return OPRT_COM_ERROR;
        default:
            PR_NOTICE("ignore auth msg %u", (unsigned int)pl[0]);
            break;
        }
    }

    __ssh_set_err_k(SSH_ERR_AUTH, "password auth no response");
    return OPRT_COM_ERROR;
}

/**
 * @brief 把 mbedtls 的 mpi 按 SSH string(mpint) 编码追加到 out
 */
static int __ssh_append_mpint(uint8_t *out, uint32_t cap, uint32_t *off, const mbedtls_mpi *v)
{
    uint8_t be[80];
    uint8_t enc[88];
    uint32_t blen = (uint32_t)mbedtls_mpi_size(v);
    uint32_t elen;

    if (blen > sizeof(be) || *off > cap) {
        return OPRT_COM_ERROR;
    }
    if (0 != mbedtls_mpi_write_binary(v, be, blen)) {
        return OPRT_COM_ERROR;
    }

    elen = __ssh_mpint_encode(enc, be, blen);
    if (*off + elen > cap) {
        return OPRT_COM_ERROR;
    }
    memcpy(out + *off, enc, elen);
    *off += elen;

    return OPRT_OK;
}

/**
 * @brief ECDSA 的 DER 签名转成 OpenSSH 要求的 string(r) + string(s)
 *
 * OpenSSH 的 ecdsa-sha2-nistp256 签名内容是 r、s 两个 bignum，
 * 不是 X9.62 的 DER；发错了服务器会报 "signature format" 并断开。
 */
static int __ssh_ecdsa_der_to_blob(const uint8_t *der, uint32_t der_len, uint8_t *out, uint32_t cap,
                                   uint32_t *out_len)
{
    mbedtls_mpi r;
    mbedtls_mpi s;
    unsigned char *p = (unsigned char *)der;
    const unsigned char *end = der + der_len;
    size_t seq_len = 0;
    uint32_t off = 0;
    int rt = OPRT_COM_ERROR;

    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);

    if (0 != mbedtls_asn1_get_tag(&p, end, &seq_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE)) {
        goto __EXIT;
    }
    if (0 != mbedtls_asn1_get_mpi(&p, end, &r) || 0 != mbedtls_asn1_get_mpi(&p, end, &s)) {
        goto __EXIT;
    }
    if (OPRT_OK != __ssh_append_mpint(out, cap, &off, &r)) {
        goto __EXIT;
    }
    if (OPRT_OK != __ssh_append_mpint(out, cap, &off, &s)) {
        goto __EXIT;
    }

    *out_len = off;
    rt = OPRT_OK;

__EXIT:
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);

    return rt;
}

static int __ssh_auth_pubkey(void)
{
    const uint8_t *blob = NULL;
    size_t blob_len = 0;
    uint8_t *pl = NULL;
    uint32_t plen = 0;
    uint32_t cap;
    SSH_WR_T w;
    SSH_WR_T bw;
    SSH_RD_T r;
    const uint8_t *tmp = NULL;
    uint32_t tmp_len = 0;
    uint8_t sig[96];
    size_t sig_len;
    uint8_t sig_data[160];
    uint32_t sig_data_len = 0;
    uint8_t sig_blob[200];
    uint32_t req_len;
    uint32_t i;
    int rt;

    blob = key_app_pubkey_blob(&blob_len);
    if (NULL == blob || 0 == blob_len) {
        __ssh_set_err("device public key not ready");
        return OPRT_COM_ERROR;
    }

    /* 第一步：不带签名的探测，服务器回 PK_OK 才继续 */
    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_USERAUTH_REQUEST);
    __wr_cstr(&w, s_cfg.user);
    __wr_cstr(&w, "ssh-connection");
    __wr_cstr(&w, "publickey");
    __wr_u8(&w, 0); /* FALSE：只探测 */
    __wr_cstr(&w, "ecdsa-sha2-nistp256");
    __wr_str(&w, blob, (uint32_t)blob_len);
    if (w.err) {
        __ssh_set_err("build pubkey probe overflow");
        return OPRT_COM_ERROR;
    }
    rt = __ssh_send_packet(w.len);
    if (OPRT_OK != rt) {
        return rt;
    }

    for (i = 0; i < 6; i++) {
        rt = __ssh_recv_packet(&pl, &plen, 15000);
        if (OPRT_OK != rt) {
            __ssh_set_err_k(SSH_ERR_NETWORK, "pubkey probe wait failed");
            return rt;
        }
        if (SSH_MSG_USERAUTH_PK_OK == pl[0]) {
            r.p = pl;
            r.len = plen;
            r.off = 1;
            if (0 == __rd_str(&r, &tmp, &tmp_len)) {
                PR_NOTICE("server accepted key type %.*s", (int)tmp_len, (const char *)tmp);
            }
            break;
        }
        if (SSH_MSG_USERAUTH_SUCCESS == pl[0]) {
            s_last_auth = 2;
            return OPRT_OK;
        }
        if (SSH_MSG_USERAUTH_FAILURE == pl[0]) {
            __ssh_log_auth_failure(pl, plen);
            return OPRT_COM_ERROR;
        }
        if (SSH_MSG_DISCONNECT == pl[0]) {
            __ssh_set_err_k(SSH_ERR_REFUSED, "server disconnect on pubkey probe");
            return OPRT_COM_ERROR;
        }
        PR_NOTICE("ignore probe msg %u", (unsigned int)pl[0]);
    }
    if (i >= 6) {
        __ssh_set_err("pubkey probe no PK_OK");
        return OPRT_COM_ERROR;
    }

    /* 第二步：带签名的请求 */
    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_USERAUTH_REQUEST);
    __wr_cstr(&w, s_cfg.user);
    __wr_cstr(&w, "ssh-connection");
    __wr_cstr(&w, "publickey");
    __wr_u8(&w, 1); /* TRUE：后面跟签名 */
    __wr_cstr(&w, "ecdsa-sha2-nistp256");
    __wr_str(&w, blob, (uint32_t)blob_len);
    if (w.err) {
        __ssh_set_err("build signed request overflow");
        return OPRT_COM_ERROR;
    }
    req_len = w.len;

    /* 签名数据 = string(session_id) || 完整 userauth 请求（含消息号 50）
     * 注意 session_id 必须按 RFC 4251 的 string 编码（带 4 字节长度），
     * 不是直接拼 32 字节裸 hash。 */
    if (SSH_SIGN_CAP < 36 + req_len) {
        __ssh_set_err("sign buffer too small");
        return OPRT_COM_ERROR;
    }
    s_sign_buf[0] = 0;
    s_sign_buf[1] = 0;
    s_sign_buf[2] = 0;
    s_sign_buf[3] = 32;
    memcpy(s_sign_buf + 4, s_session_id, 32);
    memcpy(s_sign_buf + 36, w.p, req_len);

    sig_len = sizeof(sig);
    rt = key_app_sign_sha256(s_sign_buf, 36 + req_len, sig, &sig_len);
    if (OPRT_OK != rt) {
        __ssh_set_err("device sign failed");
        return rt;
    }

    if (OPRT_OK != __ssh_ecdsa_der_to_blob(sig, (uint32_t)sig_len, sig_data, sizeof(sig_data),
                                           &sig_data_len)) {
        __ssh_set_err("encode ecdsa signature failed");
        return OPRT_COM_ERROR;
    }

    /* 签名 blob = string("ecdsa-sha2-nistp256") + string(r||s)，整体再作为 string 写进请求 */
    __wr_init(&bw, sig_blob, sizeof(sig_blob));
    __wr_cstr(&bw, "ecdsa-sha2-nistp256");
    __wr_str(&bw, sig_data, sig_data_len);
    if (bw.err) {
        __ssh_set_err("build signature blob overflow");
        return OPRT_COM_ERROR;
    }

    __wr_str(&w, sig_blob, bw.len);
    if (w.err) {
        __ssh_set_err("append signature overflow");
        return OPRT_COM_ERROR;
    }

    rt = __ssh_send_packet(w.len);
    if (OPRT_OK != rt) {
        return rt;
    }

    for (i = 0; i < 6; i++) {
        rt = __ssh_recv_packet(&pl, &plen, 15000);
        if (OPRT_OK != rt) {
            __ssh_set_err_k(SSH_ERR_NETWORK, "pubkey auth wait failed");
            return rt;
        }
        if (SSH_MSG_USERAUTH_SUCCESS == pl[0]) {
            s_last_auth = 2;
            PR_NOTICE("publickey auth ok");
            return OPRT_OK;
        }
        if (SSH_MSG_USERAUTH_FAILURE == pl[0]) {
            __ssh_log_auth_failure(pl, plen);
            return OPRT_COM_ERROR;
        }
        if (SSH_MSG_DISCONNECT == pl[0]) {
            __ssh_set_err_k(SSH_ERR_REFUSED, "server disconnect during pubkey auth");
            return OPRT_COM_ERROR;
        }
        PR_NOTICE("ignore pubkey auth msg %u", (unsigned int)pl[0]);
    }

    __ssh_set_err_k(SSH_ERR_AUTH, "pubkey auth no response");
    return OPRT_COM_ERROR;
}

static int __ssh_do_auth_all(void)
{
    int rt;

    rt = __ssh_do_service();
    if (OPRT_OK != rt) {
        return rt;
    }

    if (s_cfg.use_key) {
        if (!key_app_ready()) {
            (void)key_app_init();
        }
        if (key_app_ready()) {
            rt = __ssh_auth_pubkey();
            if (OPRT_OK == rt) {
                return OPRT_OK;
            }
            PR_ERR("publickey auth failed, fallback to password");
        } else {
            PR_ERR("device key not ready, fallback to password");
        }
    }

    if ('\0' != s_cfg.password[0]) {
        return __ssh_auth_password();
    }

    if ('\0' == s_last_error[0]) {
        __ssh_set_err_k(SSH_ERR_AUTH, "no usable authentication method");
    }
    return OPRT_COM_ERROR;
}

/******************************************************************************
 *                                  通道
 ******************************************************************************/
static int __ssh_do_channel(void)
{
    uint8_t *pl = NULL;
    uint32_t plen = 0;
    uint32_t cap;
    SSH_WR_T w;
    SSH_RD_T r;
    uint32_t tmp = 0;
    uint32_t i;
    int rt;

    /* CHANNEL_OPEN session，sender channel 固定 0 */
    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_CHANNEL_OPEN);
    __wr_cstr(&w, "session");
    __wr_u32(&w, 0);
    __wr_u32(&w, SSH_WINDOW);
    __wr_u32(&w, SSH_MAX_PKT);
    if (w.err) {
        __ssh_set_err("build channel open overflow");
        return OPRT_COM_ERROR;
    }
    rt = __ssh_send_packet(w.len);
    if (OPRT_OK != rt) {
        return rt;
    }

    for (i = 0; i < 6; i++) {
        rt = __ssh_recv_packet(&pl, &plen, 15000);
        if (OPRT_OK != rt) {
            __ssh_set_err_k(SSH_ERR_NETWORK, "wait channel open failed");
            return rt;
        }
        if (SSH_MSG_CHANNEL_OPEN_CONFIRMATION == pl[0]) {
            break;
        }
        if (SSH_MSG_CHANNEL_OPEN_FAILURE == pl[0]) {
            __ssh_set_err_k(SSH_ERR_REFUSED, "server refused session channel");
            return OPRT_COM_ERROR;
        }
        if (SSH_MSG_DISCONNECT == pl[0]) {
            __ssh_set_err_k(SSH_ERR_REFUSED, "server disconnect on channel open");
            return OPRT_COM_ERROR;
        }
        PR_NOTICE("ignore channel open msg %u", (unsigned int)pl[0]);
    }
    if (i >= 6) {
        __ssh_set_err("channel open confirmation not received");
        return OPRT_COM_ERROR;
    }

    r.p = pl;
    r.len = plen;
    r.off = 1;
    if (0 != __rd_u32(&r, &tmp) || 0 != tmp ||
        0 != __rd_u32(&r, &s_remote_chan) ||
        0 != __rd_u32(&r, &tmp) ||
        0 != __rd_u32(&r, &s_remote_maxpkt)) {
        __ssh_set_err("parse channel confirmation failed");
        return OPRT_COM_ERROR;
    }
    s_remote_window = tmp;
    if (s_remote_maxpkt > SSH_SEND_CHUNK) {
        s_remote_maxpkt = SSH_SEND_CHUNK;
    }
    s_local_window = SSH_WINDOW;
    s_chan_open = true;
    PR_NOTICE("channel open: remote=%u window=%u maxpkt=%u",
              (unsigned int)s_remote_chan, (unsigned int)s_remote_window,
              (unsigned int)s_remote_maxpkt);

    /* pty-req，默认 80x24，之后 UI 可通过 resize 纠正 */
    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_CHANNEL_REQUEST);
    __wr_u32(&w, s_remote_chan);
    __wr_cstr(&w, "pty-req");
    __wr_u8(&w, 1);
    __wr_cstr(&w, "xterm-256color");
    __wr_u32(&w, 80);
    __wr_u32(&w, 24);
    __wr_u32(&w, 0);
    __wr_u32(&w, 0);
    __wr_str(&w, "", 0); /* 空终端模式串 */
    if (w.err) {
        __ssh_set_err("build pty-req overflow");
        return OPRT_COM_ERROR;
    }
    rt = __ssh_send_packet(w.len);
    if (OPRT_OK != rt) {
        return rt;
    }

    /* shell */
    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_CHANNEL_REQUEST);
    __wr_u32(&w, s_remote_chan);
    __wr_cstr(&w, "shell");
    __wr_u8(&w, 1);
    if (w.err) {
        __ssh_set_err("build shell overflow");
        return OPRT_COM_ERROR;
    }
    rt = __ssh_send_packet(w.len);
    if (OPRT_OK != rt) {
        return rt;
    }

    s_shell_time = __ssh_now();
    PR_NOTICE("shell requested");
    return OPRT_OK;
}

/******************************************************************************
 *                                读循环
 ******************************************************************************/
/* 本端接收窗口不足一半时，用 msg 93 把已消费的额度补给服务器 */
static void __ssh_give_window(void)
{
    SSH_WR_T w;
    uint32_t cap;
    uint32_t add;

    if (!s_chan_open) {
        return;
    }
    add = SSH_WINDOW - s_local_window;
    if (0 == add) {
        return;
    }
    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_CHANNEL_WINDOW_ADJUST);
    __wr_u32(&w, s_remote_chan);
    __wr_u32(&w, add);
    if (w.err || OPRT_OK != __ssh_send_packet(w.len)) {
        PR_ERR("send window adjust failed");
        return;
    }
    s_local_window += add;
}

static void __ssh_read_loop(void)
{
    while (!s_abort) {
        uint8_t *pl = NULL;
        uint32_t plen = 0;
        SSH_RD_T r;
        int rt;

        rt = __ssh_recv_packet(&pl, &plen, SSH_IDLE_TIMEOUT_MS);
        if (OPRT_OK != rt) {
            if (s_abort) {
                break;
            }
            if (OPRT_TIMEOUT == rt) {
                continue; /* 空闲超时，继续等 */
            }
            if ('\0' == s_last_error[0]) {
                __ssh_set_err_k(SSH_ERR_NETWORK, "connection lost");
            }
            break;
        }

        if (0 == plen) {
            continue;
        }

        r.p = pl;
        r.len = plen;
        r.off = 1;

        switch (pl[0]) {
        case SSH_MSG_CHANNEL_DATA: {
            uint32_t chan = 0;
            const uint8_t *data = NULL;
            uint32_t data_len = 0;

            if (0 != __rd_u32(&r, &chan) || 0 != __rd_str(&r, &data, &data_len)) {
                PR_ERR("bad channel data");
                break;
            }
            if (chan != 0) {
                break;
            }
            if (0 == s_first_byte_ms && 0 != s_shell_time) {
                s_first_byte_ms = __ssh_now() - s_shell_time;
                PR_NOTICE("first data after shell: %u ms", (unsigned int)s_first_byte_ms);
            }
            s_rx_bytes += data_len;
            if (data_len >= s_local_window) {
                s_local_window = 0;
            } else {
                s_local_window -= data_len;
            }
            if (s_local_window < SSH_WINDOW / 2) {
                __ssh_give_window();
            }
            if (NULL != s_data_cb) {
                s_data_cb(data, data_len);
            }
            break;
        }
        case SSH_MSG_CHANNEL_EXTENDED_DATA: {
            uint32_t chan = 0;
            uint32_t type = 0;
            const uint8_t *data = NULL;
            uint32_t data_len = 0;

            if (0 == __rd_u32(&r, &chan) && 0 == __rd_u32(&r, &type) &&
                0 == __rd_str(&r, &data, &data_len)) {
                PR_NOTICE("extended data type=%u len=%u", (unsigned int)type,
                          (unsigned int)data_len);
            }
            break;
        }
        case SSH_MSG_CHANNEL_WINDOW_ADJUST: {
            uint32_t chan = 0;
            uint32_t add = 0;

            if (0 == __rd_u32(&r, &chan) && 0 == __rd_u32(&r, &add)) {
                s_remote_window += add;
            }
            break;
        }
        case SSH_MSG_CHANNEL_EOF:
            PR_NOTICE("remote eof");
            break;
        case SSH_MSG_CHANNEL_CLOSE:
            PR_NOTICE("remote close");
            if (!s_abort) {
                __ssh_set_err_k(SSH_ERR_NETWORK, "remote closed channel");
            }
            return;
        case SSH_MSG_CHANNEL_SUCCESS:
            PR_NOTICE("channel request success");
            break;
        case SSH_MSG_CHANNEL_FAILURE:
            PR_ERR("channel request failure");
            break;
        case SSH_MSG_CHANNEL_REQUEST: {
            uint32_t chan = 0;
            const uint8_t *req = NULL;
            uint32_t req_len = 0;

            if (0 == __rd_u32(&r, &chan) && 0 == __rd_str(&r, &req, &req_len)) {
                PR_NOTICE("remote channel request %.*s", (int)req_len, (const char *)req);
            }
            break;
        }
        case SSH_MSG_GLOBAL_REQUEST: {
            const uint8_t *req = NULL;
            uint32_t req_len = 0;

            if (0 == __rd_str(&r, &req, &req_len)) {
                PR_NOTICE("global request %.*s", (int)req_len, (const char *)req);
            }
            break;
        }
        case SSH_MSG_DISCONNECT: {
            uint32_t reason = 0;
            const uint8_t *desc = NULL;
            uint32_t desc_len = 0;

            if (0 == __rd_u32(&r, &reason) && 0 == __rd_str(&r, &desc, &desc_len)) {
                __ssh_set_err_k(SSH_ERR_REFUSED, "server disconnect(%u): %.*s",
                                (unsigned int)reason, (int)desc_len, (const char *)desc);
            } else {
                __ssh_set_err_k(SSH_ERR_REFUSED, "server disconnect");
            }
            return;
        }
        case SSH_MSG_IGNORE:
        case SSH_MSG_DEBUG:
        case SSH_MSG_UNIMPLEMENTED:
            break;
        default:
            PR_NOTICE("ignore msg %u", (unsigned int)pl[0]);
            break;
        }
    }
}

/******************************************************************************
 *                              线程与状态机
 ******************************************************************************/
static int __ssh_tcp_connect(void)
{
    TUYA_IP_ADDR_T addr;
    uint32_t start;
    int rt;

    addr = tal_net_str2addr(s_cfg.host);
    if (0 == addr) {
        rt = tal_net_gethostbyname(s_cfg.host, &addr);
        if (OPRT_OK != rt || 0 == addr) {
            __ssh_set_err_k(SSH_ERR_NETWORK, "resolve host %s failed", s_cfg.host);
            return OPRT_COM_ERROR;
        }
    }

    /* 统计从 socket 创建到 connect 返回的耗时 */
    start = __ssh_now();
    s_fd = tal_net_socket_create(PROTOCOL_TCP);
    if (s_fd < 0) {
        __ssh_set_err_k(SSH_ERR_NETWORK, "socket create failed");
        return OPRT_COM_ERROR;
    }

    (void)tal_net_set_timeout(s_fd, SSH_IO_TIMEOUT_MS, TRANS_RECV);
    (void)tal_net_set_timeout(s_fd, 5000, TRANS_SEND);

    rt = tal_net_connect(s_fd, addr, s_cfg.port);
    s_tcp_ms = __ssh_now() - start;

    if (OPRT_OK != rt) {
        __ssh_set_err_k(SSH_ERR_NETWORK, "tcp connect %s:%u failed", s_cfg.host,
                        (unsigned int)s_cfg.port);
        tal_net_close(s_fd);
        s_fd = -1;
        return OPRT_COM_ERROR;
    }

    PR_NOTICE("tcp connected %s:%u in %u ms", s_cfg.host,
              (unsigned int)s_cfg.port, (unsigned int)s_tcp_ms);
    return OPRT_OK;
}

static int __ssh_do_handshake(void)
{
    int rt;

    rt = __ssh_do_version();
    if (OPRT_OK != rt) {
        return rt;
    }
    rt = __ssh_do_kexinit();
    if (OPRT_OK != rt) {
        return rt;
    }
    rt = __ssh_do_ecdh();
    if (OPRT_OK != rt) {
        return rt;
    }
    return __ssh_do_newkeys();
}

static void __ssh_thread(void *arg)
{
    int rt;

    (void)arg;

    s_state = SSH_ST_CONNECTING;
    rt = __ssh_tcp_connect();

    if (OPRT_OK == rt) {
        s_state = SSH_ST_HANDSHAKE;
        rt = __ssh_do_handshake();
        if (OPRT_OK != rt) {
            PR_ERR("ssh handshake failed at stage: %s", s_last_error);
        }
    }

    if (OPRT_OK == rt) {
        s_state = SSH_ST_AUTH;
        rt = __ssh_do_auth_all();
    }

    if (OPRT_OK == rt) {
        rt = __ssh_do_channel();
        if (OPRT_OK == rt) {
            /* 进 shell 前清掉握手/认证阶段的告警（公钥失败回落密码成功时
             * s_last_error 还留着 "authentication failed"），否则会话中途断开
             * 时界面会把旧文案当成断开原因 */
            s_last_error[0] = '\0';
            s_err_kind = SSH_ERR_NONE;
            s_state = SSH_ST_SHELL;
            PR_NOTICE("ssh shell ready");
            __ssh_read_loop();
            rt = (SSH_ST_ERROR == s_state) ? OPRT_COM_ERROR : OPRT_OK;
        }
    }

    if (s_abort) {
        s_state = SSH_ST_IDLE;
    } else if (OPRT_OK != rt && SSH_ST_ERROR != s_state) {
        /* 认证失败只记类别不切状态（公钥失败还要回落密码），会话由这里收尾：
         * 已归类的类别（如 SSH_ERR_AUTH）必须保留，只有完全没归类时才落
         * UNKNOWN——否则界面会把"登录被拒"显示成通用的"连接失败" */
        if (SSH_ERR_NONE == s_err_kind) {
            s_err_kind = SSH_ERR_UNKNOWN;
        }
        s_state = SSH_ST_ERROR;
        if ('\0' == s_last_error[0]) {
            snprintf(s_last_error, sizeof(s_last_error), "internal error %d", rt);
        }
        PR_ERR("ssh session failed: %s", s_last_error);
    }

    if (s_fd >= 0) {
        tal_net_shutdown(s_fd, 2);
        tal_net_close(s_fd);
        s_fd = -1;
    }

    s_thread_alive = false;
    tal_semaphore_post(s_exit_sem);
}

/******************************************************************************
 *                                 对外接口
 ******************************************************************************/
/* 初始化失败时释放已占用的资源，避免重复调用 ssh_client_init 造成泄漏 */
static void __ssh_free_res(void)
{
    if (NULL != s_exit_sem) {
        (void)tal_semaphore_release(s_exit_sem);
        s_exit_sem = NULL;
    }
    if (NULL != s_tx_lock) {
        (void)tal_mutex_release(s_tx_lock);
        s_tx_lock = NULL;
    }
    if (NULL != s_kdf_buf) {
        tal_psram_free(s_kdf_buf);
        s_kdf_buf = NULL;
    }
    if (NULL != s_sign_buf) {
        tal_psram_free(s_sign_buf);
        s_sign_buf = NULL;
    }
    if (NULL != s_tx_buf) {
        tal_psram_free(s_tx_buf);
        s_tx_buf = NULL;
    }
    if (NULL != s_rx_buf) {
        tal_psram_free(s_rx_buf);
        s_rx_buf = NULL;
    }
    if (NULL != s_crypto) {
        mbedtls_aes_free(&s_crypto->aes_tx);
        mbedtls_aes_free(&s_crypto->aes_rx);
        mbedtls_md_free(&s_crypto->md_tx);
        mbedtls_md_free(&s_crypto->md_rx);
        mbedtls_ctr_drbg_free(&s_crypto->drbg);
        mbedtls_entropy_free(&s_crypto->entropy);
        tal_psram_free(s_crypto);
        s_crypto = NULL;
    }
}

/**
 * @brief 平台熵源回调（mbedTLS 内置熵源在本 SDK 未启用 hardware poll，会返回 -0x34）
 */
static int __ssh_entropy_poll(void *ctx, unsigned char *out, size_t len)
{
    size_t i = 0;

    (void)ctx;

    while (i < len) {
        uint32_t r = (uint32_t)tal_system_get_random(0xFFFFFFFFu);

        for (int b = 0; b < 4 && i < len; b++, i++) {
            out[i] = (uint8_t)(r >> (b * 8));
        }
    }

    return 0;
}

int ssh_client_init(void)
{
    if (s_inited) {
        return OPRT_OK;
    }

    /* KV 已由 net_app_init() 初始化；tal_kv_init 不可重入，这里不再调用 */

    s_crypto = tal_psram_malloc(sizeof(*s_crypto));
    if (NULL == s_crypto) {
        PR_ERR("ssh crypto alloc failed");
        return OPRT_MALLOC_FAILED;
    }
    memset(s_crypto, 0, sizeof(*s_crypto));

    s_rx_buf = tal_psram_malloc(SSH_RX_CAP);
    s_tx_buf = tal_psram_malloc(SSH_TX_CAP);
    s_sign_buf = tal_psram_malloc(SSH_SIGN_CAP);
    s_kdf_buf = tal_psram_malloc(SSH_KDF_CAP);
    if (NULL == s_rx_buf || NULL == s_tx_buf ||
        NULL == s_sign_buf || NULL == s_kdf_buf) {
        PR_ERR("ssh buffer alloc failed");
        __ssh_free_res();
        return OPRT_MALLOC_FAILED;
    }
    memset(s_rx_buf, 0, SSH_RX_CAP);
    memset(s_tx_buf, 0, SSH_TX_CAP);
    memset(s_sign_buf, 0, SSH_SIGN_CAP);
    memset(s_kdf_buf, 0, SSH_KDF_CAP);
    memset(s_last_error, 0, sizeof(s_last_error));

    mbedtls_aes_init(&s_crypto->aes_tx);
    mbedtls_aes_init(&s_crypto->aes_rx);
    mbedtls_md_init(&s_crypto->md_tx);
    mbedtls_md_init(&s_crypto->md_rx);
    mbedtls_ctr_drbg_init(&s_crypto->drbg);
    mbedtls_entropy_init(&s_crypto->entropy);

    if (0 != mbedtls_md_setup(&s_crypto->md_tx,
                              mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) ||
        0 != mbedtls_md_setup(&s_crypto->md_rx,
                              mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1)) {
        PR_ERR("hmac setup failed");
        __ssh_free_res();
        return OPRT_COM_ERROR;
    }

    if (0 != mbedtls_ctr_drbg_seed(&s_crypto->drbg, __ssh_entropy_poll, NULL,
                                   (const unsigned char *)"t5ssh", 5)) {
        PR_ERR("ctr_drbg seed failed");
        __ssh_free_res();
        return OPRT_COM_ERROR;
    }

    if (OPRT_OK != tal_mutex_create_init(&s_tx_lock)) {
        PR_ERR("ssh mutex create failed");
        __ssh_free_res();
        return OPRT_COM_ERROR;
    }
    if (OPRT_OK != tal_semaphore_create_init(&s_exit_sem, 0, 1)) {
        PR_ERR("ssh semaphore create failed");
        __ssh_free_res();
        return OPRT_COM_ERROR;
    }

    s_inited = true;
    PR_NOTICE("ssh client ready");
    return OPRT_OK;
}

void ssh_client_set_data_cb(SSH_DATA_CB cb)
{
    s_data_cb = cb;
}

int ssh_client_open(const SSH_CFG_T *cfg)
{
    THREAD_CFG_T tcfg;
    int rt;

    if (NULL == cfg || '\0' == cfg->host[0] || '\0' == cfg->user[0]) {
        return OPRT_INVALID_PARM;
    }

    /* 新一次尝试：清掉上一次的失败类别/文案/指纹标志。放在最前面，open 提前
     * 失败（线程未退净等）时界面读到的也是"本次还没失败"，不会误用旧类别 */
    s_err_kind = SSH_ERR_NONE;
    s_last_error[0] = '\0';
    s_hostkey_new = false;

    rt = ssh_client_init();
    if (OPRT_OK != rt) {
        return rt;
    }

    if (NULL != s_thread && s_thread_alive) {
        PR_ERR("previous ssh session still alive");
        return OPRT_COM_ERROR;
    }
    if (NULL != s_thread) {
        /* 上一轮线程已自行结束，回收句柄并清掉可能残留的退出信号 */
        (void)tal_thread_delete(s_thread);
        s_thread = NULL;
        (void)tal_semaphore_wait(s_exit_sem, 1);
    }

    memcpy(&s_cfg, cfg, sizeof(s_cfg));
    if (0 == s_cfg.port) {
        s_cfg.port = SSH_DEFAULT_PORT;
    }
    s_cfg.host[sizeof(s_cfg.host) - 1] = '\0';
    s_cfg.user[sizeof(s_cfg.user) - 1] = '\0';
    s_cfg.password[sizeof(s_cfg.password) - 1] = '\0';

    s_abort = false;
    s_state = SSH_ST_CONNECTING;
    s_last_error[0] = '\0';
    s_err_kind = SSH_ERR_NONE;
    s_hostkey_new = false;
    s_hostkey_fp[0] = '\0';
    s_hostkey_type[0] = '\0';
    s_rx_bytes = 0;
    s_tcp_ms = 0;
    s_hs_ms = 0;
    s_first_byte_ms = 0;
    s_last_auth = 0;
    s_shell_time = 0;
    s_remote_chan = 0;
    s_remote_window = 0;
    s_chan_open = false;
    s_remote_maxpkt = 0;
    s_local_window = 0;
    s_tx_seq = 0;
    s_rx_seq = 0;
    s_enc_on = false;
    s_dec_on = false;
    s_mac_tx_on = false;
    s_mac_rx_on = false;
    s_tx_nc_off = 0;
    s_rx_nc_off = 0;
    memset(s_iv_c2s, 0, sizeof(s_iv_c2s));
    memset(s_iv_s2c, 0, sizeof(s_iv_s2c));
    memset(s_tx_stream, 0, sizeof(s_tx_stream));
    memset(s_rx_stream, 0, sizeof(s_rx_stream));

    tcfg.stackDepth = 8 * 1024;
    tcfg.priority = THREAD_PRIO_2;
    tcfg.thrdname = "ssh_cli";
    tcfg.psram_mode = 1;

    s_thread_alive = true;
    rt = tal_thread_create_and_start(&s_thread, NULL, NULL, __ssh_thread, NULL, &tcfg);
    if (OPRT_OK != rt) {
        s_thread_alive = false;
        s_state = SSH_ST_ERROR;
        __ssh_set_err("create ssh thread failed: %d", rt);
        return rt;
    }

    return OPRT_OK;
}

void ssh_client_close(void)
{
    int rt;

    s_abort = true;
    if (s_fd >= 0) {
        /* 先 shutdwon 把阻塞的 recv 打断，再由线程自己 close */
        (void)tal_net_shutdown(s_fd, 2);
    }

    if (NULL != s_thread) {
        rt = tal_semaphore_wait(s_exit_sem, 3000);
        if (OPRT_OK != rt) {
            PR_ERR("ssh thread exit timeout");
        } else {
            (void)tal_thread_delete(s_thread);
            s_thread = NULL;
            s_thread_alive = false;
        }
    }

    if (s_fd >= 0) {
        (void)tal_net_close(s_fd);
        s_fd = -1;
    }

    s_state = SSH_ST_IDLE;
}

SSH_CLIENT_STATE_E ssh_client_state(void)
{
    return s_state;
}

const char *ssh_client_state_text(void)
{
    switch (s_state) {
    case SSH_ST_CONNECTING:
        return "CONNECTING";
    case SSH_ST_HANDSHAKE:
        return "HANDSHAKE";
    case SSH_ST_AUTH:
        return "AUTH";
    case SSH_ST_SHELL:
        return "SHELL";
    case SSH_ST_ERROR:
        return "ERROR";
    case SSH_ST_IDLE:
    default:
        return "IDLE";
    }
}

int ssh_client_send(const uint8_t *data, uint32_t len)
{
    uint32_t off = 0;
    uint32_t cap;
    uint8_t *payload;
    SSH_WR_T w;
    int rt = OPRT_OK;

    if (NULL == data || 0 == len) {
        return OPRT_INVALID_PARM;
    }
    if (SSH_ST_SHELL != s_state || !s_chan_open) {
        return OPRT_COM_ERROR;
    }

    payload = __ssh_payload_area(&cap);

    while (off < len) {
        uint32_t chunk;
        uint32_t wait_start;

        /* 等待服务器窗口，窗口只增不减，读循环里直接累加 */
        wait_start = __ssh_now();
        while (0 == s_remote_window && !s_abort &&
               (__ssh_now() - wait_start) < 3000) {
            tal_system_sleep(20);
        }
        if (0 == s_remote_window) {
            PR_ERR("send stalled: window=0 maxpkt=%u", (unsigned int)s_remote_maxpkt);
            return OPRT_COM_ERROR;
        }

        chunk = len - off;
        if (chunk > s_remote_maxpkt) {
            chunk = s_remote_maxpkt;
        }
        if (chunk > s_remote_window) {
            chunk = s_remote_window;
        }
        if (chunk > cap - 9) {
            chunk = cap - 9;
        }

        tal_mutex_lock(s_tx_lock);

        __wr_init(&w, payload, cap);
        __wr_u8(&w, SSH_MSG_CHANNEL_DATA);
        __wr_u32(&w, s_remote_chan);
        __wr_str(&w, data + off, chunk);
        if (w.err) {
            tal_mutex_unlock(s_tx_lock);
            return OPRT_COM_ERROR;
        }

        rt = __ssh_packet_commit(w.len);
        if (OPRT_OK != rt) {
            tal_mutex_unlock(s_tx_lock);
            return rt;
        }
        tal_mutex_unlock(s_tx_lock);

        s_remote_window -= chunk;
        off += chunk;
    }

    return OPRT_OK;
}

int ssh_client_resize(uint16_t cols, uint16_t rows)
{
    uint32_t cap;
    SSH_WR_T w;
    int rt = OPRT_OK;

    if (SSH_ST_SHELL != s_state) {
        return OPRT_COM_ERROR;
    }

    /* window-change 不需要回复，want_reply = FALSE */
    tal_mutex_lock(s_tx_lock);
    __wr_init(&w, __ssh_payload_area(&cap), cap);
    __wr_u8(&w, SSH_MSG_CHANNEL_REQUEST);
    __wr_u32(&w, s_remote_chan);
    __wr_cstr(&w, "window-change");
    __wr_u8(&w, 0);
    __wr_u32(&w, (uint32_t)cols);
    __wr_u32(&w, (uint32_t)rows);
    __wr_u32(&w, 0);
    __wr_u32(&w, 0);
    if (w.err) {
        tal_mutex_unlock(s_tx_lock);
        return OPRT_COM_ERROR;
    }
    rt = __ssh_packet_commit(w.len);
    tal_mutex_unlock(s_tx_lock);

    return rt;
}

const char *ssh_client_last_error(void)
{
    return s_last_error;
}

const char *ssh_client_hostkey_fp(void)
{
    return s_hostkey_fp;
}

const char *ssh_client_hostkey_type(void)
{
    return s_hostkey_type;
}

SSH_ERR_KIND_E ssh_client_err_kind(void)
{
    return s_err_kind;
}

bool ssh_client_hostkey_new(void)
{
    return s_hostkey_new;
}

int ssh_client_forget_hostkey(const char *host)
{
    char key[128];
    size_t i;
    int n = 0;

    if (NULL == host || '\0' == host[0]) {
        return 0;
    }
    /* KV 没有列举接口，只能按已知键名逐个删：两种带类型的键 + 旧版无类型键。
     * 旧键必须一起删——不删的话"信任新指纹"后重连，新键虽写上了，但只要新键
     * 写失败（flash 满等）就又会撞上旧的"类型未知"记录，永远连不上 */
    for (i = 0; i < sizeof(s_hostkey_types) / sizeof(s_hostkey_types[0]); i++) {
        __ssh_hostkey_kv_key(key, sizeof(key), host, s_hostkey_types[i]);
        if (0 == tal_kv_del(key)) {
            n++;
        }
    }
    __ssh_hostkey_kv_key(key, sizeof(key), host, NULL);
    if (0 == tal_kv_del(key)) {
        n++;
    }
    PR_NOTICE("forget host key of %s: %d record(s) removed", host, n);
    return n;
}

bool ssh_client_has_hostkey(const char *host)
{
    char key[128];
    uint8_t *val = NULL;
    size_t len = 0;
    size_t i;
    bool found = false;

    if (NULL == host || '\0' == host[0]) {
        return false;
    }
    for (i = 0; i < sizeof(s_hostkey_types) / sizeof(s_hostkey_types[0]) && !found; i++) {
        __ssh_hostkey_kv_key(key, sizeof(key), host, s_hostkey_types[i]);
        if (0 == tal_kv_get(key, &val, &len) && NULL != val && len > 0) {
            found = true;
        }
        if (NULL != val) {
            tal_kv_free(val);
            val = NULL;
        }
    }
    if (!found) {
        __ssh_hostkey_kv_key(key, sizeof(key), host, NULL);
        if (0 == tal_kv_get(key, &val, &len) && NULL != val && len > 0) {
            found = true;
        }
        if (NULL != val) {
            tal_kv_free(val);
        }
    }
    return found;
}

const char *ssh_client_kex_info(void)
{
    return SSH_KEX_INFO_TEXT;
}

uint32_t ssh_client_tcp_ms(void)
{
    return s_tcp_ms;
}

uint32_t ssh_client_handshake_ms(void)
{
    return s_hs_ms;
}

uint32_t ssh_client_first_byte_ms(void)
{
    return s_first_byte_ms;
}

uint32_t ssh_client_rx_bytes(void)
{
    return s_rx_bytes;
}

int ssh_client_last_auth(void)
{
    return s_last_auth;
}
