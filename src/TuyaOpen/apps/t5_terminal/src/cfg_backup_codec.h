/**
 * @file cfg_backup_codec.h
 * @brief 配置备份文件格式的纯算法层（不依赖 TuyaOpen SDK，可在开发机编译）
 *
 * 为什么单独拆一层：备份文件是"拔卡即走"的凭据副本，格式必须能被独立的
 * 主机程序验证（tools 里的往返测试就链接本文件）。本层只碰 JSON/mbedTLS，
 * 不碰 tal_kv / TF 卡 / 线程；设备侧 I/O 在 cfg_backup.c。
 *
 * 文件格式（v1，UTF-8 JSON，字段顺序不敏感）：
 *   {
 *     "format": "t5-config", "version": 1, "created": "<ISO8601 UTC>",
 *     "items": <明文条目数>,                     // 仅用于状态行，不泄露键值
 *     "kdf":    { "algo": "pbkdf2-hmac-sha256", "iterations": 20000,
 *                 "salt": "<base64 16B>" },
 *     "cipher": { "algo": "aes-256-cbc", "iv": "<base64 16B>" },
 *     "hmac": "sha256", "tag": "<base64 32B，对 ciphertext 的 HMAC-SHA256>",
 *     "ciphertext": "<base64，明文是 {\"items\":[{\"key\",\"data\"}]}>"
 *   }
 *
 * 密钥派生（格式内只写算法，不写派生细节——两端按同一约定实现）：
 *   PBKDF2-HMAC-SHA256(pass, salt, 20000, 64) → 前 32B AES-256 key，
 *   后 32B HMAC key。两份密钥分开，避免同一把钥匙既加密又认证。
 *   加密用 PKCS#7 填充；HMAC 覆盖密文本身（不含任何头字段）。
 *
 * 错误码与 cfg_backup.h 的对外错误码一一对应（数值相同，见该文件）。
 */

#ifndef __CFG_BACKUP_CODEC_H__
#define __CFG_BACKUP_CODEC_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CFB_FORMAT            "t5-config"
#define CFB_VERSION           1
#define CFB_KDF_ALGO          "pbkdf2-hmac-sha256"
#define CFB_KDF_ITER          20000
#define CFB_CIPHER_ALGO       "aes-256-cbc"
#define CFB_HMAC_ALGO         "sha256"
#define CFB_SALT_LEN          16
#define CFB_IV_LEN            16
#define CFB_TAG_LEN           32
#define CFB_KEY_LEN           32
#define CFB_FILE_MAX          (64u * 1024u) /* 磁盘文件上限（规格硬约束） */
#define CFB_PLAIN_MAX         (32u * 1024u) /* 明文 JSON 上限：base64 后仍在 64KB 内 */
#define CFB_PASS_MIN          4             /* 口令最少字符数 */

/* 与 cfg_backup.h 对齐；0 成功，负值失败 */
#define CFB_OK                 0
#define CFB_ERR_PARAM         (-1)
#define CFB_ERR_BAD_FORMAT    (-2)
#define CFB_ERR_VERSION       (-3)
#define CFB_ERR_AUTH          (-4) /* 口令错（HMAC 不符）或文件被改 */
#define CFB_ERR_CRYPTO        (-5)
#define CFB_ERR_NOSPACE       (-6)

/* 文件头元信息：状态行只解析这些字段，不解密 */
typedef struct {
    char format[16];
    int  version;
    char created[32]; /* 原样 ISO8601 文本 */
    int  items;       /* 文件头声明的条目数；缺省 -1 */
} cfb_meta_t;

/**
 * @brief 把明文 items JSON 打包成完整备份文件文本
 *
 * @param plain_json 明文 JSON（必须含 items 数组；条目数由本层统计后写进文件头）
 * @param pass       口令（≥ CFB_PASS_MIN 字符，按字节计）
 * @param created    ISO8601 UTC 文本（调用方给，便于测试注入固定时间）
 * @param out        输出缓冲（文件全文，NUL 结尾）
 * @param cap        输出容量
 * @param out_len    实际长度（不含 NUL）；可 NULL
 * @return CFB_OK / CFB_ERR_PARAM / CFB_ERR_NOSPACE / CFB_ERR_CRYPTO
 */
int cfb_encode(const char *plain_json, const char *pass, const char *created, char *out,
               size_t cap, size_t *out_len);

/**
 * @brief 校验并解密备份文件文本
 *
 * @param file_json 文件全文（NUL 结尾）
 * @param pass      口令
 * @param plain_out 明文输出缓冲
 * @param cap       输出容量
 * @param plain_len 实际明文长度（不含 NUL）；可 NULL
 * @return CFB_OK / CFB_ERR_PARAM / CFB_ERR_BAD_FORMAT / CFB_ERR_VERSION /
 *         CFB_ERR_AUTH / CFB_ERR_CRYPTO / CFB_ERR_NOSPACE
 */
int cfb_decode(const char *file_json, const char *pass, char *plain_out, size_t cap,
               size_t *plain_len);

/**
 * @brief 只解析文件头（格式/版本/时间/条目数），不验 HMAC、不解密
 * @return CFB_OK / CFB_ERR_PARAM / CFB_ERR_BAD_FORMAT / CFB_ERR_VERSION
 */
int cfb_meta(const char *file_json, cfb_meta_t *out);

/* ---------- 平台钩子（设备侧在 cfg_backup.c 实现，主机测试自带） ----------
 * 把随机数/内存分配留在本层之外：codec 因此可以脱离 tal_api 在开发机编译。 */
void  cfb_platform_random(uint8_t *buf, size_t len);
void *cfb_platform_alloc(size_t len);
void  cfb_platform_free(void *p);

#ifdef __cplusplus
}
#endif

#endif /* __CFG_BACKUP_CODEC_H__ */
