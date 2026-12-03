/**
 * @file ui_ebook.h
 * @brief 电子书页：书库列表 + 阅读页（左右半区翻页 / 底部滑动跳页 / 页码）
 *
 * M1 注册表接入形态（见 INTEGRATION.md）：ON_DEMAND 应用，
 * ui_ebook_create/on_show/on_hide/destroy 四件套齐全。
 */

#ifndef __UI_EBOOK_H__
#define __UI_EBOOK_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_ebook_create(lv_obj_t *parent);
void ui_ebook_on_show(void);
void ui_ebook_on_hide(void);
void ui_ebook_destroy(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_EBOOK_H__ */
