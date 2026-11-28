/**
 * @file net_app.c
 * @brief P4 联网层实现：KV 凭据 + Wi-Fi station 连接
 */
#include "net_app.h"

#include "tal_api.h"
#include "tal_kv.h"
#include "tal_network.h"
#include "tal_wifi.h"

#include <stdio.h>
#include <string.h>

#define NET_APP_KV_SEED "vmlkasdh93dlvlcy"
#define NET_APP_KV_KEY  "dflfuap134ddlduq"
#define NET_APP_CFG_KEY "wifi_cfg"

/* 状态与对外可见数据，回调线程会写，业务线程会读，统一加 volatile */
static volatile NET_APP_STATE_E s_state = NET_APP_IDLE;
static char s_ip[20];
static char s_ssid[33];
static char s_pass[65];
static bool s_have_cfg = false;
static bool s_kv_inited = false;
static bool s_inited = false;

/* ---------- Wi-Fi 扫描 ---------- */
static NET_APP_AP_T s_ap[NET_APP_SCAN_MAX];
static volatile int s_ap_n = 0;
static volatile int s_scan_state = 0; /* 0 idle 1 running 2 done 3 error */
static MUTEX_HANDLE s_scan_lock = NULL;
static SEM_HANDLE s_scan_sem = NULL;
static THREAD_HANDLE s_scan_thrd = NULL;
static volatile bool s_scan_req = false;

static void __net_scan_thread(void *arg);

/* ---------- 断线自愈 ---------- */
#define NET_RETRY_MIN_MS   2000
#define NET_RETRY_MAX_MS   60000
#define NET_CONNECT_TIMEOUT_MS 30000

static uint32_t s_backoff_ms = NET_RETRY_MIN_MS;
static uint32_t s_next_ms = 0;      /* 0 = 未排程 */
static uint32_t s_attempt_ms = 0;   /* 本轮 CONNECTING 起始时刻 */
static uint32_t s_down_ms = 0;      /* 首次断线时刻，0=未断 */
static uint32_t s_recover_ms = 0;   /* 断 -> ONLINE 实测 */
static uint32_t s_reconn = 0;       /* 自动重连尝试次数 */
static uint32_t s_disc = 0;         /* 断线/连接失败次数 */

static uint32_t __net_now(void)
{
    return (uint32_t)tal_system_get_millisecond();
}

static void __net_schedule(uint32_t delay_ms)
{
    s_next_ms = __net_now() + delay_ms;
    if (0 == s_next_ms) {
        s_next_ms = 1; /* 避开 0 的"未排程"含义 */
    }
}

static int __net_app_kv_init(void)
{
    int rt;

    if (s_kv_inited) {
        return OPRT_OK;
    }

    /* 重复初始化要容忍，SDK 内部可能已经初始化过 KV */
    rt = tal_kv_init(&(tal_kv_cfg_t){.seed = NET_APP_KV_SEED, .key = NET_APP_KV_KEY});
    if (OPRT_OK != rt) {
        PR_ERR("kv init failed, maybe already inited: %d", rt);
    }

    s_kv_inited = true;
    return OPRT_OK;
}

