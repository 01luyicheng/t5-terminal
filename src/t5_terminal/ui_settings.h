/**
 * @file ui_settings.h
 * @brief P4 SET 页：Wi-Fi / SSH 配置、软键盘输入、保存到 KV
 */

#ifndef __UI_SETTINGS_H__
#define __UI_SETTINGS_H__

#include "lvgl.h"
#include "ssh_client.h"

#ifdef __cplusplus
extern "C" {
#endif

lv_obj_t *ui_settings_create(lv_obj_t *page);
void ui_settings_on_show(void);

/**
 * @brief 从界面控件取出 SSH 配置
 * @param cfg 输出配置；host 为空时返回 -1
 * @return 0 成功，-1 缺少 host
 */
int ui_settings_apply_cfg(SSH_CFG_T *cfg);

/**
 * @brief 把 SSH 目标回填到 SET 页输入框（会话列表选中主机时调用）
 *
 * 只改界面，不写 KV；是否保存仍由用户点「保存」决定。
 */
void ui_settings_set_target(const SSH_CFG_T *cfg);

#ifdef __cplusplus
}
#endif

#endif /* __UI_SETTINGS_H__ */
