/**
 * @file vnc_client.c
 * @brief P5 VNC(RFB 3.3/3.7/3.8) 客户端
 *
 * 支持：None / VNC auth(DES) 安全类型、raw / copyrect 编码、DesktopSize 伪编码，
 * 32bpp(RGB888) 与 16bpp(RGB565) 像素格式；远端画面按整数比例缩放到显示区。
 */
#include "vnc_client.h"
#include "des_ecb.h"

#include "tal_api.h"
#include "tal_network.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/******************************************************************************
 *                                  常量
 ******************************************************************************/
#define VNC_DEFAULT_PORT        5900
#define VNC_IO_TIMEOUT_MS       500
#define VNC_HS_TIMEOUT_MS       15000
#define VNC_IDLE_TIMEOUT_MS     12000
#define VNC_MAX_DIM             4096
#define VNC_DEF_DST_W           320
#define VNC_DEF_DST_H           352
#define VNC_FRAME_WAIT_MS       60
#define VNC_CLIENT_NAME         "T5 Terminal"

/* 会话中断后的自动重试上限：3 次，退避 1s/2s/4s，绝不无限重连 */
#define VNC_RETRY_MAX           3

/* FreeRTOS 栈水位（configUSE_TRACE_FACILITY=1）；传 NULL 表示当前任务 */
extern unsigned int uxTaskGetStackHighWaterMark(void *xTask);

#define VNC_MSG_FB_UPDATE       0
#define VNC_MSG_SET_COLOUR_MAP  1
#define VNC_MSG_BELL            2
#define VNC_MSG_CUT_TEXT        3

#define VNC_ENC_RAW             0
#define VNC_ENC_COPYRECT        1
#define VNC_ENC_HEXTILE         5
#define VNC_ENC_DESKTOP_SIZE    (-223)

#define VNC_SEC_NONE            1
#define VNC_SEC_VNC_AUTH        2

/******************************************************************************
 *                                  状态
 ******************************************************************************/
typedef struct {
    uint8_t bpp;
    uint8_t depth;
    uint8_t bigendian;
    uint8_t truecolor;
    uint16_t rmax;
    uint16_t gmax;
    uint16_t bmax;
    uint8_t rshift;
    uint8_t gshift;
    uint8_t bshift;
} VNC_PF_T;

typedef enum {
    VNC_FAST_NONE = 0,
    VNC_FAST_RGB888, /* 32bpp, shift 16/8/0, max 255 */
    VNC_FAST_RGB565, /* 16bpp, shift 11/5/0, max 31/63/31 */
} VNC_FAST_E;

static bool s_inited = false;
static volatile VNC_STATE_E s_state = VNC_ST_IDLE;
static volatile bool s_abort = false;
static volatile bool s_thread_alive = false;
static volatile bool s_streaming = false;
static volatile bool s_need_full = false;
static THREAD_HANDLE s_thread = NULL;
static SEM_HANDLE s_exit_sem = NULL;
static MUTEX_HANDLE s_tx_lock = NULL;
static MUTEX_HANDLE s_fb_lock = NULL;

static VNC_CFG_T s_cfg;
static int s_fd = -1;
static int s_server_minor = 8;
static int s_security = 0;

static char s_last_error[96];
static char s_desktop_name[64];

static uint16_t s_remote_w = 0;
static uint16_t s_remote_h = 0;
static uint16_t s_dst_w = VNC_DEF_DST_W;
static uint16_t s_dst_h = VNC_DEF_DST_H;

/* 缩放盒：远端画面在显示区内的整数缩放尺寸与偏移 */
static uint16_t s_sc_w = 0;
static uint16_t s_sc_h = 0;
static uint16_t s_off_x = 0;
static uint16_t s_off_y = 0;

/* 每个源像素对应的目标像素区间 [d0, d1)，用于“源→目标”反向映射 */
static uint16_t *s_xmap = NULL; /* 2 * remote_w */
static uint16_t *s_ymap = NULL; /* 2 * remote_h */

/* 1:1 且无偏移：跳过映射查表，直接按行搬（最常见的 320x352 场景） */
static bool s_identity = false;

static uint16_t *s_fb = NULL; /* dst_w * dst_h RGB565 */
static uint8_t *s_row = NULL; /* 单行原始像素缓冲 VNC_MAX_DIM * 4 */

static VNC_PF_T s_pf;
static VNC_FAST_E s_fast = VNC_FAST_NONE;

static uint32_t s_open_start = 0;
static uint32_t s_tcp_ms = 0;
static uint32_t s_hs_ms = 0;
static uint32_t s_first_frame_ms = 0;
static uint32_t s_rx_bytes = 0;
static uint32_t s_frames = 0;

/* 帧交接：网络线程写 s_fb，序号递增；LVGL 线程按序号整帧拷走 */
static volatile uint32_t s_fb_seq = 0;
static volatile uint32_t s_fb_copied = 0;
static uint32_t s_dropped = 0;

/* ---------- 断线自愈 ---------- */
static volatile bool s_ever_ready = false;  /* 本次会话是否到过 READY */
static volatile bool s_user_closed = false; /* 用户主动 close，不再自动重试 */
static uint8_t s_retry_count = 0;           /* 已用重试次数 0..VNC_RETRY_MAX */
static uint32_t s_down_ms = 0;              /* 首次断线检测时刻（0=当前未断） */
static uint32_t s_recover_ms = 0;           /* 断->READY 实测 */
static uint32_t s_downtime_ms = 0;          /* 断线持续时长 */
static uint16_t s_stack_wm = 0;             /* 线程栈水位（word） */
static char s_notice[96];                   /* 重试耗尽后的用户提示 */

/******************************************************************************
 *                                  工具
 ******************************************************************************/
static uint32_t __vnc_now(void)
{
    return (uint32_t)tal_system_get_millisecond();
}

static void __vnc_set_err(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(s_last_error, sizeof(s_last_error), fmt, ap);
    va_end(ap);

    PR_ERR("vnc error: %s", s_last_error);
    s_state = VNC_ST_ERROR;
}

static int __vnc_send(const void *buf, uint32_t len)
{
    uint32_t sent = 0;

    if (s_fd < 0) {
        return OPRT_COM_ERROR;
    }
    while (sent < len) {
        int n = tal_net_send(s_fd, (const uint8_t *)buf + sent, (size_t)(len - sent));

        if (n <= 0) {
            if (!s_abort) {
                __vnc_set_err("tcp send failed");
            }
            return OPRT_COM_ERROR;
        }
        sent += (uint32_t)n;
    }
    return OPRT_OK;
}

static int __vnc_read_exact(uint8_t *dst, uint32_t n, uint32_t timeout_ms)
{
    uint32_t got = 0;
    uint32_t start = __vnc_now();

    while (got < n) {
        int r;

        if (s_abort) {
            return OPRT_COM_ERROR;
        }
        r = tal_net_recv(s_fd, dst + got, (size_t)(n - got));
        if (r > 0) {
            got += (uint32_t)r;
            s_rx_bytes += (uint32_t)r;
            continue;
        }
        if (0 == r) {
            if (!s_abort) {
                __vnc_set_err("peer closed connection");
            }
            return OPRT_COM_ERROR;
        }
        if ((__vnc_now() - start) >= timeout_ms) {
            return OPRT_TIMEOUT;
        }
    }
    return OPRT_OK;
}

static uint16_t __vnc_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t __vnc_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* ---------- 像素格式 ---------- */

static void __vnc_set_fast_path(void)
{
    s_fast = VNC_FAST_NONE;

    if (!s_pf.truecolor) {
        return;
    }
    if (32 == s_pf.bpp && 255 == s_pf.rmax && 255 == s_pf.gmax && 255 == s_pf.bmax &&
        16 == s_pf.rshift && 8 == s_pf.gshift && 0 == s_pf.bshift) {
        s_fast = VNC_FAST_RGB888;
    } else if (16 == s_pf.bpp && 31 == s_pf.rmax && 63 == s_pf.gmax && 31 == s_pf.bmax &&
               11 == s_pf.rshift && 5 == s_pf.gshift && 0 == s_pf.bshift) {
        s_fast = VNC_FAST_RGB565;
    }
}

