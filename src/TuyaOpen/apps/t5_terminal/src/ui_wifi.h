/**
 * @file ui_wifi.h
 * @brief Wi-Fi 扫描子页（设置页第 6 子页）：网络列表 + 扫描，形态同 ui_ds 页壳
 *
 * r4a1：原全屏覆盖层（自带输入框/连接/保存）废除，只保留"选网络"一件事；
 * 回填与连接走设置页 Wi-Fi 子页（scan_pick_cb/scan_back_cb 回调）。
 */
#ifndef __UI_WIFI_H__
#define __UI_WIFI_H__

#include "ui_ds.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*ui_wifi_back_cb_t)(void);   /* 用户点了页头的"返回" */
typedef void (*ui_wifi_pick_cb_t)(int idx); /* 用户点了第 idx 个扫描结果（idx = net_app_scan_get 的下标） */

/* 建扫描子页：parent = 设置标签页的 320x412 容器；只建一次；返回页壳
 * （根容器初始隐藏，显隐由设置页 sub_open/sub_close 管理） */
ui_ds_page_t *ui_wifi_create(lv_obj_t *parent, ui_wifi_back_cb_t on_back, ui_wifi_pick_cb_t on_pick);

void ui_wifi_on_show(void); /* 进入页面：先刷已有结果，无结果自动扫描，启动 500ms 定时器 */
void ui_wifi_on_hide(void); /* 离开页面：停定时器（结果缓存留在 net_app） */

#ifdef __cplusplus
}
#endif

#endif /* __UI_WIFI_H__ */
