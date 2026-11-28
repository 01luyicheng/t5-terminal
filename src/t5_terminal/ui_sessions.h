/**
 * @file ui_sessions.h
 * @brief v0.9 S1.1 共用"会话"覆盖层：终端页与远程页各挂一份
 *
 * 只做展示与选择，连接动作交回调用页（各页自己拼 SSH/VNC 配置），
 * 避免两页复制一套连接逻辑。
 */

#ifndef __UI_SESSIONS_H__
#define __UI_SESSIONS_H__

#include "lvgl.h"
#include "session_store.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*UI_SESS_CONNECT_CB)(const SESSION_T *s);
typedef int (*UI_SESS_CURRENT_CB)(SESSION_T *out);
typedef void (*UI_SESS_CFG_CB)(void);
typedef bool (*UI_SESS_ACTIVE_CB)(const SESSION_T *s);

typedef struct {
    UI_SESS_CONNECT_CB on_connect;  /* 必填：点会话行 */
    UI_SESS_CURRENT_CB on_current;  /* 必填：把本页当前配置转成会话 */
    UI_SESS_CFG_CB on_open_cfg;     /* 可选：打开本页主机配置；NULL 时不显示按钮 */
    UI_SESS_ACTIVE_CB is_active;    /* 可选：命中行标"当前" */
} UI_SESS_CB_T;

typedef struct UI_SESS_CTX UI_SESS_CTX;

/**
 * @brief 在 page 上建覆盖层（初始隐藏），最多挂 2 份（终端页 + 远程页）
 */
UI_SESS_CTX *ui_sessions_attach(lv_obj_t *page, const UI_SESS_CB_T *cb);

void ui_sessions_show(UI_SESS_CTX *c);
void ui_sessions_hide(UI_SESS_CTX *c);
bool ui_sessions_is_visible(const UI_SESS_CTX *c);

#ifdef __cplusplus
}
#endif

#endif /* __UI_SESSIONS_H__ */
