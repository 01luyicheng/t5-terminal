/**
 * @file ui_kitchen.h
 * @brief 厨房计时器页面：3 列并行计时 + 快捷时长 + 命名 + 取消二次确认
 *
 * M1 注册表规矩（对齐 wave2b 按需页方案）：
 * - 一切对象（含取消确认弹窗、命名弹窗）只挂自身 page 容器，不挂 screen；
 * - on_hide 收键盘（ui_kbd_unbind 仅在本页 bind 过时调用）并关弹窗；
 *   计时与响铃在 kitchen.c 数据层照走（页面只是显示）；
 * - destroy 幂等：删显示定时器、删根容器（连带弹窗）、全部 static 指针置 NULL。
 */

#ifndef __UI_KITCHEN_H__
#define __UI_KITCHEN_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 建页（挂注册表 page 容器；内部调 kitchen_init，幂等） */
void ui_kitchen_create(lv_obj_t *parent);

void ui_kitchen_on_show(void);
void ui_kitchen_on_hide(void);

/** destroy 回调（幂等）：收键盘、拆定时器/弹窗、清指针；不删 kitchen 模块
 *  timer（计时跨页/跨销毁继续，厨房场景关键） */
void ui_kitchen_destroy(void);

/** 自测/浸泡探测用：页面是否可见 */
bool ui_kitchen_visible(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_KITCHEN_H__ */
