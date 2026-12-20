/**
 * @file cfg_backup_codec.c
 * @brief 配置备份文件格式的纯算法实现（PBKDF2 + AES-256-CBC + HMAC-SHA256）
 *
 * 只依赖 cJSON 与 mbedTLS，不引用 tal_api/tal_kv；平台相关的随机数与内存
 * 分配走 cfg_backup_codec.h 末尾的三个钩子，设备侧/主机测试各自实现。
 */

#include "cfg_backup_codec.h"

#include "cJSON.h"

#include "mbedtls/aes.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#include "mbedtls/pkcs5.h"
#include "mbedtls/platform_util.h"

#include <stdio.h>
#include <string.h>

/* ---------- 小工具 ---------- */

/* JSON 取字符串字段；不存在/类型不对返回 NULL */
static const char *__json_str(const cJSON *obj, const char *name)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, name);

    return cJSON_IsString(it) ? it->valuestring : NULL;
}

/* JSON 取整数字段；不存在/类型不对返回 fallback */
static int __json_int(const cJSON *obj, const char *name, int fallback)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, name);

    return cJSON_IsNumber(it) ? (int)it->valuedouble : fallback;
}

/* base64 编码并分配输出（含 NUL）。失败返回 NULL。 */
static char *__b64_enc_alloc(const uint8_t *in, size_t len)
{
    size_t olen = 0;
    char *s = NULL;

    if (MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL !=
        mbedtls_base64_encode(NULL, 0, &olen, in, len)) {
        return NULL;
    }
    s = (char *)cfb_platform_alloc(olen);
    if (NULL == s) {
        return NULL;
    }
    if (0 != mbedtls_base64_encode((unsigned char *)s, olen, &olen, in, len)) {
        cfb_platform_free(s);
        return NULL;
    }
    return s;
}

/* base64 解码并分配输出。失败返回 NULL（*out_len 置 0）。 */
static uint8_t *__b64_dec_alloc(const char *src, size_t *out_len)
{
    size_t olen = 0;
    uint8_t *p = NULL;

    *out_len = 0;
    if (NULL == src) {
        return NULL;
    }
    if (MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL !=
        mbedtls_base64_decode(NULL, 0, &olen, (const unsigned char *)src, strlen(src))) {
        return NULL; /* 空串/非法字符：RFC 4648 空输入按格式错误处理 */
    }
    if (0 == olen) {
        return NULL;
    }
    p = (uint8_t *)cfb_platform_alloc(olen);
    if (NULL == p) {
        return NULL;
    }
    if (0 != mbedtls_base64_decode(p, olen, &olen, (const unsigned char *)src, strlen(src))) {
        cfb_platform_free(p);
        return NULL;
    }
    *out_len = olen;
    return p;
}

/* PBKDF2 派生 64 字节：前 32 AES key，后 32 HMAC key */
static int __derive_keys(const char *pass, const uint8_t salt[CFB_SALT_LEN],
                         uint8_t keymat[2 * CFB_KEY_LEN])
{
    mbedtls_md_context_t md;
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    int rt = CFB_ERR_CRYPTO;

    if (NULL == info) {
        return CFB_ERR_CRYPTO;
    }
    mbedtls_md_init(&md);
    if (0 != mbedtls_md_setup(&md, info, 1 /* HMAC */)) {
        goto __out;
    }
    if (0 != mbedtls_pkcs5_pbkdf2_hmac(&md, (const unsigned char *)pass, strlen(pass), salt,
                                       CFB_SALT_LEN, CFB_KDF_ITER, sizeof(uint8_t) * 2 *
                                           CFB_KEY_LEN, keymat)) {
        goto __out;
    }
    rt = CFB_OK;

__out:
    mbedtls_md_free(&md);
    return rt;
}

