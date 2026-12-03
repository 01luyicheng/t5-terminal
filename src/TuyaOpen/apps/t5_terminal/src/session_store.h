/**
 * @file session_store.h
 * @brief v0.9 S1.1 多会话存储：KV 保存最多 8 台 SSH/VNC 主机，按最近使用排序
 *
 * 存"去哪"（协议/主机/端口/用户名）与**该会话自己的口令**（v2 起）。
 * 口令优先级：会话自带 → 回落到全局 vnc_pass / ssh_cfg，见 session_store_cred_for()。
 * 全部落在 tal_kv（加密存储），不依赖 TF 卡。
 */

#ifndef __SESSION_STORE_H__
#define __SESSION_STORE_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SESSION_MAX      8
#define SESSION_NAME_LEN 24
#define SESSION_HOST_LEN 64
#define SESSION_USER_LEN 48
#define SESSION_PASS_LEN 64

typedef enum {
    SESSION_PROTO_SSH = 0,
    SESSION_PROTO_VNC = 1,
    /* RDP 入口：经 xrdp 的 VNC 后端接入（与 VNC 共用客户端与 5900 端口，
     * 非原生 RDP 协议栈），仅用于在列表上区分用途 */
    SESSION_PROTO_RDP = 2
} SESSION_PROTO_E;

typedef struct {
    uint8_t proto; /* SESSION_PROTO_E */
    char name[SESSION_NAME_LEN];
    char host[SESSION_HOST_LEN];
    uint16_t port; /* 0 表示用协议默认端口（22 / 5900） */
    char user[SESSION_USER_LEN];
    char pass[SESSION_PASS_LEN]; /* 该会话自己的口令，空表示回落到全局 */
} SESSION_T;

/**
 * @brief 懒加载 KV；首次调用才读 flash，不占开机时间
 */
int session_store_init(void);

int session_store_count(void);

/**
 * @brief 取第 idx 项（0 为最近使用），越界返回 -1
 */
int session_store_get(int idx, SESSION_T *out);

/**
 * @brief 新增或提升已有项（同 协议+主机+端口+用户 视为同一台）
 *
 * 满 8 条时淘汰最久未用的一条。返回 0 成功，-1 参数错误。
 */
int session_store_add(const SESSION_T *s);

int session_store_remove(int idx);

/**
 * @brief 把第 idx 项移到最前（连接成功后调用），并落盘
 */
int session_store_touch(int idx);

const char *session_store_proto_text(uint8_t proto);

/**
 * @brief 取对应协议的已保存口令
 *
 * SSH 从 ssh_cfg 的 "host\nport\nuser\npass\nuse_key" 里取 pass/use_key；
 * VNC 从 vnc_pass 取。只读，不打印明文。
 */
int session_store_cred(uint8_t proto, char *pass, uint32_t len, bool *use_key);

/**
 * @brief 取某条会话实际要用的口令：会话自带优先，空则回落全局
 *
 * use_key 仍取全局 ssh_cfg（认证方式属于当前配置，不随会话走）。
 */
int session_store_cred_for(const SESSION_T *s, char *pass, uint32_t len, bool *use_key);

#ifdef __cplusplus
}
#endif

#endif /* __SESSION_STORE_H__ */
