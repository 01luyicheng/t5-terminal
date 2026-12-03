/**
 * @file key_app.c
 * @brief P4 设备密钥实现：secp256r1 ECDSA + PKCS#8 DER 存取
 */
/* mbedtls 3.x 默认把结构体成员改名为 private_xxx，这里允许直接访问 grp/Q 等
 * 公开语义字段；结构体布局与库内部一致，只影响编译期成员名。 */
#define MBEDTLS_ALLOW_PRIVATE_ACCESS

#include "key_app.h"

#include "cfg_store.h" /* 阶段2-B：SSH 主机私钥属凭据，二进制存取收口到此 */
#include "tal_api.h"
#include "tal_kv.h"

#include "mbedtls/base64.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"
#include "mbedtls/pk.h"
#include "mbedtls/platform.h"
#include "mbedtls/sha256.h"
#include "mbedtls/threading.h"

#include <stdio.h>
#include <string.h>

#define KEY_APP_KV_SEED  "vmlkasdh93dlvlcy"
#define KEY_APP_KV_KEY   "dflfuap134ddlduq"
#define KEY_APP_EC_KEY   "ssh_key_ec"
#define KEY_APP_ALG_NAME "ecdsa-sha2-nistp256"
#define KEY_APP_CURVE    "nistp256"

static mbedtls_pk_context s_key;
static bool s_key_inited = false;
static bool s_ready = false;

static mbedtls_entropy_context s_entropy;
static mbedtls_ctr_drbg_context s_drbg;
static bool s_rng_inited = false;

static uint8_t s_pub_blob[128];
static size_t s_pub_blob_len = 0;
static char s_pub_line[256];

/* -------------------------------------------------------------------------- */
/*                       mbedTLS 运行环境（线程锁 + 内存）                       */
/* -------------------------------------------------------------------------- */
static void __mtx_init(mbedtls_threading_mutex_t *mutex)
{
    if (NULL == mutex) {
        return;
    }

    mutex->is_valid = (0 == tal_mutex_create_init(&mutex->mutex));
}

static void __mtx_free(mbedtls_threading_mutex_t *mutex)
{
    if (NULL == mutex || !mutex->is_valid) {
        return;
    }

    (void)tal_mutex_release(mutex->mutex);
    mutex->is_valid = 0;
}

static int __mtx_lock(mbedtls_threading_mutex_t *mutex)
{
    if (NULL == mutex || !mutex->is_valid) {
        return MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
    }

    return (0 != tal_mutex_lock(mutex->mutex)) ? MBEDTLS_ERR_THREADING_MUTEX_ERROR : 0;
}

static int __mtx_unlock(mbedtls_threading_mutex_t *mutex)
{
    if (NULL == mutex || !mutex->is_valid) {
        return MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
    }

    return (0 != tal_mutex_unlock(mutex->mutex)) ? MBEDTLS_ERR_THREADING_MUTEX_ERROR : 0;
}

/**
 * @brief 初始化 mbedTLS 全局环境
 *
 * 本 SDK 编译开启了 MBEDTLS_THREADING_ALT，但只有 tuya_tls_init() 才会安装锁回调；
 * 我们不走涂鸦云，必须自己装，否则 ecp/mpi 加锁会返回 -0x1C（BAD_INPUT_DATA）。
 * 同时把 mbedTLS 的 calloc 指到 PSRAM，避免吃内部 SRAM。
 */
static void __crypto_env_init(void)
{
    static bool s_env_ready = false;

    if (s_env_ready) {
        return;
    }
    s_env_ready = true;

    mbedtls_threading_set_alt(__mtx_init, __mtx_free, __mtx_lock, __mtx_unlock);
    mbedtls_platform_set_calloc_free(tal_psram_calloc, tal_psram_free);
}

/**
 * @brief 平台熵源回调
 *
 * mbedTLS 在本 SDK 里没有启用 MBEDTLS_ENTROPY_HARDWARE_ALT，内置熵源没有 poll 源，
 * 直接用 mbedtls_entropy_func 会返回 -0x34（SOURCE_FAILED）。这里改用 SDK 的
 * tkl_system_get_random（BK7258 的硬件随机接口封装），只作种子来源。
 */
static int __key_entropy_poll(void *ctx, unsigned char *out, size_t len)
{
    size_t i = 0;

    (void)ctx;

    while (i < len) {
        uint32_t r = (uint32_t)tal_system_get_random(0xFFFFFFFFu);

        for (int b = 0; b < 4 && i < len; b++, i++) {
            out[i] = (uint8_t)(r >> (b * 8));
        }
    }

    return 0;
}