/* PKCS#7 填充 + AES-256-CBC 加密；成功回传 malloc 的密文与长度 */
static int __encrypt(const uint8_t key[CFB_KEY_LEN], const uint8_t iv[CFB_IV_LEN],
                     const uint8_t *plain, size_t plen, uint8_t **cipher, size_t *clen)
{
    mbedtls_aes_context aes;
    uint8_t *pad = NULL;
    uint8_t *out = NULL;
    uint8_t iv_copy[CFB_IV_LEN];
    size_t padn = 16 - (plen % 16); /* 1..16，整块时补满一整块 */
    int rt = CFB_ERR_CRYPTO;

    *cipher = NULL;
    *clen = 0;
    if (plen + padn > CFB_PLAIN_MAX + 16) {
        return CFB_ERR_NOSPACE;
    }
    pad = (uint8_t *)cfb_platform_alloc(plen + padn);
    out = (uint8_t *)cfb_platform_alloc(plen + padn);
    if (NULL == pad || NULL == out) {
        rt = CFB_ERR_NOSPACE;
        goto __out;
    }
    memcpy(pad, plain, plen);
    memset(pad + plen, (int)padn, padn);
    memcpy(iv_copy, iv, sizeof(iv_copy));

    mbedtls_aes_init(&aes);
    if (0 != mbedtls_aes_setkey_enc(&aes, key, CFB_KEY_LEN * 8)) {
        mbedtls_aes_free(&aes);
        goto __out;
    }
    if (0 != mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_ENCRYPT, plen + padn, iv_copy, pad, out)) {
        mbedtls_aes_free(&aes);
        goto __out;
    }
    mbedtls_aes_free(&aes);

    *cipher = out;
    *clen = plen + padn;
    out = NULL;
    rt = CFB_OK;

__out:
    if (NULL != pad) {
        cfb_platform_free(pad);
    }
    if (NULL != out) {
        cfb_platform_free(out);
    }
    return rt;
}

/* AES-256-CBC 解密 + 校验/剥离 PKCS#7；输出写到调用方缓冲 */
static int __decrypt(const uint8_t key[CFB_KEY_LEN], const uint8_t iv[CFB_IV_LEN],
                     const uint8_t *cipher, size_t clen, char *out, size_t cap, size_t *out_len)
{
    mbedtls_aes_context aes;
    uint8_t iv_copy[CFB_IV_LEN];
    uint8_t *plain = NULL;
    uint8_t padn = 0;
    int rt = CFB_ERR_CRYPTO;

    *out_len = 0;
    if (0 == clen || 0 != (clen % 16)) {
        return CFB_ERR_BAD_FORMAT;
    }
    plain = (uint8_t *)cfb_platform_alloc(clen);
    if (NULL == plain) {
        return CFB_ERR_NOSPACE;
    }
    memcpy(iv_copy, iv, sizeof(iv_copy));
    mbedtls_aes_init(&aes);
    if (0 != mbedtls_aes_setkey_dec(&aes, key, CFB_KEY_LEN * 8)) {
        mbedtls_aes_free(&aes);
        goto __out;
    }
    if (0 != mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, clen, iv_copy, cipher, plain)) {
        mbedtls_aes_free(&aes);
        goto __out;
    }
    mbedtls_aes_free(&aes);

    padn = plain[clen - 1];
    if (padn < 1 || padn > 16 || padn > clen) {
        goto __out;
    }
    for (size_t i = 0; i < padn; i++) {
        if (plain[clen - 1 - i] != padn) {
            goto __out;
        }
    }
    if (clen - padn + 1 > cap) {
        rt = CFB_ERR_NOSPACE;
        goto __out;
    }
    memcpy(out, plain, clen - padn);
    out[clen - padn] = '\0';
    *out_len = clen - padn;
    rt = CFB_OK;

__out:
    if (NULL != plain) {
        mbedtls_platform_zeroize(plain, clen);
        cfb_platform_free(plain);
    }
    return rt;
}

/* ---------- 文件头 ---------- */

