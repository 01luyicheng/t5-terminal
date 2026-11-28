/**
 * @file ui_files.h
 * @brief P3 FILES 页：当前存储的目录浏览 / 新建 / 重命名 / 删除
 */

#ifndef __UI_FILES_H__
#define __UI_FILES_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_files_create(lv_obj_t *parent);
void ui_files_on_show(void);
void ui_files_refresh(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_FILES_H__ */
