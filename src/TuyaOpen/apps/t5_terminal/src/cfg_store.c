/**
 * @file cfg_store.c
 * @brief 配置存储公共层实现：凭据 KV 读写收口 + KV 幂等 + 掩码防线
 */
#include "cfg_store.h"

#include "tal_api.h"
#include "tal_kv.h"

#include <stdbool.h>
#include <string.h>

/* 当前 KV 落盘密钥（沿用 net_app 旧值，保持既有 flash 数据可读）。
 * 审计 11 号 P2：这是固件内置常量，能 dump flash 者可解——不是安全存储。
 * 换密钥来源/算法的唯一入口见下方 __cred_encode/__cred_decode。 */
#define CFG_STORE_KV_SEED "vmlkasdh93dlvlcy"
#define CFG_STORE_KV_KEY  "dflfuap134ddlduq"

/* 掩码字符串：展示用，绝不落盘（铁律 1） */
#define CFG_STORE_MASK_STR "********"

/* 掩码判定的长度即 8；单独定义避免依赖常量折叠 */
#define CFG_STORE_MASK_LEN 8

/* set_if_changed 的比较缓冲：现有凭据最长 ssh_cfg(~200)/私钥 DER(~121)/
 * wifi_cfg(~144)，512 留足余量；超长时退化为直接写，不影响正确性。 */
#define CFG_STORE_CMP_BUF 512

static bool s_inited = false;

/* ---------- 凭据编解码（全仓唯一入口） ---------- */

/**
 * @brief 凭据编码：写 KV 前调用
 *
 * 当前实现为恒等拷贝：tal_kv 自身已按 seed/key 加密落盘，应用层不叠加。
 * 未来若改为应用层加密（例如换 KDF、换算法），只改这里；对称地改
 * __cred_decode。des_ecb 只用于 VNC Auth 协议，不属于存储路径。
 */
static int __cred_encode(const void *in, size_t len, void *out, size_t cap, size_t *out_len)
{
    if (NULL == in || NULL == out || NULL == out_len) {
        return CFG_STORE_ERR_PARAM;
    }
    if (cap < len) {
        return CFG_STORE_ERR_NOSPACE;
    }
    memcpy(out, in, len);
    *out_len = len;
    return CFG_STORE_OK;
}

/**
 * @brief 凭据解码：读 KV 后调用
 *
 * 与 __cred_encode 严格对称；当前为恒等拷贝。
 */
static int __cred_decode(const void *in, size_t len, void *out, size_t cap, size_t *out_len)
{
    if (NULL == in || NULL == out || NULL == out_len) {
        return CFG_STORE_ERR_PARAM;
    }
    if (cap < len) {
        return CFG_STORE_ERR_NOSPACE;
    }
    memcpy(out, in, len);
    *out_len = len;
    return CFG_STORE_OK;
}

/* ---------- 内部工具 ---------- */

/* 全星号串即掩码：拒绝落盘（铁律 1 的机制防线） */
static bool __is_mask(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;

    if (NULL == p || CFG_STORE_MASK_LEN != len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if ('*' != p[i]) {
            return false;
        }
    }
    return true;
}

static int __raw_get(const char *key, uint8_t **val, size_t *len)
{
    int rt;

    *val = NULL;
    *len = 0;
    rt = tal_kv_get(key, val, len);
    if (OPRT_OK != rt || NULL == *val || 0 == *len) {
        /* 诊断：只打返回码/长度/空指针标志，绝不打值明文 */
        PR_WARN("cfg_store raw_get %s: rt=%d len=%u val_null=%d", key, rt, (unsigned)*len,
                (NULL == *val) ? 1 : 0);
        if (NULL != *val) {
            tal_kv_free(*val);
            *val = NULL;
        }
        *len = 0;
        return (OPRT_OK != rt) ? CFG_STORE_ERR_KV : CFG_STORE_ERR_NOT_FOUND;
    }
    return CFG_STORE_OK;
}

/* ---------- 对外 API ---------- */

int cfg_store_init(void)
{
    int rt;

    /* 铁律 2：SDK 的 tal_kv_init 不幂等。重复调用会重新派生 seed/key、重建
     * mutex 并二次 lfs_mount，旧句柄泄漏；更严重的是已落盘凭据在新密钥下
     * 不可读，等于启动期把 Wi-Fi/网关/AI/SSH 凭据全部丢光。故全仓只走这里。 */
    if (s_inited) {
        return CFG_STORE_OK;
    }

    rt = tal_kv_init(&(tal_kv_cfg_t){.seed = CFG_STORE_KV_SEED, .key = CFG_STORE_KV_KEY});
    if (OPRT_OK != rt) {
        /* 不因 KV 初始化失败阻塞开机（与原 net_app 行为一致），但同样不再重试，
         * 避免重复 tal_kv_init 造成的密钥重置/句柄泄漏。 */
        PR_ERR("cfg_store: tal_kv_init failed: %d (kv unavailable this boot)", rt);
        s_inited = true;
        return CFG_STORE_ERR_KV;
    }

    s_inited = true;
    PR_NOTICE("cfg_store: kv initialized (once per boot)");
    return CFG_STORE_OK;
}

