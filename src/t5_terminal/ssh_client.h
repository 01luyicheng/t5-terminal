/**
 * @file ssh_client.h
 * @brief P4 SSH-2.0 客户端：curve25519 密钥交换 / aes128-ctr / hmac-sha2-256
 *
 * 只支持单个 session 通道；open 是异步的，握手在线程内部完成。
 */
#ifndef __SSH_CLIENT_H__
#define __SSH_CLIENT_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SSH_ST_IDLE = 0,
    SSH_ST_CONNECTING,
    SSH_ST_HANDSHAKE,
    SSH_ST_AUTH,
    SSH_ST_SHELL,
    SSH_ST_ERROR
} SSH_CLIENT_STATE_E;

typedef struct {
    char host[64];
    uint16_t port;
    char user[48];
    char password[80];
    bool use_key;
} SSH_CFG_T;

/* 收到 channel data 时回调，运行在 SSH 线程内，禁止直接操作 LVGL */
typedef void (*SSH_DATA_CB)(const uint8_t *data, uint32_t len);

/**
 * @brief 初始化（分配缓冲、锁、随机数），可重复调用
 */
int ssh_client_init(void);

/**
 * @brief 注册 shell 数据回调
 */
void ssh_client_set_data_cb(SSH_DATA_CB cb);

/**
 * @brief 发起连接（异步，内部创建 8 KB PSRAM 栈线程）
 */
int ssh_client_open(const SSH_CFG_T *cfg);

/**
 * @brief 主动断开并等待线程退出（最多 3 秒）
 */
void ssh_client_close(void);

SSH_CLIENT_STATE_E ssh_client_state(void);
const char *ssh_client_state_text(void);

/**
 * @brief 发送 channel data，可在 LVGL 线程调用
 */
int ssh_client_send(const uint8_t *data, uint32_t len);

/**
 * @brief 发送 window-change
 */
int ssh_client_resize(uint16_t cols, uint16_t rows);

const char *ssh_client_last_error(void);
const char *ssh_client_hostkey_fp(void);   /* "SHA256:xxxx" */
const char *ssh_client_hostkey_type(void); /* "ecdsa-sha2-nistp256" / "ssh-rsa" */
const char *ssh_client_kex_info(void);     /* "curve25519-sha256 / aes128-ctr / hmac-sha2-256" */

uint32_t ssh_client_tcp_ms(void);
uint32_t ssh_client_handshake_ms(void);
uint32_t ssh_client_first_byte_ms(void);
uint32_t ssh_client_rx_bytes(void);

/**
 * @brief 最近一次成功认证方式：0 无，1 password，2 publickey
 */
int ssh_client_last_auth(void);

#ifdef __cplusplus
}
#endif

#endif /* __SSH_CLIENT_H__ */
