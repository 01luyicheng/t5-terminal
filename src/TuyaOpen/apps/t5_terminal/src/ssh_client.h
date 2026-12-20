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

/**
 * @brief 上一次失败的类别（界面据此选文案与决定是否自动重连，不匹配英文字符串）
 *
 * 类别在 __ssh_set_err 设置错误串的同一处写入（set_err 带类别参数），界面只读
 * 枚举。归类口径见 ssh_client.c 各调用点：网络类错误也按发生阶段区分——握手/
 * 认证阶段收不到包是"对端不正常"，只有连接建立过（进过 shell）之后的断开才
 * 归 SSH_ERR_NETWORK。
 */
typedef enum {
    SSH_ERR_NONE = 0, /* 还没有失败（open 时清零） */
    SSH_ERR_NETWORK,  /* 解析/建连/收发超时、连接丢失：可以重试 */
    SSH_ERR_HOSTKEY,  /* 主机指纹与已存记录不符：重试无用，须用户确认 */
    SSH_ERR_AUTH,     /* 认证被拒或没有可用的认证方式：重试无用 */
    SSH_ERR_REFUSED,  /* 服务器主动拒绝/限流（DISCONNECT 包或 channel open 失败） */
    SSH_ERR_PROTO,    /* 协议/算法/内存类错误：重试基本无用 */
    SSH_ERR_UNKNOWN,
} SSH_ERR_KIND_E;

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

/**
 * @brief 上一次失败的类别（SSH_ERR_NONE = 本次连接还没失败）
 *
 * 与 ssh_client_last_error() 同源同时刻写入，可在 LVGL 线程随时读。
 */
SSH_ERR_KIND_E ssh_client_err_kind(void);

/**
 * @brief 本次连接协商出的主机密钥类型是否第一次见（指纹刚记下，含旧键迁移）
 *
 * 只在本次连接确实比对/记录了指纹时为 true；界面据此在连上后提示"已记住
 * 这台主机的密钥"。open 时清零。
 */
bool ssh_client_hostkey_new(void);

/**
 * @brief 忘掉某台主机已存的主机指纹（按"主机 + 密钥类型"逐条删除）
 *
 * 用于"信任新指纹"与编辑面板的"忘记已保存的密钥"。host 口径与连接时一致
 * （不含端口，见 ssh_client.c 的 __ssh_kv_hostkey_key）。只删本客户端认识的
 * 两种密钥类型；更老的类型未知旧键（hostkey_<host>）KV 无法列举，不删。
 * @return 删除成功的条目数（0 = 本来就没有记录）
 */
int ssh_client_forget_hostkey(const char *host);

/**
 * @brief 某台主机是否存有指纹（判定口径同 __ssh_check_hostkey：新键任一类型
 *        或旧键存在即为 true）。可在 LVGL 线程调用。
 */
bool ssh_client_has_hostkey(const char *host);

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