int cfg_store_get_cred(const char *key, void *buf, size_t cap, size_t *out_len)
{
    uint8_t *val = NULL;
    size_t len = 0;
    int rt;

    /* 诊断：入口只打 key 名与容量，不打值 */
    PR_DEBUG("cfg_store get: key=%s cap=%u", key, (unsigned)cap);
    if (NULL != out_len) {
        *out_len = 0;
    }
    if (NULL == key || '\0' == key[0] || (NULL == buf && cap > 0)) {
        return CFG_STORE_ERR_PARAM;
    }

    rt = __raw_get(key, &val, &len);
    if (CFG_STORE_OK != rt) {
        return rt;
    }

    if (NULL == buf) {
        /* 探测模式：只回所需长度 */
        if (NULL != out_len) {
            *out_len = len;
        }
        tal_kv_free(val);
        return CFG_STORE_OK;
    }

    if (cap < len) {
        if (NULL != out_len) {
            *out_len = len;
        }
        tal_kv_free(val);
        return CFG_STORE_ERR_NOSPACE;
    }

    rt = __cred_decode(val, len, buf, cap, out_len);
    tal_kv_free(val);
    if (CFG_STORE_OK != rt) {
        return rt;
    }
    /* 二进制调用方看 out_len；文本调用方可直接当字符串用 */
    if (cap > len) {
        ((uint8_t *)buf)[len] = '\0';
    }
    return CFG_STORE_OK;
}

int cfg_store_set_cred(const char *key, const void *data, size_t len)
{
    uint8_t buf[CFG_STORE_CMP_BUF];
    size_t n = 0;
    int rt;

    if (NULL == key || '\0' == key[0] || (NULL != data && __is_mask(data, len))) {
        return (NULL != data && __is_mask(data, len)) ? CFG_STORE_ERR_MASK
                                                      : CFG_STORE_ERR_PARAM;
    }
    if (0 == len) {
        /* 空值语义：删除该凭据（用户主动清空） */
        rt = tal_kv_del(key);
        return (OPRT_OK == rt) ? CFG_STORE_OK : CFG_STORE_ERR_KV;
    }
    if (NULL == data) {
        return CFG_STORE_ERR_PARAM;
    }

    if (len > sizeof(buf)) {
        /* 超长凭据不常见；不做比较缓冲，直接编码到堆。 */
        uint8_t *heap = (uint8_t *)tal_malloc(len);

        if (NULL == heap) {
            return CFG_STORE_ERR_KV;
        }
        rt = __cred_encode(data, len, heap, len, &n);
        if (CFG_STORE_OK == rt) {
            rt = (OPRT_OK == tal_kv_set(key, heap, n)) ? CFG_STORE_OK : CFG_STORE_ERR_KV;
        }
        tal_free(heap);
        return rt;
    }

    rt = __cred_encode(data, len, buf, sizeof(buf), &n);
    if (CFG_STORE_OK != rt) {
        return rt;
    }
    return (OPRT_OK == tal_kv_set(key, buf, n)) ? CFG_STORE_OK : CFG_STORE_ERR_KV;
}

int cfg_store_set_cred_if_changed(const char *key, const void *data, size_t len)
{
    uint8_t old[CFG_STORE_CMP_BUF];
    size_t old_len = 0;
    int rt;

    if (NULL == key || '\0' == key[0] || (NULL != data && __is_mask(data, len))) {
        return (NULL != data && __is_mask(data, len)) ? CFG_STORE_ERR_MASK
                                                      : CFG_STORE_ERR_PARAM;
    }
    if (0 == len) {
        rt = tal_kv_del(key);
        return (OPRT_OK == rt) ? CFG_STORE_OK : CFG_STORE_ERR_KV;
    }
    if (NULL == data) {
        return CFG_STORE_ERR_PARAM;
    }

    /* 旧值读取失败（无值/尺寸不足）都退化为直接写：语义安全，最坏多写一次。 */
    rt = cfg_store_get_cred(key, old, sizeof(old), &old_len);
    if (CFG_STORE_OK == rt && old_len == len && 0 == memcmp(old, data, len)) {
        return CFG_STORE_OK; /* 值未变化，不碰 flash */
    }

    return cfg_store_set_cred(key, data, len);
}

const char *cfg_store_mask(const char *cred)
{
    if (NULL == cred || '\0' == cred[0]) {
        return "";
    }
    return CFG_STORE_MASK_STR;
}