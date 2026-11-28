/**
 * @file ui_launcher.h
 * @brief M2 应用启动器页：分组滚动网格，格子点按经 ui_app_launch 打开应用
 *
 * 启动器页本身是 RESIDENT 常驻 tab（开机建好）；格子指向的对象（本批为
 * 媒体/文件）也全是 RESIDENT——launch 只是切可见容器，不销毁任何对象。
 * 后续批次加"按需应用"格子时：格子回调不用改（走 ui_app_launch 统一入口），
 * 生命周期由注册表 flags 决定。
 */
#ifndef __UI_LAUNCHER_H__
#define __UI_LAUNCHER_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 构建启动器页内容（挂在 ui_app 的"应用"tab 页容器里，开机调用一次）
 * @param parent 页面容器（320x412）
 */
lv_obj_t *ui_launcher_create(lv_obj_t *parent);

#ifdef __cplusplus
}
#endif

#endif /* __UI_LAUNCHER_H__ */
