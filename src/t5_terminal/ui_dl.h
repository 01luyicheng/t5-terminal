/**
 * @file ui_dl.h
 * @brief 下载页：URL 输入（软键盘 + 历史）+ 开始/停止 + 进度/速率显示
 */

#ifndef __UI_DL_H__
#define __UI_DL_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 由 ui_app 在创建"下载"页时调用一次 */
void ui_dl_create(lv_obj_t *parent);

/* 页面切换回调：ui_app_switch_page 里按需调用 */
void ui_dl_on_show(void);
void ui_dl_on_hide(void);

/**
 * G8 销毁回调（注册表 destroy 字段用）：删进度定时器并清空本页全部 static
 * 指针。幂等；只在 LVGL 线程调用（RESIDENT 阶段不会被调，转 ON_DEMAND 后
 * 由 ui_app close 心跳路径触发）。
 */
void ui_dl_destroy(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_DL_H__ */