static int __key_rng_init(void)
{
    int ret;

    if (s_rng_inited) {
        return 0;
    }

    mbedtls_entropy_init(&s_entropy);
    mbedtls_ctr_drbg_init(&s_drbg);

    ret = mbedtls_ctr_drbg_seed(&s_drbg, __key_entropy_poll, NULL,
                                (const unsigned char *)"t5board", 7);
    if (0 != ret) {
        PR_ERR("ctr_drbg seed failed: -0x%04x", (unsigned int)-ret);
        return ret;
    }

    s_rng_inited = true;
    return 0;
}

static void __key_put_str(uint8_t *buf, size_t *off, const void *data, size_t len)
{
    uint32_t v = (uint32_t)len;
    uint8_t *p = buf + *off;

    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
    memcpy(p + 4, data, len);
    *off += 4 + len;
}

/******************************************************************************
 *                              密钥生成 / 存取
 ******************************************************************************/
static int __key_generate(void)
{
    int ret;

    mbedtls_pk_init(&s_key);
    s_key_inited = true;

    ret = mbedtls_pk_setup(&s_key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
    if (0 != ret) {
        PR_ERR("pk setup failed: -0x%04x", (unsigned int)-ret);
        return ret;
    }

    ret = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(s_key),
                              mbedtls_ctr_drbg_random, &s_drbg);
    if (0 != ret) {
        PR_ERR("ecp gen key failed: -0x%04x", (unsigned int)-ret);
        return ret;
    }

    PR_NOTICE("new secp256r1 key generated");
    return 0;
}

static int __key_save(void)
{
    uint8_t der[160];
    const uint8_t *p;
    int n;
    int rt;

    /* 注意：pk_write_key_der 把 DER 写到缓冲区尾部，返回的是长度 */
    n = mbedtls_pk_write_key_der(&s_key, der, sizeof(der));
    if (n < 0) {
        PR_ERR("write key der failed: -0x%04x", (unsigned int)-n);
        return OPRT_COM_ERROR;
    }

    p = der + sizeof(der) - (size_t)n;
    /* 私钥属凭据：经 cfg_store 二进制落盘；if_changed 避免重复写同一把钥 */
    rt = cfg_store_set_cred_if_changed(KEY_APP_EC_KEY, p, (size_t)n);
    if (CFG_STORE_OK != rt) {
        PR_ERR("save ec key failed: %d", rt);
        return OPRT_COM_ERROR;
    }

    PR_NOTICE("ec key saved to kv (%u bytes)", (unsigned int)n);
    return 0;
}

static int __key_load(void)
{
    uint8_t val[160]; /* 与 __key_save 的 DER 缓冲同尺寸 */
    size_t len = 0;
    int ret;

    ret = cfg_store_get_cred(KEY_APP_EC_KEY, val, sizeof(val), &len);
    if (CFG_STORE_OK != ret || len < 32) {
        /* 缓冲不足属于"存储里有值但读不全"，不能当成"没有钥"去重建覆盖
         * （否则会把一把好钥悄悄换成新钥，审计 03 号 P2 的触发条件） */
        return (CFG_STORE_ERR_NOSPACE == ret) ? OPRT_COM_ERROR : OPRT_NOT_FOUND;
    }

    mbedtls_pk_init(&s_key);
    s_key_inited = true;

    ret = mbedtls_pk_parse_key(&s_key, val, len, NULL, 0,
                               mbedtls_ctr_drbg_random, &s_drbg);

    if (0 != ret) {
        PR_ERR("parse ec key failed: -0x%04x", (unsigned int)-ret);
        return OPRT_COM_ERROR;
    }

    if (MBEDTLS_PK_ECKEY != mbedtls_pk_get_type(&s_key)) {
        PR_ERR("kv key is not ec key");
        return OPRT_COM_ERROR;
    }

    if (MBEDTLS_ECP_DP_SECP256R1 != mbedtls_pk_ec(s_key)->grp.id) {
        PR_ERR("kv key is not secp256r1");
        return OPRT_COM_ERROR;
    }

    PR_NOTICE("ec key loaded from kv");
    return 0;
}