int cfb_meta(const char *file_json, cfb_meta_t *out)
{
    cJSON *root = NULL;
    const char *fmt = NULL;
    const char *created = NULL;
    int version = 0;
    int rt = CFB_ERR_BAD_FORMAT;

    if (NULL == file_json || NULL == out) {
        return CFB_ERR_PARAM;
    }
    memset(out, 0, sizeof(*out));
    out->items = -1;

    root = cJSON_Parse(file_json);
    if (NULL == root) {
        return CFB_ERR_BAD_FORMAT;
    }
    fmt = __json_str(root, "format");
    if (NULL == fmt || 0 != strcmp(fmt, CFB_FORMAT)) {
        goto __out;
    }
    version = __json_int(root, "version", 0);
    if (version != CFB_VERSION) {
        rt = CFB_ERR_VERSION;
        goto __out;
    }
    snprintf(out->format, sizeof(out->format), "%s", fmt);
    out->version = version;
    created = __json_str(root, "created");
    if (NULL != created) {
        snprintf(out->created, sizeof(out->created), "%s", created);
    }
    out->items = __json_int(root, "items", -1);
    rt = CFB_OK;

__out:
    cJSON_Delete(root);
    return rt;
}

/* ---------- 编码 ---------- */

int cfb_encode(const char *plain_json, const char *pass, const char *created, char *out,
               size_t cap, size_t *out_len)
{
    cJSON *root = NULL;
    cJSON *plain_root = NULL;
    cJSON *items_arr = NULL;
    cJSON *kdf = NULL;
    cJSON *cipher = NULL;
    char *salt_b64 = NULL;
    char *iv_b64 = NULL;
    char *ct_b64 = NULL;
    char *tag_b64 = NULL;
    char *json = NULL;
    uint8_t salt[CFB_SALT_LEN];
    uint8_t iv[CFB_IV_LEN];
    uint8_t keymat[2 * CFB_KEY_LEN];
    uint8_t tag[CFB_TAG_LEN];
    uint8_t *ciphertext = NULL;
    size_t plen = 0;
    size_t clen = 0;
    int item_n = 0;
    int rt = CFB_ERR_CRYPTO;

    if (NULL == out || 0 == cap) {
        return CFB_ERR_PARAM;
    }
    out[0] = '\0';
    if (NULL != out_len) {
        *out_len = 0;
    }
    if (NULL == plain_json || NULL == pass || NULL == created) {
        return CFB_ERR_PARAM;
    }
    plen = strlen(plain_json);
    if (0 == plen || strlen(pass) < CFB_PASS_MIN) {
        return CFB_ERR_PARAM;
    }
    if (plen > CFB_PLAIN_MAX) {
        return CFB_ERR_NOSPACE;
    }

    /* 条目数从明文里数，调用方无需另传；顺带校验明文形状（必须是 items 数组） */
    plain_root = cJSON_Parse(plain_json);
    items_arr = (NULL != plain_root) ? cJSON_GetObjectItemCaseSensitive(plain_root, "items") : NULL;
    if (!cJSON_IsArray(items_arr)) {
        rt = CFB_ERR_PARAM;
        goto __out;
    }
    item_n = cJSON_GetArraySize(items_arr);

    memset(keymat, 0, sizeof(keymat));
    memset(tag, 0, sizeof(tag));
    cfb_platform_random(salt, sizeof(salt));
    cfb_platform_random(iv, sizeof(iv));

    rt = __derive_keys(pass, salt, keymat);
    if (CFB_OK != rt) {
        goto __out;
    }
    rt = __encrypt(keymat, iv, (const uint8_t *)plain_json, plen, &ciphertext, &clen);
    if (CFB_OK != rt) {
        goto __out;
    }
    if (0 != mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                             keymat + CFB_KEY_LEN, CFB_KEY_LEN, ciphertext, clen, tag)) {
        rt = CFB_ERR_CRYPTO;
        goto __out;
    }

    salt_b64 = __b64_enc_alloc(salt, sizeof(salt));
    iv_b64 = __b64_enc_alloc(iv, sizeof(iv));
    ct_b64 = __b64_enc_alloc(ciphertext, clen);
    tag_b64 = __b64_enc_alloc(tag, sizeof(tag));
    if (NULL == salt_b64 || NULL == iv_b64 || NULL == ct_b64 || NULL == tag_b64) {
        rt = CFB_ERR_NOSPACE;
        goto __out;
    }

    root = cJSON_CreateObject();
    kdf = cJSON_CreateObject();
    cipher = cJSON_CreateObject();
    if (NULL == root || NULL == kdf || NULL == cipher) {
        rt = CFB_ERR_NOSPACE;
        goto __out;
    }
    cJSON_AddItemToObject(root, "format", cJSON_CreateString(CFB_FORMAT));
    cJSON_AddItemToObject(root, "version", cJSON_CreateNumber(CFB_VERSION));
    cJSON_AddItemToObject(root, "created", cJSON_CreateString(created));
    /* 明文条目数只用于状态行（"上次备份：日期，N 项"），不含键名/值 */
    cJSON_AddItemToObject(root, "items", cJSON_CreateNumber(item_n));
    cJSON_AddItemToObject(kdf, "algo", cJSON_CreateString(CFB_KDF_ALGO));
    cJSON_AddItemToObject(kdf, "iterations", cJSON_CreateNumber(CFB_KDF_ITER));
    cJSON_AddItemToObject(kdf, "salt", cJSON_CreateString(salt_b64));
    cJSON_AddItemToObject(cipher, "algo", cJSON_CreateString(CFB_CIPHER_ALGO));
    cJSON_AddItemToObject(cipher, "iv", cJSON_CreateString(iv_b64));
    cJSON_AddItemToObject(root, "kdf", kdf);
    cJSON_AddItemToObject(root, "cipher", cipher);
    cJSON_AddItemToObject(root, "hmac", cJSON_CreateString(CFB_HMAC_ALGO));
    cJSON_AddItemToObject(root, "tag", cJSON_CreateString(tag_b64));
    cJSON_AddItemToObject(root, "ciphertext", cJSON_CreateString(ct_b64));

    json = cJSON_PrintUnformatted(root);
    if (NULL == json) {
        rt = CFB_ERR_NOSPACE;
        goto __out;
    }
    if (strlen(json) + 1 > cap) {
        rt = CFB_ERR_NOSPACE;
        goto __out;
    }
    memcpy(out, json, strlen(json) + 1);
    if (NULL != out_len) {
        *out_len = strlen(json);
    }
    rt = CFB_OK;

