/**
 * @file ui_vnc.h
 * @brief P5 VNC 页：远端画面 canvas + 触屏指针转发 + 软键盘转发 + CFG 覆盖层
 */

#ifndef __UI_VNC_H__
#define __UI_VNC_H__

#include "lvgl.h"
#include "vnc_client.h"

#ifdef __cplusplus
extern "C" {
#endif

lv_obj_t *ui_vnc_create(lv_obj_t *page);
void ui_vnc_on_show(void);
void ui_vnc_on_hide(void);

/**
 * @brief 从 KV 读出 VNC 目标并组装连接参数（自测用）
 * @return 0 成功，-1 未配置或格式不对
 */
int ui_vnc_make_cfg(VNC_CFG_T *cfg);

#ifdef __cplusplus
}
#endif

#endif /* __UI_VNC_H__ */