static void __net_app_event_cb(WF_EVENT_E event, void *arg)
{
    (void)arg;

    switch (event) {
    case WFE_CONNECTED: {
        NW_IP_S ip;
        uint32_t now = __net_now();

        memset(&ip, 0, sizeof(ip));
        if (OPRT_OK == tal_wifi_get_ip(WF_STATION, &ip)) {
            snprintf(s_ip, sizeof(s_ip), "%s", ip.ip);
        } else {
            s_ip[0] = '\0';
        }
        s_state = NET_APP_ONLINE;
        s_backoff_ms = NET_RETRY_MIN_MS;
        s_next_ms = 0;
        s_attempt_ms = 0;
        if (0 != s_down_ms) {
            s_recover_ms = now - s_down_ms;
            PR_NOTICE("wifi recovered after %ums attempts=%u", (unsigned)s_recover_ms,
                      (unsigned)s_reconn);
            s_down_ms = 0;
        }
        /* 终端场景要的是响应速度，关掉 Wi-Fi 省电，避免下行包被拖到 DTIM 周期 */
        (void)tal_wifi_lp_disable();
        PR_NOTICE("wifi online: ssid=%s ip=%s", s_ssid, s_ip);
        break;
    }
    case WFE_CONNECT_FAILED:
        s_state = NET_APP_FAIL;
        s_ip[0] = '\0';
        s_disc++;
        if (0 == s_down_ms) {
            s_down_ms = __net_now();
        }
        __net_schedule(s_backoff_ms);
        if (s_backoff_ms < NET_RETRY_MAX_MS) {
            s_backoff_ms = (s_backoff_ms * 2 > NET_RETRY_MAX_MS) ? NET_RETRY_MAX_MS
                                                                 : s_backoff_ms * 2;
        }
        PR_ERR("wifi connect failed: ssid=%s next=%ums", s_ssid, (unsigned)s_backoff_ms);
        break;
    case WFE_DISCONNECTED:
        s_state = NET_APP_FAIL;
        s_ip[0] = '\0';
        s_disc++;
        if (0 == s_down_ms) {
            s_down_ms = __net_now();
        }
        s_backoff_ms = NET_RETRY_MIN_MS;
        __net_schedule(s_backoff_ms);
        s_attempt_ms = 0;
        PR_ERR("wifi disconnected: ssid=%s", s_ssid);
        break;
    default:
        break;
    }
}

int net_app_init(void)
{
    int rt;

    if (s_inited) {
        return OPRT_OK;
    }

    __net_app_kv_init();

    rt = tal_wifi_init(__net_app_event_cb);
    if (OPRT_OK != rt) {
        PR_ERR("wifi init failed: %d", rt);
        return rt;
    }

    rt = tal_wifi_set_work_mode(WWM_STATION);
    if (OPRT_OK != rt) {
        PR_ERR("wifi set station mode failed: %d", rt);
    }

    s_inited = true;
    PR_NOTICE("net ready (station mode)");

    /* 扫描 worker：tuya 的 all_ap_scan 是同步的，放独立线程避免卡 LVGL；
     * 栈放 PSRAM，内部 SRAM 只留句柄 */
    {
        THREAD_CFG_T thrd_cfg;

        memset(&thrd_cfg, 0, sizeof(thrd_cfg));
        thrd_cfg.stackDepth = 1024 * 4;
        thrd_cfg.priority = THREAD_PRIO_2;
        thrd_cfg.thrdname = "wifi_scan";
        thrd_cfg.psram_mode = 1;

        if (OPRT_OK != tal_mutex_create_init(&s_scan_lock) ||
            OPRT_OK != tal_semaphore_create_init(&s_scan_sem, 0, 1) ||
            OPRT_OK != tal_thread_create_and_start(&s_scan_thrd, NULL, NULL, __net_scan_thread, NULL,
                                                   &thrd_cfg)) {
            PR_ERR("wifi scan worker init failed, scan disabled");
        }
    }

    return OPRT_OK;
}

/* ---------- Wi-Fi 扫描实现 ---------- */

static void __net_scan_thread(void *arg)
{
    (void)arg;

    while (1) {
        AP_IF_S *list = NULL;
        uint32_t num = 0;
        int rt = OPRT_OK;

        tal_semaphore_wait_forever(s_scan_sem);

        if (!s_scan_req) {
            continue;
        }
        s_scan_req = false;
        s_scan_state = 1;

        rt = tal_wifi_all_ap_scan(&list, &num);
        if (OPRT_OK == rt && NULL != list) {
            int n = (num > NET_APP_SCAN_MAX) ? NET_APP_SCAN_MAX : (int)num;

            tal_mutex_lock(s_scan_lock);
            for (int i = 0; i < n; i++) {
                int sl = list[i].s_len;

                if (sl > 32) {
                    sl = 32;
                }
                memcpy(s_ap[i].ssid, list[i].ssid, (size_t)sl);
                s_ap[i].ssid[sl] = '\0';
                s_ap[i].rssi = list[i].rssi;
                s_ap[i].channel = list[i].channel;
                s_ap[i].security = list[i].security;
            }
            s_ap_n = n;
            tal_mutex_unlock(s_scan_lock);

            /* SDK 的数组是它自己 malloc 的，必须还回去，否则每次扫描漏一块 */
            (void)tal_wifi_release_ap(list);
            s_scan_state = 2;
            PR_NOTICE("wifi scan done: %d ap", n);
        } else {
            if (NULL != list) {
                (void)tal_wifi_release_ap(list);
            }
            PR_ERR("wifi scan failed: %d", rt);
            s_scan_state = 3;
        }
    }
}