/* 通用（非快路）转换：按位深/掩码缩放到 5-6-5 */
static uint16_t __vnc_px_slow(uint32_t px)
{
    uint32_t r = 0;
    uint32_t g = 0;
    uint32_t b = 0;

    if (s_pf.rmax) {
        r = (px >> s_pf.rshift) & s_pf.rmax;
        r = (r * 31 + (s_pf.rmax >> 1)) / s_pf.rmax;
    }
    if (s_pf.gmax) {
        g = (px >> s_pf.gshift) & s_pf.gmax;
        g = (g * 63 + (s_pf.gmax >> 1)) / s_pf.gmax;
    }
    if (s_pf.bmax) {
        b = (px >> s_pf.bshift) & s_pf.bmax;
        b = (b * 31 + (s_pf.bmax >> 1)) / s_pf.bmax;
    }

    return (uint16_t)((r << 11) | (g << 5) | b);
}

static uint16_t __vnc_px_to_565(const uint8_t *p)
{
    uint32_t px;

    if (VNC_FAST_RGB888 == s_fast) {
        uint32_t r, g, b;

        if (s_pf.bigendian) {
            px = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
        } else {
            px = ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
        }
        r = (px >> 16) & 0xff;
        g = (px >> 8) & 0xff;
        b = px & 0xff;

        return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }

    if (VNC_FAST_RGB565 == s_fast) {
        if (s_pf.bigendian) {
            return __vnc_be16(p);
        }
        return (uint16_t)(((uint16_t)p[1] << 8) | p[0]);
    }

    if (s_pf.bigendian) {
        px = (4 == s_pf.bpp / 8) ? __vnc_be32(p) : __vnc_be16(p);
    } else if (4 == s_pf.bpp / 8) {
        px = ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
    } else {
        px = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
    }

    return __vnc_px_slow(px);
}