static int __key_build_pub(void)
{
    mbedtls_ecp_keypair *ec;
    uint8_t q[65];
    size_t qlen = 0;
    size_t off = 0;
    char b64[192];
    size_t b64_len = 0;
    int ret;

    ec = mbedtls_pk_ec(s_key);

    ret = mbedtls_ecp_point_write_binary(&ec->grp, &ec->Q, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                         &qlen, q, sizeof(q));
    if (0 != ret || 65 != qlen) {
        PR_ERR("write ec point failed: %d, qlen=%u", ret, (unsigned int)qlen);
        return OPRT_COM_ERROR;
    }

    /* blob = str(type) + str(curve) + str(Q) */
    s_pub_blob_len = 0;
    __key_put_str(s_pub_blob, &off, KEY_APP_ALG_NAME, strlen(KEY_APP_ALG_NAME));
    __key_put_str(s_pub_blob, &off, KEY_APP_CURVE, strlen(KEY_APP_CURVE));
    __key_put_str(s_pub_blob, &off, q, qlen);
    s_pub_blob_len = off;

    ret = mbedtls_base64_encode((unsigned char *)b64, sizeof(b64), &b64_len,
                                s_pub_blob, s_pub_blob_len);
    if (0 != ret) {
        PR_ERR("base64 encode failed: -0x%04x", (unsigned int)-ret);
        return OPRT_COM_ERROR;
    }

    /* 公钥行保留 base64 的 '=' 填充：去掉会让 authorized_keys 里这一行无法解析 */
    b64[b64_len] = '\0';

    snprintf(s_pub_line, sizeof(s_pub_line), "%s %s t5@board", KEY_APP_ALG_NAME, b64);
    return 0;
}

int key_app_init(void)
{
    int rt;

    if (s_ready) {
        return OPRT_OK;
    }

    /* KV 已由 net_app_init() 初始化：tal_kv_init 不可重入（会重建 mutex 并二次 lfs_mount），
     * 这里不再调用，依赖 tuya_main 中 net_app → key_app 的固定顺序。 */
    __crypto_env_init();

    if (0 != __key_rng_init()) {
        return OPRT_COM_ERROR;
    }
    rt = __key_load();
    if (0 != rt) {
        /* 没有密钥或 KV 损坏，直接重建并覆盖 */
        PR_NOTICE("ssh key missing or broken, rebuild it");
        if (s_key_inited) {
            mbedtls_pk_free(&s_key);
            s_key_inited = false;
        }
        if (0 != __key_generate()) {
            return OPRT_COM_ERROR;
        }
        if (0 != __key_save()) {
            PR_ERR("kv save failed, key will be regenerated next boot");
        }
    }

    if (0 != __key_build_pub()) {
        return OPRT_COM_ERROR;
    }

    s_ready = true;
    PR_NOTICE("SSH PUBKEY: %s", s_pub_line);
    return OPRT_OK;
}

bool key_app_ready(void)
{
    return s_ready;
}

const char *key_app_pubkey_line(void)
{
    if (!s_ready) {
        return "";
    }
    return s_pub_line;
}

const uint8_t *key_app_pubkey_blob(size_t *len)
{
    if (NULL != len) {
        *len = s_ready ? s_pub_blob_len : 0;
    }
    if (!s_ready) {
        return NULL;
    }
    return s_pub_blob;
}

int key_app_sign_sha256(const uint8_t *data, size_t len, uint8_t *sig_der, size_t *sig_len)
{
    mbedtls_ecdsa_context ecdsa;
    unsigned char hash[32];
    size_t olen;
    int ret;

    if (!s_ready || NULL == data || NULL == sig_der || NULL == sig_len) {
        return OPRT_INVALID_PARM;
    }

    olen = *sig_len;
    if (olen < 64) {
        return OPRT_INVALID_PARM;
    }

    mbedtls_sha256(data, len, hash, 0);

    mbedtls_ecdsa_init(&ecdsa);
    ret = mbedtls_ecdsa_from_keypair(&ecdsa, mbedtls_pk_ec(s_key));
    if (0 != ret) {
        mbedtls_ecdsa_free(&ecdsa);
        PR_ERR("ecdsa from keypair failed: -0x%04x", (unsigned int)-ret);
        return OPRT_COM_ERROR;
    }

    /* ecdsa_write_signature 自带签名逻辑，传入 SHA256 类型与摘要即可，
     * 输出的是 DER 编码的 (r,s) */
    ret = mbedtls_ecdsa_write_signature(&ecdsa, MBEDTLS_MD_SHA256, hash, sizeof(hash),
                                        sig_der, olen, &olen,
                                        mbedtls_ctr_drbg_random, &s_drbg);
    mbedtls_ecdsa_free(&ecdsa);

    if (0 != ret) {
        PR_ERR("ecdsa sign failed: -0x%04x", (unsigned int)-ret);
        return OPRT_COM_ERROR;
    }

    *sig_len = olen;
    return OPRT_OK;
}
