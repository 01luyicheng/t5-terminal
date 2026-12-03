/**
 * @file bt_app.c
 * @brief BLE 开关 / 扫描 / 配对（连接）
 *
 * 内存口径：扫描结果固定 12 项静态数组（约 400 B），不动态分配；
 * 协议栈本身的内存由 NimBLE 编译期池决定，开/关只控制主机栈运行与否。
 */

#include "bt_app.h"

#include "tal_api.h"
#include "tal_bluetooth.h"

#include <stdio.h>
#include <string.h>

#define BT_APP_MSG_MAX 72

typedef struct {
    bool used;
    uint8_t type;
    uint8_t addr[6];
    int8_t rssi;
    char name[BT_APP_NAME_LEN + 1];
} BT_APP_ENTRY_T;

static MUTEX_HANDLE s_lock = NULL;
static bool s_inited = false;
static bool s_enabled = false;
static volatile BT_APP_STATE_E s_state = BT_APP_OFF;

static BT_APP_ENTRY_T s_dev[BT_APP_MAX_DEV];
static int s_dev_n = 0;

static uint16_t s_conn_handle = 0;
static bool s_connected = false;
static char s_peer[BT_APP_NAME_LEN + 1];
static char s_msg[BT_APP_MSG_MAX + 1];

/* 连接参数：保守值，1.25 ms 单位 */
static const TAL_BLE_CONN_PARAMS_T s_conn_param = {
    .min_conn_interval = 12,  /* 15 ms */
    .max_conn_interval = 24,  /* 30 ms */
    .latency = 0,
    .conn_sup_timeout = 100,  /* 1 s */
    .connection_timeout = 5000,
};

static void __msg_set(const char *text)
{
    if (NULL == s_lock) {
        snprintf(s_msg, sizeof(s_msg), "%s", text);
        return;
    }
    (void)tal_mutex_lock(s_lock);
    snprintf(s_msg, sizeof(s_msg), "%s", text);
    (void)tal_mutex_unlock(s_lock);
}

/**
 * @brief 从广播/扫描响应里取设备名（0x09 完整名 / 0x08 简称）
 */
static void __parse_name(const uint8_t *data, uint8_t len, char *out, size_t out_len)
{
    uint8_t i = 0;

    out[0] = '\0';
    if (NULL == data) {
        return;
    }

    while (i + 1 < len) {
        uint8_t ad_len = data[i];
        uint8_t ad_type = 0;

        if (0 == ad_len || (uint8_t)(i + ad_len + 1) > len) {
            break;
        }
        ad_type = data[i + 1];
        if (0x09 == ad_type || 0x08 == ad_type) {
            uint8_t n = (uint8_t)(ad_len - 1);
            size_t copy = (n < out_len - 1) ? n : out_len - 1;

            memcpy(out, &data[i + 2], copy);
            out[copy] = '\0';
            return;
        }
        i = (uint8_t)(i + ad_len + 1);
    }
}

/**
 * @brief 插入/更新一条扫描结果；表满且是新设备时直接丢弃
 */
static void __add_report(const TAL_BLE_ADV_REPORT_T *rep)
{
    int i = 0;
    int slot = -1;

    for (i = 0; i < s_dev_n; i++) {
        if (s_dev[i].type == (uint8_t)rep->peer_addr.type &&
            0 == memcmp(s_dev[i].addr, rep->peer_addr.addr, 6)) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        if (s_dev_n >= BT_APP_MAX_DEV) {
            return;
        }
        slot = s_dev_n++;
        memset(&s_dev[slot], 0, sizeof(s_dev[slot]));
        memcpy(s_dev[slot].addr, rep->peer_addr.addr, 6);
        s_dev[slot].type = (uint8_t)rep->peer_addr.type;
        s_dev[slot].used = true;
    }

    s_dev[slot].rssi = (int8_t)rep->rssi;

    /* 已有名字就保留，避免扫描响应里空名把名字冲掉 */
    if ('\0' == s_dev[slot].name[0]) {
        __parse_name(rep->p_data, rep->data_len, s_dev[slot].name, sizeof(s_dev[slot].name));
    }
}

/**
 * @brief BLE 事件回调（NimBLE 主机线程上下文，不能碰 LVGL）
 */