/* 整行转换：常见 32bpp RGB888 走无分支快路径，其余退回逐像素 */
static void __vnc_row_to_565(const uint8_t *src, uint16_t *dst, uint32_t n, uint32_t bpp)
{
    if (VNC_FAST_RGB888 == s_fast && 4 == bpp) {
        if (s_pf.bigendian) {
            for (uint32_t i = 0; i < n; i++) {
                const uint8_t *p = src + i * 4;

                dst[i] = (uint16_t)(((p[1] >> 3) << 11) | ((p[2] >> 2) << 5) | (p[3] >> 3));
            }
        } else {
            for (uint32_t i = 0; i < n; i++) {
                const uint8_t *p = src + i * 4;

                dst[i] = (uint16_t)(((p[2] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[0] >> 3));
            }
        }
        return;
    }
    if (VNC_FAST_RGB565 == s_fast && 2 == bpp) {
        if (s_pf.bigendian) {
            for (uint32_t i = 0; i < n; i++) {
                const uint8_t *p = src + i * 2;

                dst[i] = (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
            }
        } else {
            for (uint32_t i = 0; i < n; i++) {
                dst[i] = (uint16_t)(((uint16_t)src[i * 2 + 1] << 8) | src[i * 2]);
            }
        }
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        dst[i] = __vnc_px_to_565(src + i * bpp);
    }
}

/* ---------- 缩放映射 ---------- */

static void __vnc_build_maps(void)
{
    uint32_t i;

    if (s_remote_w == 0 || s_remote_h == 0 || s_xmap == NULL || s_ymap == NULL) {
        return;
    }

    /* 等比缩放到显示区内，小画面保持 1:1 不放大，两侧留黑 */
    if (s_remote_w <= s_dst_w && s_remote_h <= s_dst_h) {
        s_sc_w = s_remote_w;
        s_sc_h = s_remote_h;
    } else if ((uint64_t)s_remote_w * s_dst_h >= (uint64_t)s_remote_h * s_dst_w) {
        s_sc_w = s_dst_w;
        s_sc_h = (uint16_t)((uint64_t)s_remote_h * s_dst_w / s_remote_w);
    } else {
        s_sc_h = s_dst_h;
        s_sc_w = (uint16_t)((uint64_t)s_remote_w * s_dst_h / s_remote_h);
    }
    if (s_sc_w > s_dst_w) {
        s_sc_w = s_dst_w;
    }
    if (s_sc_h > s_dst_h) {
        s_sc_h = s_dst_h;
    }

    s_off_x = (uint16_t)((s_dst_w - s_sc_w) / 2);
    s_off_y = (uint16_t)((s_dst_h - s_sc_h) / 2);

    /* 源尺寸等于缩放盒且无偏移时，后续可整行直搬，跳过查表 */
    s_identity = (bool)(s_sc_w == s_remote_w && s_sc_h == s_remote_h && 0 == s_off_x && 0 == s_off_y);

    for (i = 0; i < s_remote_w; i++) {
        uint32_t d0 = (uint32_t)(((uint64_t)i * s_sc_w + s_remote_w - 1) / s_remote_w);
        uint32_t d1 = (uint32_t)(((uint64_t)(i + 1) * s_sc_w + s_remote_w - 1) / s_remote_w);
        uint32_t a = s_off_x + d0;
        uint32_t b = s_off_x + d1;

        if (a > s_dst_w) {
            a = s_dst_w;
        }
        if (b > s_dst_w) {
            b = s_dst_w;
        }
        s_xmap[2 * i] = (uint16_t)a;
        s_xmap[2 * i + 1] = (uint16_t)b;
    }
    for (i = 0; i < s_remote_h; i++) {
        uint32_t d0 = (uint32_t)(((uint64_t)i * s_sc_h + s_remote_h - 1) / s_remote_h);
        uint32_t d1 = (uint32_t)(((uint64_t)(i + 1) * s_sc_h + s_remote_h - 1) / s_remote_h);
        uint32_t a = s_off_y + d0;
        uint32_t b = s_off_y + d1;

        if (a > s_dst_h) {
            a = s_dst_h;
        }
        if (b > s_dst_h) {
            b = s_dst_h;
        }
        s_ymap[2 * i] = (uint16_t)a;
        s_ymap[2 * i + 1] = (uint16_t)b;
    }

    PR_NOTICE("VNC view %ux%u -> %ux%u at (%u,%u) in %ux%u", s_remote_w, s_remote_h, s_sc_w,
              s_sc_h, s_off_x, s_off_y, s_dst_w, s_dst_h);
}

/* ---------- 帧交接 ---------- */

static void __vnc_fb_wait(void)
{
    uint32_t t0 = __vnc_now();

    while (s_fb_seq != s_fb_copied) {
        if (s_abort) {
            return;
        }
        if ((__vnc_now() - t0) >= VNC_FRAME_WAIT_MS) {
            /* UI 没来得及取走，允许覆盖（可能撕裂，但不阻塞收流） */
            s_dropped++;
            return;
        }
        tal_system_sleep(5);
    }
}

/******************************************************************************
 *                              协议：握手
 ******************************************************************************/
static int __vnc_tcp_connect(void)
{
    TUYA_IP_ADDR_T addr;
    uint32_t start;
    int rt;

    s_state = VNC_ST_CONNECTING;

    addr = tal_net_str2addr(s_cfg.host);
    if (0 == addr) {
        rt = tal_net_gethostbyname(s_cfg.host, &addr);
        if (OPRT_OK != rt || 0 == addr) {
            __vnc_set_err("resolve %s failed", s_cfg.host);
            return OPRT_COM_ERROR;
        }
    }

    start = __vnc_now();
    s_fd = tal_net_socket_create(PROTOCOL_TCP);
    if (s_fd < 0) {
        __vnc_set_err("socket create failed");
        return OPRT_COM_ERROR;
    }
    (void)tal_net_set_timeout(s_fd, VNC_IO_TIMEOUT_MS, TRANS_RECV);
    (void)tal_net_set_timeout(s_fd, 5000, TRANS_SEND);

    rt = tal_net_connect(s_fd, addr, s_cfg.port);
    s_tcp_ms = __vnc_now() - start;
    if (OPRT_OK != rt) {
        __vnc_set_err("tcp connect %s:%u failed", s_cfg.host, (unsigned)s_cfg.port);
        tal_net_close(s_fd);
        s_fd = -1;
        return OPRT_COM_ERROR;
    }

    PR_NOTICE("VNC tcp connected %s:%u in %u ms", s_cfg.host, (unsigned)s_cfg.port,
              (unsigned)s_tcp_ms);
    return OPRT_OK;
}

static int __vnc_version_exchange(void)
{
    uint8_t buf[16];
    char out[13];
    int minor;
    int rt;

    s_state = VNC_ST_HANDSHAKE;

    /* 服务器先发版本串：RFB xxx.yyy\n */
    if (0 != (rt = __vnc_read_exact(buf, 12, VNC_HS_TIMEOUT_MS))) {
        if (OPRT_TIMEOUT != rt) {
            __vnc_set_err("read server version failed");
        } else {
            __vnc_set_err("server version timeout");
        }
        return OPRT_COM_ERROR;
    }
    buf[12] = '\0';

    if (0 != memcmp(buf, "RFB ", 4)) {
        __vnc_set_err("not a RFB server: %.12s", (const char *)buf);
        return OPRT_COM_ERROR;
    }
    minor = atoi((const char *)buf + 8);
    if (minor > 8) {
        minor = 8;
    }
    if (minor < 3) {
        minor = 3;
    }
    s_server_minor = minor;

    snprintf(out, sizeof(out), "RFB 003.%03d\n", minor);
    if (0 != __vnc_send(out, 12)) {
        return OPRT_COM_ERROR;
    }

    PR_NOTICE("VNC server version %.12s -> reply 3.%03d", (const char *)buf, minor);
    return OPRT_OK;
}

static uint8_t __vnc_bitrev8(uint8_t v)
{
    uint8_t r = 0;

    for (int i = 0; i < 8; i++) {
        if (v & (1u << i)) {
            r |= (uint8_t)(1u << (7 - i));
        }
    }
    return r;
}

static int __vnc_auth_vnc(void)
{
    uint8_t challenge[16];
    uint8_t response[16];
    uint8_t key[8];

    if (0 != __vnc_read_exact(challenge, 16, VNC_HS_TIMEOUT_MS)) {
        __vnc_set_err("read vnc challenge failed");
        return OPRT_COM_ERROR;
    }

    /* VNC auth 的 DES key 是口令每字节比特反转后补齐 8 字节 */
    for (int i = 0; i < 8; i++) {
        uint8_t c = (i < (int)strlen(s_cfg.password)) ? (uint8_t)s_cfg.password[i] : 0;

        key[i] = __vnc_bitrev8(c);
    }

    des_ecb_encrypt(key, challenge, response);
    des_ecb_encrypt(key, challenge + 8, response + 8);

    if (0 != __vnc_send(response, 16)) {
        return OPRT_COM_ERROR;
    }
    return OPRT_OK;
}

static int __vnc_security(void)
{
    uint8_t buf[8];
    uint8_t types[16];
    int count = 0;
    int chosen = 0;
    bool offers_auth = false;
    bool offers_none = false;
    int rt;

    if (s_server_minor >= 7) {
        if (0 != (rt = __vnc_read_exact(buf, 1, VNC_HS_TIMEOUT_MS))) {
            __vnc_set_err("read security count failed");
            return OPRT_COM_ERROR;
        }
        count = buf[0];
        if (count <= 0) {
            /* 服务器拒绝连接：u32 原因长度 + 原因字符串（3.7/3.8） */
            uint8_t reason[64] = {0};

            if (0 == __vnc_read_exact(buf, 4, 2000)) {
                uint32_t n = __vnc_be32(buf);

                if (n > sizeof(reason) - 1) {
                    n = sizeof(reason) - 1;
                }
                (void)__vnc_read_exact(reason, n, 2000);
                reason[n] = '\0';
                __vnc_set_err("server refused: %s", (const char *)reason);
            } else {
                __vnc_set_err("server refused: no security types");
            }
            return OPRT_COM_ERROR;
        }
        if (count > (int)sizeof(types)) {
            count = (int)sizeof(types);
        }
        if (0 != (rt = __vnc_read_exact(types, (uint32_t)count, VNC_HS_TIMEOUT_MS))) {
            __vnc_set_err("read security types failed");
            return OPRT_COM_ERROR;
        }

        for (int i = 0; i < count; i++) {
            PR_DEBUG("VNC security type offered: %d", types[i]);
            if (VNC_SEC_VNC_AUTH == types[i]) {
                offers_auth = true;
            } else if (VNC_SEC_NONE == types[i]) {
                offers_none = true;
            }
        }

        /* 有口令优先 VNC auth，否则退 None */
        if ('\0' != s_cfg.password[0]) {
            for (int i = 0; i < count; i++) {
                if (VNC_SEC_VNC_AUTH == types[i]) {
                    chosen = VNC_SEC_VNC_AUTH;
                    break;
                }
            }
        }
        if (0 == chosen) {
            for (int i = 0; i < count; i++) {
                if (VNC_SEC_NONE == types[i]) {
                    chosen = VNC_SEC_NONE;
                    break;
                }
            }
        }
    } else {
        /* 3.3：服务器直接给 u32 安全类型 */
        if (0 != (rt = __vnc_read_exact(buf, 4, VNC_HS_TIMEOUT_MS))) {
            __vnc_set_err("read security type(3.3) failed");
            return OPRT_COM_ERROR;
        }
        chosen = (int)__vnc_be32(buf);
        offers_none = (VNC_SEC_NONE == chosen);
    }

    /* 服务器只给 None：连接照常，但必须留痕（客户端连的是第三方服务器） */
    if (!offers_auth && offers_none) {
        PR_WARN("vnc security: server offers None only, unauthenticated");
        if ('\0' != s_cfg.password[0]) {
            PR_WARN("vnc security: server ignored configured password (None only)");
        }
    }

    if (0 == chosen) {
        __vnc_set_err("no supported security type (need None or VNC auth)");
        return OPRT_COM_ERROR;
    }
    if (VNC_SEC_VNC_AUTH == chosen && '\0' == s_cfg.password[0]) {
        __vnc_set_err("server requires password, set one in CFG");
        return OPRT_COM_ERROR;
    }

    s_security = chosen;
    if (s_server_minor >= 7) {
        buf[0] = (uint8_t)chosen;
        if (0 != __vnc_send(buf, 1)) {
            return OPRT_COM_ERROR;
        }
    }

    if (VNC_SEC_VNC_AUTH == chosen) {
        if (0 != __vnc_auth_vnc()) {
            return OPRT_COM_ERROR;
        }
    }

    /* 安全结果：3.8 一定发；3.7 只有 VNC auth 才发；3.3 不发 */
    if (s_server_minor >= 8 || (VNC_SEC_VNC_AUTH == chosen && s_server_minor >= 7)) {
        if (0 != (rt = __vnc_read_exact(buf, 4, VNC_HS_TIMEOUT_MS))) {
            __vnc_set_err("read security result failed");
            return OPRT_COM_ERROR;
        }
        if (0 != __vnc_be32(buf)) {
            char reason[64] = "check password";

            if (s_server_minor >= 8 && 0 == __vnc_read_exact(buf, 4, 1000)) {
                uint32_t n = __vnc_be32(buf);

                if (n > sizeof(reason) - 1) {
                    n = sizeof(reason) - 1;
                }
                if (n) {
                    (void)__vnc_read_exact((uint8_t *)reason, n, 1000);
                    reason[n] = '\0';
                }
            }
            __vnc_set_err("auth failed: %s", reason);
            return OPRT_COM_ERROR;
        }
    }

    PR_NOTICE("VNC security ok: %s", (VNC_SEC_VNC_AUTH == chosen) ? "VNC auth(DES)" : "None");
    return OPRT_OK;
}

static int __vnc_server_init(void)
{
    uint8_t buf[24];
    uint32_t name_len;
    int rt;

    buf[0] = s_cfg.shared ? 1 : 0;
    if (0 != __vnc_send(buf, 1)) {
        return OPRT_COM_ERROR;
    }

    if (0 != (rt = __vnc_read_exact(buf, 4, VNC_HS_TIMEOUT_MS))) {
        __vnc_set_err("read serverinit size failed");
        return OPRT_COM_ERROR;
    }
    s_remote_w = __vnc_be16(buf);
    s_remote_h = __vnc_be16(buf + 2);

    if (0 != (rt = __vnc_read_exact(buf, 16, VNC_HS_TIMEOUT_MS))) {
        __vnc_set_err("read serverinit format failed");
        return OPRT_COM_ERROR;
    }
    s_pf.bpp = buf[0];
    s_pf.depth = buf[1];
    s_pf.bigendian = buf[2];
    s_pf.truecolor = buf[3];
    s_pf.rmax = __vnc_be16(buf + 4);
    s_pf.gmax = __vnc_be16(buf + 6);
    s_pf.bmax = __vnc_be16(buf + 8);
    s_pf.rshift = buf[10];
    s_pf.gshift = buf[11];
    s_pf.bshift = buf[12];

    if (0 != (rt = __vnc_read_exact(buf, 4, VNC_HS_TIMEOUT_MS))) {
        __vnc_set_err("read serverinit name len failed");
        return OPRT_COM_ERROR;
    }
    name_len = __vnc_be32(buf);
    if (name_len > 0) {
        uint32_t n = (name_len > sizeof(s_desktop_name) - 1) ? (uint32_t)(sizeof(s_desktop_name) - 1)
                                                             : name_len;

        if (0 != (rt = __vnc_read_exact((uint8_t *)s_desktop_name, n, VNC_HS_TIMEOUT_MS))) {
            __vnc_set_err("read desktop name failed");
            return OPRT_COM_ERROR;
        }
        s_desktop_name[n] = '\0';
        /* 名字超过缓冲的部分还要读掉，否则字节流错位 */
        for (uint32_t left = name_len - n; left > 0;) {
            uint32_t chunk = (left > 64) ? 64 : left;
            uint8_t skip[64];

            if (0 != (rt = __vnc_read_exact(skip, chunk, VNC_HS_TIMEOUT_MS))) {
                __vnc_set_err("skip desktop name failed");
                return OPRT_COM_ERROR;
            }
            left -= chunk;
        }
    } else {
        s_desktop_name[0] = '\0';
    }

    if (0 == s_remote_w || 0 == s_remote_h || s_remote_w > VNC_MAX_DIM || s_remote_h > VNC_MAX_DIM) {
        __vnc_set_err("bad remote size %ux%u", s_remote_w, s_remote_h);
        return OPRT_COM_ERROR;
    }

    /* 让服务器统一用 32bpp RGB888 输出，回退也要能解 16/32bpp */
    {
        /* SetPixelFormat 共 20 字节：类型 1 + 填充 3 + 像素格式 16 */
        uint8_t pf[20];

        pf[0] = 0; /* message-type SetPixelFormat */
        pf[1] = 0;
        pf[2] = 0;
        pf[3] = 0;
        pf[4] = 32;   /* bpp */
        pf[5] = 24;   /* depth */
        pf[6] = 0;    /* big-endian */
        pf[7] = 1;    /* true-color */
        pf[8] = 0;
        pf[9] = 255;
        pf[10] = 0;
        pf[11] = 255;
        pf[12] = 0;
        pf[13] = 255;
        pf[14] = 16;
        pf[15] = 8;
        pf[16] = 0;
        pf[17] = 0;
        pf[18] = 0;
        pf[19] = 0; /* 像素格式尾部 3 字节 padding */

        if (0 != __vnc_send(pf, sizeof(pf))) {
            return OPRT_COM_ERROR;
        }
    }

    /* encodings: raw + hextile + copyrect + DesktopSize */
    {
        uint8_t enc[4 + 4 * 4];
        int32_t list[4] = {VNC_ENC_RAW, VNC_ENC_HEXTILE, VNC_ENC_COPYRECT, VNC_ENC_DESKTOP_SIZE};

        enc[0] = 2; /* SetEncodings */
        enc[1] = 0;
        enc[2] = 0;
        enc[3] = 4;
        for (int i = 0; i < 4; i++) {
            enc[4 + i * 4 + 0] = (uint8_t)((uint32_t)list[i] >> 24);
            enc[4 + i * 4 + 1] = (uint8_t)((uint32_t)list[i] >> 16);
            enc[4 + i * 4 + 2] = (uint8_t)((uint32_t)list[i] >> 8);
            enc[4 + i * 4 + 3] = (uint8_t)((uint32_t)list[i]);
        }
        if (0 != __vnc_send(enc, sizeof(enc))) {
            return OPRT_COM_ERROR;
        }
    }

    s_fast = VNC_FAST_NONE;
    __vnc_set_fast_path();
    __vnc_build_maps();
    s_hs_ms = __vnc_now() - s_open_start;

    PR_NOTICE("VNC serverinit: %ux%u name=[%s] bpp=%u fast=%d hs=%ums", s_remote_w, s_remote_h,
              s_desktop_name, s_pf.bpp, (int)s_fast, (unsigned)s_hs_ms);
    return OPRT_OK;
}

/******************************************************************************
 *                              协议：画面更新
 ******************************************************************************/
/* 统一 rect 边界口径（raw / hextile / copyrect 共用）：
 * rx/ry 是协议读出的 int32，负值经 (uint32_t) 会变成巨型偏移把目标行写飞；
 * rw/rh 无上限会让循环失控。bpp 另由各函数单独校验（copyrect 不用 bpp）。 */
static inline bool __vnc_rect_ok(int32_t rx, int32_t ry, uint32_t rw, uint32_t rh)
{
    return rx >= 0 && ry >= 0 && rw <= VNC_MAX_DIM && rh <= VNC_MAX_DIM;
}

static int __vnc_draw_raw(int32_t rx, int32_t ry, uint32_t rw, uint32_t rh)
{
    uint32_t bpp = s_pf.bpp / 8;
    uint32_t sy;

    /* bpp>4 时 rw*bpp 会超过 16KB 行缓冲（恶意服务器可在 ServerInit 把 bpp 设成 64） */
    if (0 == bpp || bpp > 4 || !__vnc_rect_ok(rx, ry, rw, rh)) {
        __vnc_set_err("bad raw rect %ux%u bpp=%u", rw, rh, s_pf.bpp);
        return OPRT_COM_ERROR;
    }

    /* 1:1 无偏移：整行转换后直接写入目标行，省掉逐像素查表与内层双循环 */
    if (s_identity) {
        for (sy = 0; sy < rh; sy++) {
            uint32_t src_y = (uint32_t)ry + sy;
            uint32_t n = rw;
            uint16_t *dst_row;

            if (0 != __vnc_read_exact(s_row, rw * bpp, VNC_IDLE_TIMEOUT_MS)) {
                __vnc_set_err("read raw row failed");
                return OPRT_COM_ERROR;
            }
            if (src_y >= s_remote_h) {
                continue;
            }
            if (rx >= (int32_t)s_remote_w) {
                continue;
            }
            if ((uint32_t)rx + n > s_remote_w) {
                n = s_remote_w - (uint32_t)rx;
            }
            dst_row = s_fb + (size_t)src_y * s_dst_w + (size_t)rx;
            __vnc_row_to_565(s_row, dst_row, n, bpp);
        }
        return OPRT_OK;
    }

    for (sy = 0; sy < rh; sy++) {
        uint32_t src_y = (uint32_t)ry + sy;
        uint16_t dy0, dy1;

        if (0 != __vnc_read_exact(s_row, rw * bpp, VNC_IDLE_TIMEOUT_MS)) {
            __vnc_set_err("read raw row failed");
            return OPRT_COM_ERROR;
        }
        if (src_y >= s_remote_h) {
            continue;
        }
        dy0 = s_ymap[2 * src_y];
        dy1 = s_ymap[2 * src_y + 1];
        if (dy0 >= dy1) {
            continue;
        }

        for (uint32_t sx = 0; sx < rw; sx++) {
            uint32_t src_x = (uint32_t)rx + sx;
            uint16_t dx0, dx1;
            uint16_t c;

            if (src_x >= s_remote_w) {
                continue;
            }
            dx0 = s_xmap[2 * src_x];
            dx1 = s_xmap[2 * src_x + 1];
            if (dx0 >= dx1) {
                continue;
            }

            c = __vnc_px_to_565(s_row + sx * bpp);
            for (uint16_t dy = dy0; dy < dy1; dy++) {
                uint16_t *row = s_fb + (uint32_t)dy * s_dst_w;

                for (uint16_t dx = dx0; dx < dx1; dx++) {
                    row[dx] = c;
                }
            }
        }
    }

    return OPRT_OK;
}

static int __vnc_copy_rect(int32_t rx, int32_t ry, uint32_t rw, uint32_t rh)
{
    uint8_t buf[4];
    uint16_t src_x0, src_y0;

    if (!__vnc_rect_ok(rx, ry, rw, rh)) {
        __vnc_set_err("bad copyrect %dx%d %ux%u", (int)rx, (int)ry, rw, rh);
        return OPRT_COM_ERROR;
    }
    if (0 != __vnc_read_exact(buf, 4, VNC_IDLE_TIMEOUT_MS)) {
        __vnc_set_err("read copyrect src failed");
        return OPRT_COM_ERROR;
    }
    src_x0 = __vnc_be16(buf);
    src_y0 = __vnc_be16(buf + 2);

    for (uint32_t sy = 0; sy < rh; sy++) {
        uint32_t dsrc_y = (uint32_t)ry + sy;
        uint32_t osrc_y = (uint32_t)src_y0 + sy;
        uint16_t dy0, dy1, ody0;

        if (dsrc_y >= s_remote_h || osrc_y >= s_remote_h) {
            continue;
        }
        dy0 = s_ymap[2 * dsrc_y];
        dy1 = s_ymap[2 * dsrc_y + 1];
        ody0 = s_ymap[2 * osrc_y];
        if (dy0 >= dy1) {
            continue;
        }

        for (uint32_t sx = 0; sx < rw; sx++) {
            uint32_t dsrc_x = (uint32_t)rx + sx;
            uint32_t osrc_x = (uint32_t)src_x0 + sx;
            uint16_t dx0, dx1, odx0;

            if (dsrc_x >= s_remote_w || osrc_x >= s_remote_w) {
                continue;
            }
            dx0 = s_xmap[2 * dsrc_x];
            dx1 = s_xmap[2 * dsrc_x + 1];
            odx0 = s_xmap[2 * osrc_x];
            if (dx0 >= dx1) {
                continue;
            }

            for (uint16_t dy = dy0; dy < dy1; dy++) {
                uint16_t yy = (uint16_t)(ody0 + (dy - dy0));
                uint16_t *drow = s_fb + (uint32_t)dy * s_dst_w;
                const uint16_t *srow;

                if (yy >= s_dst_h) {
                    yy = s_dst_h - 1;
                }
                srow = s_fb + (uint32_t)yy * s_dst_w;
                for (uint16_t dx = dx0; dx < dx1; dx++) {
                    uint16_t xx = (uint16_t)(odx0 + (dx - dx0));

                    if (xx >= s_dst_w) {
                        xx = s_dst_w - 1;
                    }
                    drow[dx] = srow[xx];
                }
            }
        }
    }
    return OPRT_OK;
}

/* ---------- HEXTILE(5)：16×16 tile，无 zlib，弱网替代 RAW 全量重传 ---------- */

#define VNC_HX_TILE 16

static bool s_seen_hextile = false;

/* 写一个源像素（按 s_xmap/s_ymap 缩放）；1:1 时直接写目标行 */
static void __vnc_put_px(int32_t rx, int32_t ry, uint16_t c)
{
    uint32_t sx = (uint32_t)rx;
    uint32_t sy = (uint32_t)ry;
    uint16_t dx0, dx1, dy0, dy1;

    if (sx >= s_remote_w || sy >= s_remote_h) {
        return;
    }
    if (s_identity) {
        if (sx < s_dst_w && sy < s_dst_h) {
            s_fb[(size_t)sy * s_dst_w + sx] = c;
        }
        return;
    }

    dx0 = s_xmap[2 * sx];
    dx1 = s_xmap[2 * sx + 1];
    dy0 = s_ymap[2 * sy];
    dy1 = s_ymap[2 * sy + 1];
    for (uint16_t dy = dy0; dy < dy1 && dy < s_dst_h; dy++) {
        uint16_t *row = s_fb + (uint32_t)dy * s_dst_w;

        for (uint16_t dx = dx0; dx < dx1 && dx < s_dst_w; dx++) {
            row[dx] = c;
        }
    }
}

/* 填源坐标矩形；1:1 时按行填，省掉逐像素查表 */
static void __vnc_fill_px(int32_t rx, int32_t ry, uint32_t rw, uint32_t rh, uint16_t c)
{
    if (s_identity) {
        for (uint32_t y = 0; y < rh; y++) {
            uint32_t yy = (uint32_t)ry + y;
            uint32_t x0 = (uint32_t)rx;
            uint32_t x1;
            uint16_t *row;

            if (yy >= s_dst_h || x0 >= s_dst_w) {
                continue;
            }
            x1 = x0 + rw;
            if (x1 > s_dst_w) {
                x1 = s_dst_w;
            }
            row = s_fb + (size_t)yy * s_dst_w;
            for (uint32_t x = x0; x < x1; x++) {
                row[x] = c;
            }
        }
        return;
    }

    for (uint32_t y = 0; y < rh; y++) {
        for (uint32_t x = 0; x < rw; x++) {
            __vnc_put_px(rx + (int32_t)x, ry + (int32_t)y, c);
        }
    }
}

static int __vnc_draw_hextile(int32_t rx, int32_t ry, uint32_t rw, uint32_t rh)
{
    uint32_t bpp = s_pf.bpp / 8;
    uint16_t bg = 0;
    uint16_t fg = 0;

    if (0 == bpp || bpp > 4 || !__vnc_rect_ok(rx, ry, rw, rh)) {
        __vnc_set_err("bad hextile rect %ux%u bpp=%u", rw, rh, s_pf.bpp);
        return OPRT_COM_ERROR;
    }
    if (!s_seen_hextile) {
        s_seen_hextile = true;
        PR_NOTICE("VNC hextile on: first rect %dx%d bpp=%u", (int)rw, (int)rh, (unsigned)bpp);
    }

    for (uint32_t ty = 0; ty < rh; ty += VNC_HX_TILE) {
        uint32_t th = (rh - ty > VNC_HX_TILE) ? VNC_HX_TILE : (rh - ty);

        for (uint32_t tx = 0; tx < rw; tx += VNC_HX_TILE) {
            uint32_t tw = (rw - tx > VNC_HX_TILE) ? VNC_HX_TILE : (rw - tx);
            int32_t bx = rx + (int32_t)tx;
            int32_t by = ry + (int32_t)ty;
            uint8_t sub = 0;

            if (0 != __vnc_read_exact(&sub, 1, VNC_IDLE_TIMEOUT_MS)) {
                __vnc_set_err("read hextile subenc failed");
                return OPRT_COM_ERROR;
            }

            /* 0x01 Raw：整块像素直接覆盖 */
            if (sub & 0x01) {
                uint32_t n = tw * th * bpp;

                if (0 != __vnc_read_exact(s_row, n, VNC_IDLE_TIMEOUT_MS)) {
                    __vnc_set_err("read hextile raw tile failed");
                    return OPRT_COM_ERROR;
                }
                if (s_identity) {
                    for (uint32_t y = 0; y < th; y++) {
                        uint32_t yy = (uint32_t)by + y;

                        if (yy >= s_dst_h || bx < 0 || (uint32_t)bx + tw > s_dst_w) {
                            continue;
                        }
                        __vnc_row_to_565(s_row + y * tw * bpp,
                                         s_fb + (size_t)yy * s_dst_w + (uint32_t)bx, tw, bpp);
                    }
                } else {
                    for (uint32_t y = 0; y < th; y++) {
                        for (uint32_t x = 0; x < tw; x++) {
                            __vnc_put_px(bx + (int32_t)x, by + (int32_t)y,
                                         __vnc_px_to_565(s_row + (y * tw + x) * bpp));
                        }
                    }
                }
                continue;
            }

            /* 0x02 背景色；缺省沿用上一 tile 的背景 */
            if (sub & 0x02) {
                if (0 != __vnc_read_exact(s_row, bpp, VNC_IDLE_TIMEOUT_MS)) {
                    __vnc_set_err("read hextile bg failed");
                    return OPRT_COM_ERROR;
                }
                bg = __vnc_px_to_565(s_row);
            }
            __vnc_fill_px(bx, by, tw, th, bg);

            /* 0x04 前景色；缺省沿用上一 tile 的前景 */
            if (sub & 0x04) {
                if (0 != __vnc_read_exact(s_row, bpp, VNC_IDLE_TIMEOUT_MS)) {
                    __vnc_set_err("read hextile fg failed");
                    return OPRT_COM_ERROR;
                }
                fg = __vnc_px_to_565(s_row);
            }

            /* 0x08 子矩形；0x10 表示每个子矩形自带颜色 */
            if (sub & 0x08) {
                uint8_t nsub = 0;
                uint32_t step = (sub & 0x10) ? (bpp + 2) : 2;

                if (0 != __vnc_read_exact(&nsub, 1, VNC_IDLE_TIMEOUT_MS)) {
                    __vnc_set_err("read hextile nsub failed");
                    return OPRT_COM_ERROR;
                }
                if (0 != __vnc_read_exact(s_row, (uint32_t)nsub * step, VNC_IDLE_TIMEOUT_MS)) {
                    __vnc_set_err("read hextile subrects failed");
                    return OPRT_COM_ERROR;
                }

                uint32_t o = 0;

                for (uint32_t i = 0; i < nsub; i++) {
                    uint16_t c = fg;
                    const uint8_t *sxy;

                    if (sub & 0x10) {
                        c = __vnc_px_to_565(s_row + o);
                        o += bpp;
                    }
                    sxy = s_row + o;
                    o += 2;
                    __vnc_fill_px(bx + (int32_t)(sxy[0] >> 4), by + (int32_t)(sxy[0] & 0x0F),
                                  (uint32_t)(sxy[1] >> 4) + 1, (uint32_t)(sxy[1] & 0x0F) + 1, c);
                }
            }
        }
    }

    return OPRT_OK;
}

static int __vnc_handle_fb_update(void)
{
    uint8_t hdr[3];
    uint16_t nrects;
    int rt;

    if (0 != (rt = __vnc_read_exact(hdr, 3, VNC_IDLE_TIMEOUT_MS))) {
        __vnc_set_err("read fbu header failed");
        return OPRT_COM_ERROR;
    }
    nrects = __vnc_be16(hdr + 1);

    /* 先把上一帧交给 UI 取走，避免边写边拷 */
    __vnc_fb_wait();

    for (uint16_t i = 0; i < nrects; i++) {
        uint8_t r[12];
        int32_t x, y, w, h, enc;

        if (s_abort) {
            return OPRT_COM_ERROR;
        }
        if (0 != (rt = __vnc_read_exact(r, 12, VNC_IDLE_TIMEOUT_MS))) {
            __vnc_set_err("read rect header failed");
            return OPRT_COM_ERROR;
        }
        x = (int32_t)__vnc_be16(r);
        y = (int32_t)__vnc_be16(r + 2);
        w = (int32_t)__vnc_be16(r + 4);
        h = (int32_t)__vnc_be16(r + 6);
        enc = (int32_t)__vnc_be32(r + 8);

        if (VNC_ENC_RAW == enc) {
            if (0 != __vnc_draw_raw(x, y, (uint32_t)w, (uint32_t)h)) {
                return OPRT_COM_ERROR;
            }
        } else if (VNC_ENC_HEXTILE == enc) {
            if (0 != __vnc_draw_hextile(x, y, (uint32_t)w, (uint32_t)h)) {
                return OPRT_COM_ERROR;
            }
        } else if (VNC_ENC_COPYRECT == enc) {
            if (0 != __vnc_copy_rect(x, y, (uint32_t)w, (uint32_t)h)) {
                return OPRT_COM_ERROR;
            }
        } else if (VNC_ENC_DESKTOP_SIZE == enc) {
            if (w <= 0 || h <= 0 || w > VNC_MAX_DIM || h > VNC_MAX_DIM) {
                __vnc_set_err("bad desktop size %dx%d", w, h);
                return OPRT_COM_ERROR;
            }
            s_remote_w = (uint16_t)w;
            s_remote_h = (uint16_t)h;
            memset(s_fb, 0, (size_t)s_dst_w * s_dst_h * 2);
            __vnc_build_maps();
            s_need_full = true;
            PR_NOTICE("VNC desktop resized to %dx%d, refetch full frame", s_remote_w, s_remote_h);
        } else {
            __vnc_set_err("unsupported encoding %d", (int)enc);
            return OPRT_COM_ERROR;
        }
    }

    if (s_fb_seq != s_fb_copied) {
        s_dropped++;
    }
    s_fb_seq++;
    s_frames++;
    if (0 == s_first_frame_ms) {
        s_first_frame_ms = __vnc_now() - s_open_start;
        PR_NOTICE("VNC first frame in %u ms (%u rects)", (unsigned)s_first_frame_ms,
                  (unsigned)nrects);
    }
    return OPRT_OK;
}

static int __vnc_request_update(bool incremental)
{
    uint8_t req[10];

    req[0] = 3; /* FramebufferUpdateRequest */
    req[1] = incremental ? 1 : 0;
    req[2] = 0;
    req[3] = 0;
    req[4] = 0;
    req[5] = 0;
    req[6] = (uint8_t)(s_remote_w >> 8);
    req[7] = (uint8_t)s_remote_w;
    req[8] = (uint8_t)(s_remote_h >> 8);
    req[9] = (uint8_t)s_remote_h;

    tal_mutex_lock(s_tx_lock);
    int rt = __vnc_send(req, sizeof(req));

    tal_mutex_unlock(s_tx_lock);
    return rt;
}

/******************************************************************************
 *                                  线程
 ******************************************************************************/
/* 可打断的退避睡眠：每 100 ms 检查 s_abort，用户关闭最多延迟 100 ms */
static int __vnc_backoff(uint32_t ms)
{
    while (ms > 0) {
        uint32_t step = (ms > 100) ? 100 : ms;

        if (s_abort) {
            return -1;
        }
        tal_system_sleep(step);
        ms -= step;
    }

    return s_abort ? -1 : 0;
}

/**
 * @brief 跑一次完整会话（TCP -> 握手 -> 收流）
 * @return 0 表示用户主动关闭；-1 表示异常断开（原因在 last_error）
 */
static int __vnc_session_run(void)
{
    PR_NOTICE("VNC session start -> %s:%u pass=%s shared=%d", s_cfg.host, (unsigned)s_cfg.port,
              ('\0' != s_cfg.password[0]) ? "yes" : "no", s_cfg.shared ? 1 : 0);

    if (0 != __vnc_tcp_connect()) {
        return -1;
    }
    if (0 != __vnc_version_exchange()) {
        return -1;
    }
    if (0 != __vnc_security()) {
        return -1;
    }
    if (0 != __vnc_server_init()) {
        return -1;
    }

    s_state = VNC_ST_READY;
    s_ever_ready = true;
    s_stack_wm = (uint16_t)uxTaskGetStackHighWaterMark(NULL);

    /* 自愈成功：断 -> 重新 READY 的实测耗时 */
    if (0 != s_down_ms) {
        s_recover_ms = __vnc_now() - s_down_ms;
        s_downtime_ms = s_recover_ms;
        s_down_ms = 0;
        PR_NOTICE("VNC SELFHEAL ok attempt=%u recover=%ums", (unsigned)s_retry_count,
                  (unsigned)s_recover_ms);
    }

    s_need_full = false;
    if (0 != __vnc_request_update(false)) {
        return -1;
    }

    while (!s_abort) {
        uint8_t type;
        int rt;

        if (!s_streaming) {
            /* 页面不可见：不发请求，只等恢复 */
            tal_system_sleep(50);
            if (!s_abort && s_streaming) {
                (void)__vnc_request_update(!s_need_full ? true : false);
                s_need_full = false;
            }
            continue;
        }

        rt = __vnc_read_exact(&type, 1, VNC_IDLE_TIMEOUT_MS);
        if (OPRT_TIMEOUT == rt) {
            /* 空闲期没有更新是正常的，补一次增量请求继续等 */
            if (0 != __vnc_request_update(true)) {
                return -1;
            }
            continue;
        }
        if (OPRT_OK != rt) {
            return -1;
        }

        switch (type) {
        case VNC_MSG_FB_UPDATE:
            if (0 != __vnc_handle_fb_update()) {
                return -1;
            }
            if (s_need_full) {
                s_need_full = false;
                if (0 != __vnc_request_update(false)) {
                    return -1;
                }
            } else if (0 != __vnc_request_update(true)) {
                return -1;
            }
            break;
        case VNC_MSG_BELL:
            PR_DEBUG("VNC bell from server");
            break;
        case VNC_MSG_SET_COLOUR_MAP: {
            uint8_t b[6];
            uint16_t n;

            if (0 != __vnc_read_exact(b, 6, VNC_IDLE_TIMEOUT_MS)) {
                return -1;
            }
            n = __vnc_be16(b + 4);
            for (uint16_t i = 0; i < n; i++) {
                uint8_t rgb[6];

                if (0 != __vnc_read_exact(rgb, 6, VNC_IDLE_TIMEOUT_MS)) {
                    return -1;
                }
            }
            break;
        }
        case VNC_MSG_CUT_TEXT: {
            uint8_t b[4];
            uint32_t len;

            if (0 != __vnc_read_exact(b, 3, VNC_IDLE_TIMEOUT_MS) ||
                0 != __vnc_read_exact(b, 4, VNC_IDLE_TIMEOUT_MS)) {
                return -1;
            }
            len = __vnc_be32(b);
            PR_DEBUG("VNC cut text %u bytes (ignored)", (unsigned)len);
            for (uint32_t left = len; left > 0;) {
                uint8_t skip[64];
                uint32_t chunk = (left > 64) ? 64 : left;

                if (0 != __vnc_read_exact(skip, chunk, VNC_IDLE_TIMEOUT_MS)) {
                    return -1;
                }
                left -= chunk;
            }
            break;
        }
        default:
            __vnc_set_err("unknown server msg %u", (unsigned)type);
            return -1;
        }
    }

    return 0;
}

static void __vnc_thread(void *arg)
{
    uint32_t attempt;

    (void)arg;

    for (attempt = 0; attempt <= VNC_RETRY_MAX; attempt++) {
        int rt;

        if (attempt > 0) {
            uint32_t delay = 1000u << (attempt - 1);

            s_retry_count = (uint8_t)attempt;
            s_state = VNC_ST_RETRYING;
            PR_NOTICE("VNC RETRY %u/%d in %ums (last: %s)", (unsigned)attempt, VNC_RETRY_MAX,
                      (unsigned)delay, ('\0' != s_last_error[0]) ? s_last_error : "-");

            if (0 != __vnc_backoff(delay)) {
                break;
            }

            /* 单次会话状态清零，帧缓冲与统计沿用 */
            s_fd = -1;
            s_security = 0;
            s_server_minor = 8;
            s_remote_w = 0;
            s_remote_h = 0;
            s_fast = VNC_FAST_NONE;
            s_need_full = true;
            s_last_error[0] = '\0';
        }

        rt = __vnc_session_run();
        if (0 == rt) {
            break; /* 用户主动关闭 */
        }
        if (s_abort) {
            break;
        }
        if (!s_ever_ready || s_user_closed) {
            /* 初始建连失败或用户已主动关闭：按原行为收尾，不重试 */
            break;
        }

        /* 会话曾就绪后断开：记录断线时刻，进入退避重试 */
        s_down_ms = __vnc_now();

        if (attempt >= VNC_RETRY_MAX) {
            snprintf(s_notice, sizeof(s_notice), "重试%d次仍失败：%s", VNC_RETRY_MAX,
                     ('\0' != s_last_error[0]) ? s_last_error : "连接中断");
            PR_ERR("VNC SELFHEAL give up: %s", s_notice);
            s_state = VNC_ST_IDLE; /* 回就绪态，可手动重连；不无限重连 */
            break;
        }
    }

    if (s_fd >= 0) {
        tal_net_shutdown(s_fd, 2);
        tal_net_close(s_fd);
        s_fd = -1;
    }

    if (0 != s_down_ms) {
        s_downtime_ms = __vnc_now() - s_down_ms;
    }
    if (!s_abort && VNC_ST_ERROR != s_state) {
        s_state = VNC_ST_IDLE;
    }
    if (s_abort) {
        s_state = VNC_ST_IDLE;
    }

    PR_NOTICE("VNC thread exit: state=%s frames=%u rx=%u drops=%u retry=%u recover=%ums",
              vnc_client_state_text(), (unsigned)s_frames, (unsigned)s_rx_bytes,
              (unsigned)s_dropped, (unsigned)s_retry_count, (unsigned)s_recover_ms);

    s_thread_alive = false;
    (void)tal_semaphore_post(s_exit_sem);
}

/******************************************************************************
 *                                  对外接口
 ******************************************************************************/
int vnc_client_init(void)
{
    if (s_inited) {
        return OPRT_OK;
    }

    s_fb = tal_psram_malloc((size_t)VNC_DEF_DST_W * VNC_DEF_DST_H * 2);
    s_row = tal_psram_malloc(VNC_MAX_DIM * 4);
    s_xmap = tal_psram_malloc(VNC_MAX_DIM * 4);
    s_ymap = tal_psram_malloc(VNC_MAX_DIM * 4);
    if (NULL == s_fb || NULL == s_row || NULL == s_xmap || NULL == s_ymap) {
        PR_ERR("VNC buffer alloc failed");
        return OPRT_MALLOC_FAILED;
    }
    memset(s_fb, 0, (size_t)VNC_DEF_DST_W * VNC_DEF_DST_H * 2);

    if (OPRT_OK != tal_mutex_create_init(&s_tx_lock) ||
        OPRT_OK != tal_mutex_create_init(&s_fb_lock)) {
        PR_ERR("VNC mutex create failed");
        return OPRT_COM_ERROR;
    }
    if (OPRT_OK != tal_semaphore_create_init(&s_exit_sem, 0, 1)) {
        PR_ERR("VNC semaphore create failed");
        return OPRT_COM_ERROR;
    }

    s_inited = true;
    s_state = VNC_ST_IDLE;
    PR_NOTICE("VNC client init: fb=%u bytes", (unsigned)((size_t)VNC_DEF_DST_W * VNC_DEF_DST_H * 2));
    return OPRT_OK;
}

int vnc_client_open(const VNC_CFG_T *cfg)
{
    THREAD_CFG_T tcfg;
    int rt;

    if (!s_inited) {
        rt = vnc_client_init();
        if (OPRT_OK != rt) {
            return rt;
        }
    }
    if (NULL == cfg || '\0' == cfg->host[0]) {
        return OPRT_INVALID_PARM;
    }
    if (NULL != s_thread && s_thread_alive) {
        PR_ERR("previous vnc session still alive");
        return OPRT_COM_ERROR;
    }
    if (NULL != s_thread) {
        /* 线程函数已返回但没人调用 tal_thread_delete 时，wrapper 会停在
         * "等 STOP" 的 10ms 循环里永远不退出：任务栈与 THRD_MANAGE 每会话
         * 泄漏一份，且持续唤醒耗电。这里显式回收一次（只调用一次，随即
         * 置空句柄，避免句柄被框架释放后再次 delete 造成链表写坏）。 */
        if (!s_thread_alive) {
            (void)tal_thread_delete(s_thread);
        }
        s_thread = NULL;
        (void)tal_semaphore_wait(s_exit_sem, 1);
    }

    memset(&s_cfg, 0, sizeof(s_cfg));
    memcpy(s_cfg.host, cfg->host, sizeof(s_cfg.host) - 1);
    s_cfg.port = (0 == cfg->port) ? VNC_DEFAULT_PORT : cfg->port;
    memcpy(s_cfg.password, cfg->password, sizeof(s_cfg.password) - 1);
    s_cfg.shared = cfg->shared;

    /* 显示区尺寸变化时按新尺寸重分配帧缓冲 */
    {
        uint16_t dw = (0 == cfg->dst_w) ? VNC_DEF_DST_W : cfg->dst_w;
        uint16_t dh = (0 == cfg->dst_h) ? VNC_DEF_DST_H : cfg->dst_h;

        if (dw > VNC_MAX_DIM || dh > VNC_MAX_DIM) {
            return OPRT_INVALID_PARM;
        }
        if (dw != s_dst_w || dh != s_dst_h || NULL == s_fb) {
            uint16_t *nb = tal_psram_malloc((size_t)dw * dh * 2);

            if (NULL == nb) {
                PR_ERR("VNC fb realloc %ux%u failed", dw, dh);
                return OPRT_MALLOC_FAILED;
            }
            tal_mutex_lock(s_fb_lock);
            if (NULL != s_fb) {
                tal_psram_free(s_fb);
            }
            s_fb = nb;
            s_dst_w = dw;
            s_dst_h = dh;
            memset(s_fb, 0, (size_t)dw * dh * 2);
            tal_mutex_unlock(s_fb_lock);
        }
    }

    s_abort = false;
    s_user_closed = false;
    s_ever_ready = false;
    s_retry_count = 0;
    s_recover_ms = 0;
    s_downtime_ms = 0;
    s_down_ms = 0;
    s_stack_wm = 0;
    s_notice[0] = '\0';
    s_state = VNC_ST_CONNECTING;
    s_last_error[0] = '\0';
    s_desktop_name[0] = '\0';
    s_security = 0;
    s_remote_w = 0;
    s_remote_h = 0;
    s_fast = VNC_FAST_NONE;
    s_rx_bytes = 0;
    s_frames = 0;
    s_tcp_ms = 0;
    s_hs_ms = 0;
    s_first_frame_ms = 0;
    s_dropped = 0;
    s_fb_seq = 0;
    s_fb_copied = 0;
    s_need_full = true;
    s_streaming = true;
    s_open_start = __vnc_now();

    tcfg.stackDepth = 8 * 1024;
    tcfg.priority = THREAD_PRIO_2;
    tcfg.thrdname = "vnc_cli";
    tcfg.psram_mode = 1;

    s_thread_alive = true;
    rt = tal_thread_create_and_start(&s_thread, NULL, NULL, __vnc_thread, NULL, &tcfg);
    if (OPRT_OK != rt) {
        s_thread_alive = false;
        s_state = VNC_ST_ERROR;
        __vnc_set_err("create vnc thread failed: %d", rt);
        return rt;
    }
    return OPRT_OK;
}

void vnc_client_close(void)
{
    s_user_closed = true;
    s_abort = true;
    s_streaming = false;
    s_notice[0] = '\0';
    if (s_fd >= 0) {
        /* 打断阻塞的 recv，由线程自己收尾 */
        (void)tal_net_shutdown(s_fd, 2);
    }
    if (NULL != s_thread) {
        if (OPRT_OK == tal_semaphore_wait(s_exit_sem, 3000)) {
            /* 线程函数已返回：必须显式 delete 一次，框架才会把状态从 STOP
             * 推进到 DELETE 并回收任务栈与 THRD_MANAGE；不调用则 wrapper 永远
             * 停在等待循环（僵尸任务 + 每会话泄漏 + 持续 10ms 唤醒）。
             * delete 后句柄内存随时可能被框架释放，立即置空，绝不再用。 */
            (void)tal_thread_delete(s_thread);
            s_thread = NULL;
        } else {
            PR_WARN("vnc thread exit timeout");
        }
    }
    s_state = VNC_ST_IDLE;
}

VNC_STATE_E vnc_client_state(void)
{
    return s_state;
}

const char *vnc_client_state_text(void)
{
    switch (s_state) {
    case VNC_ST_CONNECTING:
        return "CONNECT";
    case VNC_ST_HANDSHAKE:
        return "HELLO";
    case VNC_ST_READY:
        return "READY";
    case VNC_ST_RETRYING:
        return "RETRY";
    case VNC_ST_ERROR:
        return "ERROR";
    default:
        return "IDLE";
    }
}

const char *vnc_client_last_error(void)
{
    return s_last_error;
}

uint16_t vnc_client_remote_w(void)
{
    return s_remote_w;
}

uint16_t vnc_client_remote_h(void)
{
    return s_remote_h;
}

uint16_t vnc_client_dst_w(void)
{
    return s_dst_w;
}

uint16_t vnc_client_dst_h(void)
{
    return s_dst_h;
}

const char *vnc_client_desktop_name(void)
{
    return s_desktop_name;
}

int vnc_client_security(void)
{
    return s_security;
}

uint32_t vnc_client_tcp_ms(void)
{
    return s_tcp_ms;
}

uint32_t vnc_client_handshake_ms(void)
{
    return s_hs_ms;
}

uint32_t vnc_client_first_frame_ms(void)
{
    return s_first_frame_ms;
}

uint32_t vnc_client_rx_bytes(void)
{
    return s_rx_bytes;
}

uint32_t vnc_client_frames(void)
{
    return s_frames;
}

uint8_t vnc_client_retry_count(void)
{
    return s_retry_count;
}

uint32_t vnc_client_recover_ms(void)
{
    return s_recover_ms;
}

uint32_t vnc_client_downtime_ms(void)
{
    /* 断线尚未恢复时，随时钟增长 */
    if (0 != s_down_ms) {
        return __vnc_now() - s_down_ms;
    }
    return s_downtime_ms;
}

uint16_t vnc_client_stack_watermark(void)
{
    return s_stack_wm;
}

const char *vnc_client_notice(void)
{
    return s_notice;
}

int vnc_client_map_pointer(int dx, int dy, uint16_t *rx, uint16_t *ry)
{
    if (s_remote_w == 0 || s_remote_h == 0 || s_sc_w == 0 || s_sc_h == 0) {
        return -1;
    }
    if (dx < s_off_x || dy < s_off_y || dx >= s_off_x + s_sc_w || dy >= s_off_y + s_sc_h) {
        return -1;
    }
    if (rx != NULL) {
        *rx = (uint16_t)((uint64_t)(dx - s_off_x) * s_remote_w / s_sc_w);
    }
    if (ry != NULL) {
        *ry = (uint16_t)((uint64_t)(dy - s_off_y) * s_remote_h / s_sc_h);
    }
    return 0;
}

int vnc_client_pointer(uint8_t mask, int dx, int dy)
{
    uint16_t rx = 0;
    uint16_t ry = 0;
    uint8_t ev[6];

    if (VNC_ST_READY != s_state) {
        return OPRT_COM_ERROR;
    }
    if (0 != vnc_client_map_pointer(dx, dy, &rx, &ry)) {
        return OPRT_INVALID_PARM;
    }

    ev[0] = 5; /* PointerEvent */
    ev[1] = mask;
    ev[2] = (uint8_t)(rx >> 8);
    ev[3] = (uint8_t)rx;
    ev[4] = (uint8_t)(ry >> 8);
    ev[5] = (uint8_t)ry;

    tal_mutex_lock(s_tx_lock);
    int rt = __vnc_send(ev, sizeof(ev));

    tal_mutex_unlock(s_tx_lock);
    return rt;
}

int vnc_client_key(uint32_t keysym, bool down)
{
    uint8_t ev[8];

    if (VNC_ST_READY != s_state) {
        return OPRT_COM_ERROR;
    }

    ev[0] = 4; /* KeyEvent */
    ev[1] = down ? 1 : 0;
    ev[2] = 0;
    ev[3] = 0;
    ev[4] = (uint8_t)(keysym >> 24);
    ev[5] = (uint8_t)(keysym >> 16);
    ev[6] = (uint8_t)(keysym >> 8);
    ev[7] = (uint8_t)keysym;

    tal_mutex_lock(s_tx_lock);
    int rt = __vnc_send(ev, sizeof(ev));

    tal_mutex_unlock(s_tx_lock);
    return rt;
}

int vnc_client_take_frame(uint16_t *dst)
{
    int took = 0;

    if (!s_inited || NULL == dst || NULL == s_fb) {
        return 0;
    }
    if (s_fb_seq == s_fb_copied) {
        return 0;
    }

    tal_mutex_lock(s_fb_lock);
    if (s_fb_seq != s_fb_copied && NULL != s_fb) {
        memcpy(dst, s_fb, (size_t)s_dst_w * s_dst_h * 2);
        s_fb_copied = s_fb_seq;
        took = 1;
    }
    tal_mutex_unlock(s_fb_lock);

    return took;
}

void vnc_client_set_stream(bool on)
{
    if (on && !s_streaming) {
        s_need_full = true;
    }
    s_streaming = on;
}