int net_app_scan_start(void)
{
    if (!s_inited || NULL == s_scan_sem) {
        return OPRT_COM_ERROR;
    }
    if (1 == s_scan_state) {
        return OPRT_COM_ERROR;
    }

    net_app_scan_clear();
    s_scan_state = 1;
    s_scan_req = true;
    tal_semaphore_post(s_scan_sem);

    return OPRT_OK;
}

int net_app_scan_state(void)
{
    return s_scan_state;
}

int net_app_scan_count(void)
{
    return s_ap_n;
}

bool net_app_scan_get(int idx, NET_APP_AP_T *out)
{
    bool ok = false;

    if (NULL == out || NULL == s_scan_lock || idx < 0) {
        return false;
    }

    tal_mutex_lock(s_scan_lock);
    if (idx < s_ap_n) {
        memcpy(out, &s_ap[idx], sizeof(*out));
        ok = true;
    }
    tal_mutex_unlock(s_scan_lock);

    return ok;
}

void net_app_scan_clear(void)
{
    if (NULL == s_scan_lock) {
        return;
    }

    tal_mutex_lock(s_scan_lock);
    s_ap_n = 0;
    tal_mutex_unlock(s_scan_lock);
}

/* 去掉字符串首尾空白（触摸键盘常带入尾随空格，Wi-Fi 会直接判定密码错误） */
static void __trim(char *s)
{
    char *p = s;
    size_t n = 0;

    if (NULL == s) {
        return;
    }
    while (' ' == *p || '\t' == *p || '\r' == *p || '\n' == *p) {
        p++;
    }
    if (p != s) {
        memmove(s, p, strlen(p) + 1);
    }
    n = strlen(s);
    while (n > 0) {
        char c = s[n - 1];

        if (' ' != c && '\t' != c && '\r' != c && '\n' != c) {
            break;
        }
        s[--n] = '\0';
    }
}

int net_app_wifi_connect(const char *ssid, const char *pass)
{
    int rt;
    char clean_ssid[33];
    char clean_pass[65];
    size_t ssid_len = 0;
    size_t pass_len = 0;
    size_t pass_raw_len = 0;

    if (NULL == ssid || '\0' == ssid[0] || NULL == pass) {
        return OPRT_INVALID_PARM;
    }

    if (!s_inited) {
        rt = net_app_init();
        if (OPRT_OK != rt) {
            return rt;
        }
    }

    /* 触摸键盘很容易带出首尾空格：AP 会直接判成密码错误（reason 258），
     * 这里去掉首尾空白，并把长度打出来便于比对 */
    snprintf(clean_ssid, sizeof(clean_ssid), "%s", ssid);
    snprintf(clean_pass, sizeof(clean_pass), "%s", pass);
    __trim(clean_ssid);
    __trim(clean_pass);
    ssid_len = strlen(clean_ssid);
    pass_len = strlen(clean_pass);
    pass_raw_len = strlen(pass);

    if (0 == ssid_len) {
        return OPRT_INVALID_PARM;
    }

    /* 已有连接/正在连接时先断开，避免两次 connect 叠加把握手打断 */
    if (NET_APP_CONNECTING == s_state || NET_APP_ONLINE == s_state) {
        (void)tal_wifi_station_disconnect();
    }

    snprintf(s_ssid, sizeof(s_ssid), "%s", clean_ssid);
    snprintf(s_pass, sizeof(s_pass), "%s", clean_pass);
    s_have_cfg = true;
    s_next_ms = 0;
    s_attempt_ms = __net_now();
    s_ip[0] = '\0';
    s_state = NET_APP_CONNECTING;

    PR_NOTICE("wifi connecting: ssid=%s passlen=%u (raw=%u)", s_ssid, (unsigned)pass_len,
              (unsigned)pass_raw_len);

    /* tal_wifi_station_connect 的参数是 int8_t*，强转并保留返回值 */
    rt = tal_wifi_station_connect((int8_t *)clean_ssid, (int8_t *)clean_pass);
    if (OPRT_OK != rt) {
        s_state = NET_APP_FAIL;
        __net_schedule(NET_RETRY_MIN_MS);
        PR_ERR("wifi station connect call failed: %d", rt);
    }

    return rt;
}

