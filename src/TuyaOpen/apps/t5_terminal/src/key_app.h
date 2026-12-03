/**
 * @file key_app.h
 * @brief P4 设备密钥：secp256r1 ECDSA 密钥的持久化、SSH 公钥与签名
 *
 * 私钥以 PKCS#8 DER 形式保存在 KV "ssh_key_ec" 中，首次启动自动生成。
 */
#ifndef __KEY_APP_H__
#define __KEY_APP_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 载入或生成设备密钥，成功后打印 "SSH PUBKEY: ..." 日志
 * @return OPRT_OK 成功，其它为错误码
 */
int key_app_init(void);

/**
 * @brief 密钥是否已可用
 */
bool key_app_ready(void);

/**
 * @brief authorized_keys 行： "ecdsa-sha2-nistp256 <base64> t5@board"
 */
const char *key_app_pubkey_line(void);

/**
 * @brief SSH 公钥 blob（str type + str "nistp256" + str Q）
 * @param[out] len blob 长度
 */
const uint8_t *key_app_pubkey_blob(size_t *len);

/**
 * @brief 对任意数据做 SHA256 后签名，输出 ECDSA DER 签名
 * @param[in]  data    待签名数据
 * @param[in]  len     数据长度
 * @param[out] sig_der 输出缓冲区，建议 >= 80 字节
 * @param[in,out] sig_len 传入缓冲区容量，返回实际签名长度
 * @return OPRT_OK 成功，其它为错误码
 */
int key_app_sign_sha256(const uint8_t *data, size_t len, uint8_t *sig_der, size_t *sig_len);

#ifdef __cplusplus
}
#endif

#endif /* __KEY_APP_H__ */
