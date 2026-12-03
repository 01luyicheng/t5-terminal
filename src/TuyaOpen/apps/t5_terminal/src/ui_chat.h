/**
 * @file ui_chat.h
 * @brief AI 对话覆盖层（配置页入口，不新增页签）
 */
#ifndef __UI_CHAT_H__
#define __UI_CHAT_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 打开对话覆盖层（含"配置"按钮进入 key/服务/模型设置） */
void ui_chat_open(void);

/* 直接打开 key/服务/模型配置（配置页入口用） */
void ui_chat_open_cfg(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_CHAT_H__ */