void net_app_tick(void)
{
    uint32_t now;

    if (!s_inited || !s_have_cfg) {
        return;
    }

    now = __net_now();

    /* 连接动作挂在 SDK 里迟迟没有结果：按失败处理，避免"卡在连接中" */
    if (NET_APP_CONNECTING == s_state) {
        if (0 != s_attempt_ms && (now - s_attempt_ms) >= NET_CONNECT_TIMEOUT_MS) {
            PR_ERR("wifi connect timeout after %ums, retry later", (unsigned)NET_CONNECT_TIMEOUT_MS);
            s_state = NET_APP_FAIL;
            s_next_ms = 0;
            s_attempt_ms = 0;
            if (0 == s_down_ms) {
                s_down_ms = now;
            }
            __net_schedule(s_backoff_ms);
        } else {
            return;
        }
    }

    if (NET_APP_FAIL != s_state) {
        return;
    }

    if (0 == s_next_ms) {
        __net_schedule(s_backoff_ms);
        return;
    }
    if ((int32_t)(now - s_next_ms) < 0) {
        return;
    }

    s_reconn++;
    PR_NOTICE("wifi retry %u after %ums (ssid=%s)", (unsigned)s_reconn,
              (unsigned)(s_backoff_ms), s_ssid);
    s_next_ms = 0;
    s_attempt_ms = now;
    s_state = NET_APP_CONNECTING;

    if (OPRT_OK != tal_wifi_station_connect((int8_t *)s_ssid, (int8_t *)s_pass)) {
        s_state = NET_APP_FAIL;
        s_attempt_ms = 0;
        __net_schedule(s_backoff_ms);
        if (s_backoff_ms < NET_RETRY_MAX_MS) {
            s_backoff_ms = (s_backoff_ms * 2 > NET_RETRY_MAX_MS) ? NET_RETRY_MAX_MS
                                                                 : s_backoff_ms * 2;
        }
    }
}

int net_app_connect_saved(void)
{
    char ssid[33];
    char pass[65];
    int ret;

    ret = net_app_load_cfg(ssid, sizeof(ssid), pass, sizeof(pass));
    if (ret < 0) {
        return ret;
    }
    if (0 == ret) {
        PR_NOTICE("no saved wifi credential");
        return OPRT_NOT_FOUND;
    }

    return net_app_wifi_connect(ssid, pass);
}

NET_APP_STATE_E net_app_state(void)
{
    return s_state;
}

const char *net_app_state_text(void)
{
    switch (s_state) {
    case NET_APP_CONNECTING:
        return "CONNECTING";
    case NET_APP_ONLINE:
        return "ONLINE";
    case NET_APP_FAIL:
        return "FAIL";
    case NET_APP_IDLE:
    default:
        return "IDLE";
    }
}

const char *net_app_ip(void)
{
    return s_ip;
}

const char *net_app_ssid(void)
{
    return s_ssid;
}

int net_app_save_cfg(const char *ssid, const char *pass)
{
    char buf[104];
    char clean_ssid[33];
    char clean_pass[65];
    int len;
    int rt;

    if (NULL == ssid || NULL == pass || '\0' == ssid[0]) {
        return OPRT_INVALID_PARM;
    }

    __net_app_kv_init();

    /* 与 net_app_wifi_connect() 同样的首尾空白裁剪，保证落盘的就是真正用的 */
    snprintf(clean_ssid, sizeof(clean_ssid), "%s", ssid);
    snprintf(clean_pass, sizeof(clean_pass), "%s", pass);
    __trim(clean_ssid);
    __trim(clean_pass);
    if ('\0' == clean_ssid[0]) {
        return OPRT_INVALID_PARM;
    }

    len = snprintf(buf, sizeof(buf), "%s\n%s", clean_ssid, clean_pass);
    if (len < 0 || len >= (int)sizeof(buf)) {
        return OPRT_INVALID_PARM;
    }

    rt = tal_kv_set(NET_APP_CFG_KEY, (const uint8_t *)buf, (size_t)len);
    if (OPRT_OK != rt) {
        PR_ERR("save wifi cfg failed: %d", rt);
        return rt;
    }

    snprintf(s_ssid, sizeof(s_ssid), "%s", clean_ssid);
    PR_NOTICE("wifi cfg saved: ssid=%s", clean_ssid);
    return OPRT_OK;
}

