/**
 * @file ui_term.h
 * @brief P4 TERM 页：SSH 会话 + VT100 渲染 + 特殊键条
 */

#ifndef __UI_TERM_H__
#define __UI_TERM_H__

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"
#include "ssh_client.h"

#ifdef __cplusplus
extern "C" {
#endif

lv_obj_t *ui_term_create(lv_obj_t *page);
void ui_term_on_show(void);
void ui_term_on_hide(void);

/* 是否已进入 shell（用于自测判断连接阶段） */
bool ui_term_shell_ready(void);
uint32_t ui_term_rx_bytes(void);
uint32_t ui_term_fps(void);

/* 自测/日志用：设置信息条上的连接目标文本（如 "192.0.2.2"） */
void ui_term_set_conn_text(const char *text);

#ifdef __cplusplus
}
#endif

#endif /* __UI_TERM_H__ */
