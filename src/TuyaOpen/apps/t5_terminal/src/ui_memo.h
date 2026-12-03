/**
 * @file ui_memo.h
 * @brief 语音备忘录页：列表（时间+时长）/录音按钮/即点即播/删除确认/容量头
 *
 * M1 注册表接入形态（见 INTEGRATION.md）：ON_DEMAND 应用，
 * ui_memo_create/on_show/on_hide/destroy 四件套齐全。
 */

#ifndef __UI_MEMO_H__
#define __UI_MEMO_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_memo_create(lv_obj_t *parent);
void ui_memo_on_show(void);
void ui_memo_on_hide(void);
void ui_memo_destroy(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_MEMO_H__ */
