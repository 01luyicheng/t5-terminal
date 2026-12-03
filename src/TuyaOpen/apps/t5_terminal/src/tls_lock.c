/**
 * @file tls_lock.c
 * @brief 跨模块 TLS 三方握手串行化锁实现（weather_client + llm_client 共用）
 *
 * 详见 tls_lock.h 头注释。要点：
 * - 单锁：把 weather/llm 两条 TLS 握手段串到同一把锁上，杜绝并发握手踩踏
 *   全局 RNG/entropy 与 SSL context。
 * - 只锁握手指：调用方在 mbedtls_ssl_handshake 前后加锁/解锁，握手成功后
 *   立即释放，后续读写不持锁（读写本身各用各自的 connection context，互不
 *   共享），把锁竞争窗口压到最短。
 * - 初始化时机：user_main 启动早期单线程创建；__ensure 式懒兜底仅在极端情况
 *   下补建，且 tal_mutex 句柄为对齐单字，并发写同一指针的实际风险可忽略
 *   （正常路径 boot 已建好）。
 */

#include "tls_lock.h"

static MUTEX_HANDLE s_tls_lock = NULL;

void tls_handshake_lock_init(void)
{
    if (NULL != s_tls_lock) {
        return; /* 幂等 */
    }
    if (OPRT_OK != tal_mutex_create_init(&s_tls_lock)) {
        PR_ERR("tls_lock: mutex create failed");
        s_tls_lock = NULL;
        return;
    }
    PR_NOTICE("tls_lock: shared handshake lock ready");
}

static MUTEX_HANDLE __ensure(void)
{
    /* 正常路径：user_main 已建好。极端兜底（如 boot 早期被调）才懒建——
     * 此处不追求绝对线程安全：TLS 握手发生在网络线程，启动创建已完成 */
    if (NULL == s_tls_lock) {
        tls_handshake_lock_init();
    }
    return s_tls_lock;
}

int tls_handshake_lock(void)
{
    MUTEX_HANDLE l = __ensure();

    if (NULL == l) {
        return OPRT_INVALID_PARM;
    }
    return tal_mutex_lock(l);
}

void tls_handshake_unlock(void)
{
    if (NULL != s_tls_lock) {
        tal_mutex_unlock(s_tls_lock);
    }
}
