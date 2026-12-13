/**
 * @file t5_remote.h
 * @brief t5_terminal 开发机遥控真机通路（串口 CLI + 截图 + 触摸注入 + 延迟测量）
 *
 * 用法：tuya_main.c 在 lv_vendor_start() 之后调用一次 t5_remote_init()。
 * 内部会拉起 UART0 CLI（tal_cli_init_with_uart），并注册 t5_* 命令组。
 * 整个模块仅在 CONFIG_ENABLE_SERIAL_CLI_CMD 打开时编译实体，关闭时为空实现。
 */

#ifndef __T5_REMOTE_H__
#define __T5_REMOTE_H__

#ifdef __cplusplus
extern "C" {
#endif

void t5_remote_init(void);

#ifdef __cplusplus
}
#endif

#endif /* __T5_REMOTE_H__ */