static void __bt_evt_cb(TAL_BLE_EVT_PARAMS_T *evt)
{
    if (NULL == evt) {
        return;
    }

    switch (evt->type) {
    case TAL_BLE_STACK_INIT:
        PR_NOTICE("bt: stack init");
        break;

    case TAL_BLE_EVT_ADV_REPORT:
        if (NULL != s_lock) {
            (void)tal_mutex_lock(s_lock);
        }
        __add_report(&evt->ble_event.adv_report);
        if (NULL != s_lock) {
            (void)tal_mutex_unlock(s_lock);
        }
        break;

    case TAL_BLE_EVT_CENTRAL_CONNECT_DISCOVERY:
        if (NULL != s_lock) {
            (void)tal_mutex_lock(s_lock);
        }
        if (evt->ble_event.connect.result < 0) {
            s_connected = false;
            s_state = BT_APP_IDLE;
            snprintf(s_msg, sizeof(s_msg), "连接失败（结果 %d，可能已配对但无 GATT 服务）",
                     evt->ble_event.connect.result);
        } else {
            s_connected = true;
            s_conn_handle = evt->ble_event.connect.peer.conn_handle;
            s_state = BT_APP_CONNECTED;
            snprintf(s_msg, sizeof(s_msg), "已连接%s%s", ('\0' != s_peer[0]) ? "：" : "",
                     s_peer);
        }
        if (NULL != s_lock) {
            (void)tal_mutex_unlock(s_lock);
        }
        PR_NOTICE("bt: connect result=%d handle=%u", evt->ble_event.connect.result,
                  (unsigned)evt->ble_event.connect.peer.conn_handle);
        break;

    case TAL_BLE_EVT_DISCONNECT:
        if (NULL != s_lock) {
            (void)tal_mutex_lock(s_lock);
        }
        s_connected = false;
        s_conn_handle = 0;
        s_state = (s_enabled ? BT_APP_IDLE : BT_APP_OFF);
        snprintf(s_msg, sizeof(s_msg), "已断开（原因 0x%02x）", evt->ble_event.disconnect.reason);
        if (NULL != s_lock) {
            (void)tal_mutex_unlock(s_lock);
        }
        PR_NOTICE("bt: disconnect reason=0x%02x", evt->ble_event.disconnect.reason);
        break;

    default:
        break;
    }
}

int bt_app_init(void)
{
    if (s_inited) {
        return OPRT_OK;
    }

    if (OPRT_OK != tal_mutex_create_init(&s_lock)) {
        return OPRT_COM_ERROR;
    }

    memset(s_dev, 0, sizeof(s_dev));
    s_dev_n = 0;
    s_state = BT_APP_OFF;
    snprintf(s_msg, sizeof(s_msg), "蓝牙未开启");
    s_inited = true;

    return OPRT_OK;
}

bool bt_app_enabled(void)
{
    return s_enabled;
}

BT_APP_STATE_E bt_app_state(void)
{
    return s_state;
}

int bt_app_enable(bool on)
{
    int rt = OPRT_OK;

    if (!s_inited) {
        return OPRT_COM_ERROR;
    }

    if (on == s_enabled) {
        return OPRT_OK;
    }

    if (on) {
        (void)tal_mutex_lock(s_lock);
        memset(s_dev, 0, sizeof(s_dev));
        s_dev_n = 0;
        (void)tal_mutex_unlock(s_lock);

        rt = tal_ble_bt_init(TAL_BLE_ROLE_CENTRAL, __bt_evt_cb);
        if (OPRT_OK != rt) {
            PR_ERR("bt init failed: %d", rt);
            __msg_set("蓝牙初始化失败，协议栈未就绪");
            return rt;
        }
        s_enabled = true;
        s_state = BT_APP_IDLE;
        __msg_set("蓝牙已开启");
        PR_NOTICE("bt: enabled");
    } else {
        (void)tal_ble_scan_stop();
        if (s_connected) {
            (void)tal_ble_disconnect((TAL_BLE_PEER_INFO_T){.conn_handle = s_conn_handle});
            s_connected = false;
            s_conn_handle = 0;
        }
        rt = tal_ble_bt_deinit(TAL_BLE_ROLE_CENTRAL);
        s_enabled = false;
        s_state = BT_APP_OFF;
        __msg_set("蓝牙已关闭");
        PR_NOTICE("bt: disabled rt=%d", rt);
        /* deinit 失败也要落到关闭态：此时主机栈已不再可用 */
    }

    return OPRT_OK;
}

