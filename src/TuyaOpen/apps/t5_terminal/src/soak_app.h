/**
 * @file soak_app.h
 * @brief 8 小时浸泡测试工具（仅 T5_SOAK_ENABLE=1 的测试镜像启用）
 */
#ifndef __SOAK_APP_H__
#define __SOAK_APP_H__

#ifdef __cplusplus
extern "C" {
#endif

/* 启动浸泡线程（未启用时为空函数） */
void soak_app_start(void);

/* 由 UI 的 1 s 定时器调用：消费切页请求（未启用时为空函数） */
void soak_app_tick(void);

/* 浸泡线程栈水位（word），未启用返回 0 */
unsigned int soak_app_stack_watermark(void);

#ifdef __cplusplus
}
#endif

#endif /* __SOAK_APP_H__ */
