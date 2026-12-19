/**
 * @file ui_chat.h
 * @brief AI 对话子页（r4a2）：由 ui_settings 以"页壳接入"方式挂为子页，
 *        页壳由本文件提供（形态同 ui_wifi_create），配置改走设置页自建的
 *        "AI 配置"子页（ui_settings.c 表单机制）。
 */
#ifndef __UI_CHAT_H__
#define __UI_CHAT_H__

#include "lvgl.h"
#include "ui_ds.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 无参回调（页壳 on_back / 页头主操作共用） */
typedef void (*ui_chat_cb_t)(void);

/**
 * @brief 建对话子页（只建一次，重复调用返回已建页壳）
 * @param parent  设置标签页的 320x412 容器（同其他 sub_shell_new 的 page）
 * @param on_back 页壳"返回"回调（→ 设置中心页，由 ui_settings 提供）
 * @param on_cfg  页头"配置"回调（→ AI 配置子页，由 ui_settings 提供）
 * @return 页壳指针（根容器初始隐藏）
 */
ui_ds_page_t *ui_chat_create(lv_obj_t *parent, ui_chat_cb_t on_back, ui_chat_cb_t on_cfg);

void ui_chat_on_show(void);    /* 进入页面：刷状态行/按钮、起定时器 */
void ui_chat_on_hide(void);    /* 离开页面：停定时器（生成中则取消） */
void ui_chat_notify_cfg(void); /* 配置可能变了：刷新状态行 */
void ui_chat_clear(void);      /* 清空对话显示与上下文（配置页"清空对话"用） */

#ifdef __cplusplus
}
#endif

#endif /* __UI_CHAT_H__ */
