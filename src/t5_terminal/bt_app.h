/**
 * @file bt_app.h
 * @brief BLE 配置层：开关、扫描、配对（连接）
 *
 * 平台事实（已静态确认）：T5AI 的 armino 侧提供 libbk_bluetooth.a 里的
 * tkl_hci_* / tkl_ble_*，TuyaOpen 的 NimBLE 主机栈可以链接；但
 * TY_HS_BLE_ROLE_CENTRAL 默认 0，配对/连接路径会被编译掉，因此
 * tal_bluetooth 目标里显式打开中央角色。
 *
 * 连接成功不等于配对完成：配对（bond）取决于对端与外设的 SM 配置，
 * 本轮只做到链路连接 + 服务发现，实测项见 tasks.md。
 */
#ifndef __BT_APP_H__
#define __BT_APP_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BT_APP_MAX_DEV  12 /* 扫描结果上限，固定数组不动态分配 */
#define BT_APP_NAME_LEN 20

typedef enum {
    BT_APP_OFF = 0,   /* 协议栈未初始化 */
    BT_APP_IDLE,      /* 已开启，未扫描未连接 */
    BT_APP_SCANNING,
    BT_APP_LINKING,   /* 连接/服务发现中 */
    BT_APP_CONNECTED,
} BT_APP_STATE_E;

typedef struct {
    uint8_t addr[6];
    uint8_t type; /* TAL_BLE_ADDR_TYPE_E */
    int8_t rssi;
    char name[BT_APP_NAME_LEN + 1];
} BT_APP_DEV_T;

int bt_app_init(void);

bool bt_app_enabled(void);

BT_APP_STATE_E bt_app_state(void);

/* 开/关协议栈；开启走惰性初始化，关闭会先停扫描并断开 */
int bt_app_enable(bool on);

/* 扫描开关；未开启返回错误 */
int bt_app_scan(bool start);

int bt_app_dev_count(void);

/* 拷贝第 idx 个扫描结果；越界返回 false */
bool bt_app_dev_get(int idx, BT_APP_DEV_T *out);

/* 连接（配对）第 idx 个结果；会先停扫描 */
int bt_app_connect(int idx);

int bt_app_disconnect(void);

/* 已连接设备名（未连接返回空串） */
const char *bt_app_peer_name(void);

/* 最近一次操作结果/错误，供状态行显示 */
const char *bt_app_msg(void);

#ifdef __cplusplus
}
#endif

#endif /* __BT_APP_H__ */
