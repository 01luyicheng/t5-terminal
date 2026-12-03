/**
 * @file net_app.h
 * @brief P4 联网层：Wi-Fi station 连接、状态与凭据存取
 *
 * 只依赖 tal_wifi / tal_kv，不涉及 UI 与 SSH。
 */
#ifndef __NET_APP_H__
#define __NET_APP_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 联网状态机 */
typedef enum {
    NET_APP_IDLE = 0,   /* 未发起连接 */
    NET_APP_CONNECTING, /* 正在连接 AP */
    NET_APP_ONLINE,     /* 已连上并拿到 IP */
    NET_APP_FAIL        /* 连接失败或已断开 */
} NET_APP_STATE_E;

/**
 * @brief 初始化 KV 与 Wi-Fi 适配层，并切换为 station 模式
 * @return OPRT_OK 成功，其它为错误码
 */
int net_app_init(void);

/**
 * @brief 使用 KV 中保存的凭据发起连接
 * @return OPRT_OK / OPRT_NOT_FOUND（无凭据）/ 其它错误
 */
int net_app_connect_saved(void);

/**
 * @brief 用指定凭据发起连接（异步，结果通过事件回调反映到 net_app_state）
 */
int net_app_wifi_connect(const char *ssid, const char *pass);

/**
 * @brief 当前联网状态
 */
NET_APP_STATE_E net_app_state(void);

/**
 * @brief 状态文本："IDLE" / "CONNECTING" / "ONLINE" / "FAIL"
 */
const char *net_app_state_text(void);

/**
 * @brief 当前 IP 字符串，未联网时为空串
 */
const char *net_app_ip(void);

/**
 * @brief 当前/最近一次连接的 SSID
 */
const char *net_app_ssid(void);

/**
 * @brief 保存 Wi-Fi 凭据到 KV（key = "wifi_cfg"，值 = "ssid\npass"）
 */
int net_app_save_cfg(const char *ssid, const char *pass);

/**
 * @brief 读取 KV 中保存的 Wi-Fi 凭据
 * @return 1 有凭据，0 无凭据，<0 参数或 KV 错误
 */
int net_app_load_cfg(char *ssid, size_t sl, char *pass, size_t pl);

/**
 * @brief 忘记已保存的 Wi-Fi：删 KV、断开当前连接、停止自动重连
 * @return OPRT_OK 成功
 */
int net_app_forget(void);

/**
 * @brief 非阻塞 TCP 探活（自测用）
 * @param host    目标主机（域名或点分 IP）
 * @param port    目标端口
 * @param timeout_ms 等待 SYN-ACK 的最长时间
 * @return >=0 成功并返回耗时 ms；-1 超时无响应；-2 socket 创建失败；-3 解析失败
 */
int net_app_probe_tcp(const char *host, int port, int timeout_ms);

/**
 * @brief 断线自愈心跳：由 UI 的 1 s 定时器调用
 *
 * 仅在 FAIL 态且 RAM 中有凭据时按 2/4/8/16/32/60 s 退避重连；
 * CONNECTING 超过 30 s 无结果也按失败处理，保证不会"卡在连接中"。
 */
void net_app_tick(void);

/* 累计自动重连尝试次数 / 累计断线次数 / 最近一次断->ONLINE 的实测毫秒数 */
uint32_t net_app_reconnect_count(void);
uint32_t net_app_disconnect_count(void);
uint32_t net_app_last_recover_ms(void);

/* ---------- Wi-Fi 扫描 ---------- */

#define NET_APP_SCAN_MAX 12 /* 扫描结果上限；数组固定，扫描后立刻释放 SDK 缓冲 */

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t channel;
    uint8_t security; /* WF_AP_AUTH_MODE_E */
} NET_APP_AP_T;

/**
 * @brief 触发一次扫描（异步，worker 线程里同步执行，不阻塞 LVGL）
 * @return OPRT_OK 已排队；OPRT_COM_ERROR 未初始化或上一次仍在进行
 */
int net_app_scan_start(void);

/**
 * @brief 扫描状态：0=空闲 1=扫描中 2=完成 3=失败
 */
int net_app_scan_state(void);

int net_app_scan_count(void);

bool net_app_scan_get(int idx, NET_APP_AP_T *out);

/**
 * @brief 清空结果（再次扫描前调用可让界面先显示"扫描中 0 台"）
 */
void net_app_scan_clear(void);

/**
 * @brief 非阻塞 TCP 探活（自测用）
 * @param host    目标主机（域名或点分 IP）
 * @param port    目标端口
 * @param timeout_ms 等待 SYN-ACK 的最长时间
 * @return >=0 成功并返回耗时 ms；-1 超时无响应；-2 socket 创建失败；-3 解析失败
 */
int net_app_probe_tcp(const char *host, int port, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* __NET_APP_H__ */