__out:
    if (NULL != json) {
        cJSON_free(json);
    }
    if (NULL != root) {
        cJSON_Delete(root);
    }
    if (NULL != plain_root) {
        cJSON_Delete(plain_root);
    }
    if (NULL != salt_b64) {
        cfb_platform_free(salt_b64);
    }
    if (NULL != iv_b64) {
        cfb_platform_free(iv_b64);
    }
    if (NULL != ct_b64) {
        cfb_platform_free(ct_b64);
    }
    if (NULL != tag_b64) {
        cfb_platform_free(tag_b64);
    }
    if (NULL != ciphertext) {
        cfb_platform_free(ciphertext);
    }
    mbedtls_platform_zeroize(keymat, sizeof(keymat));
    return rt;
}

/* ---------- 解码 ---------- */

int cfb_decode(const char *file_json, const char *pass, char *plain_out, size_t cap,
               size_t *plain_len)
{
    cJSON *root = NULL;
    cJSON *kdf = NULL;
    cJSON *cipher = NULL;
    const char *fmt = NULL;
    const char *created = NULL;
    const char *algo = NULL;
    const char *salt_s = NULL;
    const char *iv_s = NULL;
    const char *hmac_s = NULL;
    const char *tag_s = NULL;
    const char *ct_s = NULL;
    uint8_t *salt = NULL;
    uint8_t *iv = NULL;
    uint8_t *tag = NULL;
    uint8_t *ciphertext = NULL;
    uint8_t keymat[2 * CFB_KEY_LEN];
    uint8_t calc[CFB_TAG_LEN];
    size_t salt_len = 0;
    size_t iv_len = 0;
    size_t tag_len = 0;
    size_t clen = 0;
    uint8_t diff = 0;
    int version = 0;
    int rt = CFB_ERR_BAD_FORMAT;

    if (NULL == plain_out || 0 == cap) {
        return CFB_ERR_PARAM;
    }
    plain_out[0] = '\0';
    if (NULL != plain_len) {
        *plain_len = 0;
    }
    if (NULL == file_json || NULL == pass) {
        return CFB_ERR_PARAM;
    }
    if (strlen(pass) < CFB_PASS_MIN) {
        return CFB_ERR_PARAM;
    }
    if (strlen(file_json) > CFB_FILE_MAX) {
        return CFB_ERR_NOSPACE;
    }

    memset(keymat, 0, sizeof(keymat));
    memset(calc, 0, sizeof(calc));

    root = cJSON_Parse(file_json);
    if (NULL == root) {
        return CFB_ERR_BAD_FORMAT;
    }
    fmt = __json_str(root, "format");
    if (NULL == fmt || 0 != strcmp(fmt, CFB_FORMAT)) {
        goto __out;
    }
    version = __json_int(root, "version", 0);
    if (version != CFB_VERSION) {
        rt = CFB_ERR_VERSION;
        goto __out;
    }
    kdf = cJSON_GetObjectItemCaseSensitive(root, "kdf");
    cipher = cJSON_GetObjectItemCaseSensitive(root, "cipher");
    if (!cJSON_IsObject(kdf) || !cJSON_IsObject(cipher)) {
        goto __out;
    }
    algo = __json_str(kdf, "algo");
    if (NULL == algo || 0 != strcmp(algo, CFB_KDF_ALGO) ||
        __json_int(kdf, "iterations", 0) != CFB_KDF_ITER) {
        goto __out;
    }
    algo = __json_str(cipher, "algo");
    if (NULL == algo || 0 != strcmp(algo, CFB_CIPHER_ALGO)) {
        goto __out;
    }
    hmac_s = __json_str(root, "hmac");
    if (NULL == hmac_s || 0 != strcmp(hmac_s, CFB_HMAC_ALGO)) {
        goto __out;
    }
    created = __json_str(root, "created");
    (void)created; /* 解码不依赖时间，只要求字段存在（缺失不算致命） */

    salt_s = __json_str(kdf, "salt");
    iv_s = __json_str(cipher, "iv");
    tag_s = __json_str(root, "tag");
    ct_s = __json_str(root, "ciphertext");
    if (NULL == salt_s || NULL == iv_s || NULL == tag_s || NULL == ct_s) {
        goto __out;
    }
    salt = __b64_dec_alloc(salt_s, &salt_len);
    iv = __b64_dec_alloc(iv_s, &iv_len);
    tag = __b64_dec_alloc(tag_s, &tag_len);
    ciphertext = __b64_dec_alloc(ct_s, &clen);
    if (NULL == salt || NULL == iv || NULL == tag || NULL == ciphertext ||
        salt_len != CFB_SALT_LEN || iv_len != CFB_IV_LEN || tag_len != CFB_TAG_LEN) {
        goto __out;
    }
    if (0 == clen || 0 != (clen % 16)) {
        goto __out;
    }

    rt = __derive_keys(pass, salt, keymat);
    if (CFB_OK != rt) {
        goto __out;
    }
    if (0 != mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                             keymat + CFB_KEY_LEN, CFB_KEY_LEN, ciphertext, clen, calc)) {
        rt = CFB_ERR_CRYPTO;
        goto __out;
    }
    /* 定时安全比较：不因第一个不同字节提前返回（避免给离线爆破留时间侧信道） */
    for (size_t i = 0; i < CFB_TAG_LEN; i++) {
        diff |= (uint8_t)(tag[i] ^ calc[i]);
    }
    if (0 != diff) {
        rt = CFB_ERR_AUTH;
        goto __out;
    }

    rt = __decrypt(keymat, iv, ciphertext, clen, plain_out, cap, plain_len);

__out:
    if (NULL != salt) {
        cfb_platform_free(salt);
    }
    if (NULL != iv) {
        cfb_platform_free(iv);
    }
    if (NULL != tag) {
        cfb_platform_free(tag);
    }
    if (NULL != ciphertext) {
        cfb_platform_free(ciphertext);
    }
    if (NULL != root) {
        cJSON_Delete(root);
    }
    mbedtls_platform_zeroize(keymat, sizeof(keymat));
    mbedtls_platform_zeroize(calc, sizeof(calc));
    return rt;
}