int net_app_load_cfg(char *ssid, size_t sl, char *pass, size_t pl)
{
    uint8_t *val = NULL;
    size_t len = 0;
    uint8_t *nl;
    size_t n;
    size_t off;
    int rt;

    if (NULL == ssid || 0 == sl || NULL == pass || 0 == pl) {
        return OPRT_INVALID_PARM;
    }

    __net_app_kv_init();

    rt = tal_kv_get(NET_APP_CFG_KEY, &val, &len);
    if (OPRT_OK != rt || NULL == val || 0 == len) {
        if (NULL != val) {
            tal_kv_free(val);
        }
        return 0;
    }

    nl = memchr(val, '\n', len);
    if (NULL == nl) {
        /* 只存了 SSID，密码按空处理 */
        n = len;
        if (n >= sl) {
            n = sl - 1;
        }
        memcpy(ssid, val, n);
        ssid[n] = '\0';
        pass[0] = '\0';
    } else {
        size_t ssid_len = (size_t)(nl - val);

        n = ssid_len;
        if (n >= sl) {
            n = sl - 1;
        }
        memcpy(ssid, val, n);
        ssid[n] = '\0';

        off = ssid_len + 1;
        n = len - off;
        if (n >= pl) {
            n = pl - 1;
        }
        memcpy(pass, (uint8_t *)val + off, n);
        pass[n] = '\0';
    }

    tal_kv_free(val);

    if ('\0' == ssid[0]) {
        return 0;
    }
    return 1;
}

int net_app_forget(void)
{
    char ssid[33];
    char pass[65];
    int have;
    int rt = OPRT_OK;

    __net_app_kv_init();

    have = net_app_load_cfg(ssid, sizeof(ssid), pass, sizeof(pass));
    if (have > 0) {
        rt = tal_kv_del(NET_APP_CFG_KEY);
        if (OPRT_OK != rt) {
            PR_ERR("forget wifi: kv del failed: %d", rt);
            return rt;
        }
    }

    /* RAM 里的凭据一并清掉，否则 tick 还会拿它重连 */
    memset(s_ssid, 0, sizeof(s_ssid));
    memset(s_pass, 0, sizeof(s_pass));
    s_have_cfg = false;
    s_next_ms = 0;
    s_attempt_ms = 0;
    s_backoff_ms = NET_RETRY_MIN_MS;
    s_down_ms = 0;
    s_ip[0] = '\0';

    (void)tal_wifi_station_disconnect();
    s_state = NET_APP_IDLE;
    PR_NOTICE("wifi forgotten: had_cfg=%d", have);

    return OPRT_OK;
}

int net_app_probe_tcp(const char *host, int port, int timeout_ms)
{
    TUYA_IP_ADDR_T addr;
    TUYA_FD_SET_T wfds;
    int fd;
    int rt;
    int waited = 0;

    if (NULL == host || port <= 0) {
        return -3;
    }

    addr = tal_net_str2addr(host);
    if (0 == addr && (OPRT_OK != tal_net_gethostbyname(host, &addr) || 0 == addr)) {
        return -3;
    }

    fd = tal_net_socket_create(PROTOCOL_TCP);
    if (fd < 0) {
        return -2;
    }

    /* 非阻塞 connect + select 轮询，避免默认 SYN 重传把自测拖到 9 秒以上 */
    (void)tal_net_set_block(fd, FALSE);
    rt = tal_net_connect(fd, addr, port);
    if (OPRT_OK == rt) {
        tal_net_close(fd);
        return 0;
    }

    while (waited < timeout_ms) {
        memset(&wfds, 0, sizeof(wfds));
        tal_net_fd_set(fd, &wfds);
        rt = tal_net_select(fd + 1, NULL, &wfds, NULL, 200);
        if (rt > 0) {
            tal_net_close(fd);
            return waited;
        }
        waited += 200;
    }

    tal_net_close(fd);
    return -1;
}

uint32_t net_app_reconnect_count(void)
{
    return s_reconn;
}

uint32_t net_app_disconnect_count(void)
{
    return s_disc;
}

uint32_t net_app_last_recover_ms(void)
{
    return s_recover_ms;
}
