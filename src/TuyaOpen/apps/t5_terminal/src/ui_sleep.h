/**
 * @file ui_sleep.h
 * @brief 睡眠盒页面：白噪音/睡前模式/渐亮闹钟
 *
 * M1 注册表规矩（对齐 wave2b 按需页方案）：
 * - 一切对象（含"起床啦"弹层、闹钟弹层）只挂自身 page 容器，不挂 screen；
 * - on_show/on_hide 由注册表回调触发，页面隐藏不停白噪音/闹钟（声音继续，
 *   屏幕亮度交还 ui_power 状态机）；
 * - destroy 幂等：删定时器、删弹层、删根容器、全部 static 指针置 NULL。
 */

#ifndef __UI_SLEEP_H__
#define __UI_SLEEP_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 建页（挂注册表 page 容器；内部调 sleepbox_init，幂等） */
void ui_sleep_create(lv_obj_t *parent);

void ui_sleep_on_show(void);
void ui_sleep_on_hide(void);

/** destroy 回调（幂等，规矩见 ui_app.h 注释）：停白噪音、拆定时器与弹层 */
void ui_sleep_destroy(void);

/** 自测/浸泡探测用：页面是否可见 */
bool ui_sleep_visible(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_SLEEP_H__ */
