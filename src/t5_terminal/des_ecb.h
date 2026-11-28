/**
 * @file des_ecb.h
 * @brief 最小 DES-ECB 实现（VNC Auth 挑战响应用）
 *
 * 说明：TuyaOpen 的 mbedTLS 默认未启用 MBEDTLS_DES_C（Kconfig 里该符号被
 * ENABLE_CUSTOM_CONFIG 隐藏，开启会连带关掉 TLS 的 MFL/VARIABLE_BUFFER 支持），
 * 因此这里自带一份约 100 行的标准 DES，避免改动 SDK 配置影响 TLS 行为。
 */

#ifndef __DES_ECB_H__
#define __DES_ECB_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 单块 DES 加密（ECB，无填充）
 * @param key   8 字节密钥（含奇偶位，奇偶位被 PC-1 自动忽略）
 * @param in    8 字节明文
 * @param out   8 字节密文（可与 in 相同）
 */
void des_ecb_encrypt(const uint8_t key[8], const uint8_t in[8], uint8_t out[8]);

#ifdef __cplusplus
}
#endif

#endif /* __DES_ECB_H__ */
