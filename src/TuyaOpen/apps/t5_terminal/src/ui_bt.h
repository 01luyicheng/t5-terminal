/**
 * @file ui_bt.h
 * @brief 蓝牙子页（设置页第 9 子页）：开关、扫描列表、连接/断开
 *
 * r4a3：原独立覆盖层 ui_bt_open() 废除，改为设置页子页（形态与
 * ui_wifi 一致）：页壳 ui_ds_page_shell + 设备列表 ui_ds_list。
 */
#ifndef __UI_BT_H__
#define __UI_BT_H__

#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl.h"
#include "ui_ds.h"

/* 用户点了页头的"返回" */
typedef void (*ui_bt_cb_t)(void);

/* 建蓝牙子页：parent = 设置标签页的 320x412 容器；只建一次；返回页壳（根容器初始隐藏） */
ui_ds_page_t *ui_bt_create(lv_obj_t *parent, ui_bt_cb_t on_back);

void ui_bt_on_show(void); /* 进入页面：强制刷一次 + 起 400ms 定时器 */
void ui_bt_on_hide(void); /* 离开页面：停定时器 */

#ifdef __cplusplus
}
#endif

#endif /* __UI_BT_H__ */
