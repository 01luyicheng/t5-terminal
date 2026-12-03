/**
 * @file ui_pomo.h
 * @brief 专注页：7 段数码管大倒计时 + 暂停/放弃/确认 + 7 天柱状统计
 */

#ifndef __UI_POMO_H__
#define __UI_POMO_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 由 ui_app 创建"专注"页时调用一次（v0.10：ON_DEMAND，从启动器"生活"组
 * 格子进入；首次进入时拉起 pomo 常驻线程并注册息屏豁免） */
void ui_pomo_create(lv_obj_t *parent);

/* 页面切换回调：ui_app_switch_page 里按需调用 */
void ui_pomo_on_show(void);
void ui_pomo_on_hide(void);

/**
 * G8 销毁回调（注册表 destroy 字段用）：删刷新定时器并清空本页全部 static
 * 指针。幂等；只在 LVGL 线程调用（RESIDENT 阶段不会被调，转 ON_DEMAND 后
 * 由 ui_app close 心跳路径触发）。只拆 UI，pomo 工作线程与会话照跑。
 */
void ui_pomo_destroy(void);

/* 页面是否可见（自测/浸泡探针用） */
bool ui_pomo_visible(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_POMO_H__ */