int bt_app_scan(bool start)
{
    int rt = OPRT_OK;

    if (!s_enabled) {
        __msg_set("请先开启蓝牙");
        return OPRT_COM_ERROR;
    }

    if (start) {
        (void)tal_mutex_lock(s_lock);
        memset(s_dev, 0, sizeof(s_dev));
        s_dev_n = 0;
        (void)tal_mutex_unlock(s_lock);

        rt = tal_ble_scan_start(TUYAOS_BLE_DEFAULT_SCAN_PARAM);
        if (OPRT_OK != rt) {
            PR_ERR("bt scan start failed: %d", rt);
            __msg_set("扫描启动失败");
            return rt;
        }
        s_state = BT_APP_SCANNING;
        __msg_set("扫描中…");
        PR_NOTICE("bt: scan start");
    } else {
        rt = tal_ble_scan_stop();
        if (BT_APP_SCANNING == s_state) {
            s_state = BT_APP_IDLE;
        }
        __msg_set("扫描已停止");
    }

    return OPRT_OK;
}

int bt_app_dev_count(void)
{
    int n = 0;

    if (NULL != s_lock) {
        (void)tal_mutex_lock(s_lock);
    }
    n = s_dev_n;
    if (NULL != s_lock) {
        (void)tal_mutex_unlock(s_lock);
    }

    return n;
}

bool bt_app_dev_get(int idx, BT_APP_DEV_T *out)
{
    bool ok = false;

    if (NULL == out || idx < 0) {
        return false;
    }

    if (NULL != s_lock) {
        (void)tal_mutex_lock(s_lock);
    }
    if (idx < s_dev_n) {
        out->type = s_dev[idx].type;
        memcpy(out->addr, s_dev[idx].addr, 6);
        out->rssi = s_dev[idx].rssi;
        snprintf(out->name, sizeof(out->name), "%s", s_dev[idx].name);
        ok = true;
    }
    if (NULL != s_lock) {
        (void)tal_mutex_unlock(s_lock);
    }

    return ok;
}

int bt_app_connect(int idx)
{
    TAL_BLE_PEER_INFO_T peer;
    BT_APP_ENTRY_T ent;
    int rt = OPRT_OK;

    if (!s_enabled) {
        __msg_set("请先开启蓝牙");
        return OPRT_COM_ERROR;
    }
    if (s_connected) {
        __msg_set("已有连接，请先断开");
        return OPRT_COM_ERROR;
    }

    memset(&ent, 0, sizeof(ent));
    if (NULL != s_lock) {
        (void)tal_mutex_lock(s_lock);
    }
    if (idx < 0 || idx >= s_dev_n) {
        if (NULL != s_lock) {
            (void)tal_mutex_unlock(s_lock);
        }
        __msg_set("目标设备不存在");
        return OPRT_INVALID_PARM;
    }
    memcpy(&ent, &s_dev[idx], sizeof(ent));
    snprintf(s_peer, sizeof(s_peer), "%s", ent.name);
    if (NULL != s_lock) {
        (void)tal_mutex_unlock(s_lock);
    }

    (void)tal_ble_scan_stop();

    memset(&peer, 0, sizeof(peer));
    peer.peer_addr.type = (TAL_BLE_ADDR_TYPE_E)ent.type;
    memcpy(peer.peer_addr.addr, ent.addr, 6);

    s_state = BT_APP_LINKING;
    __msg_set("连接中…（配对由对端交互决定）");

    rt = tal_ble_connect_and_discovery(peer, &s_conn_param);
    if (OPRT_OK != rt) {
        PR_ERR("bt connect failed: %d", rt);
        s_state = BT_APP_IDLE;
        if (OPRT_NOT_SUPPORTED == rt) {
            __msg_set("本固件未启用 BLE 中央角色，无法发起配对");
        } else {
            __msg_set("连接请求被拒绝");
        }
        return rt;
    }

    PR_NOTICE("bt: connect requested %s", ent.name);
    return OPRT_OK;
}

int bt_app_disconnect(void)
{
    int rt = OPRT_OK;

    if (!s_connected) {
        __msg_set("当前没有连接");
        return OPRT_COM_ERROR;
    }

    rt = tal_ble_disconnect((TAL_BLE_PEER_INFO_T){.conn_handle = s_conn_handle});
    if (OPRT_OK != rt) {
        PR_ERR("bt disconnect failed: %d", rt);
        __msg_set("断开失败");
        return rt;
    }

    /* 真正状态由 TAL_BLE_EVT_DISCONNECT 回写，这里只给即时反馈 */
    __msg_set("断开中…");
    return OPRT_OK;
}

const char *bt_app_peer_name(void)
{
    if (!s_connected) {
        return "";
    }
    return s_peer;
}

const char *bt_app_msg(void)
{
    return s_msg;
}
