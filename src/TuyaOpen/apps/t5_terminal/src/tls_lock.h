/**
 * @file tls_lock.h
 * @brief 跨模块 TLS 三方握手串行化锁（weather_client 与 llm_client 共用）
 *
 * mbedtls 3.1.0 的全局 RNG（ctr_drbg/entropy）与 SSL context 为非并发安全：
 * weather 拉取与 llm 调用若各自并发跑 mbedtls_ssl_handshake，会互相踩踏 RNG
 * 状态与握手缓冲（各约 10KB 内部堆）。本模块提供一把进程内静态互斥锁，
 * 只锁"握手段"（conf 设置 + mbedtls_ssl_handshake），握手成功后立即释放，
 * 后续读写不持锁——把锁竞争窗口压到最短。
 *
 * 锁在 user_main() 启动早期单线程创建（见 tuya_main.c），避免多线程懒初始化
 * 竞态；两个 client 通过 tls_handshake_lock()/tls_handshake_unlock() 取用同一把。
 */
#ifndef __TLS_LOCK_H__
#define __TLS_LOCK_H__

#include "tal_api.h"

/* 创建共享握手锁（user_main 启动早期单线程调用，幂等） */
void tls_handshake_lock_init(void);

/* 进入握手段：阻塞直到拿到锁。失败（锁缺失）返回 OPRT_INVALID_PARM */
int tls_handshake_lock(void);

/* 退出握手段：释放锁。无对应持锁时为安全空操作 */
void tls_handshake_unlock(void);

#endif /* __TLS_LOCK_H__ */
