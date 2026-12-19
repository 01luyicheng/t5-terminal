/**
 * @file ui_recorder.h
 * @brief 录音机页（r4d：从相机页迁出的独立录音应用）
 *
 * 注册表接入形态（与 ui_ebook 同）：ON_DEMAND 应用，
 * ui_recorder_create/on_show/on_hide/destroy 四件套齐全。
 */

#ifndef __UI_RECORDER_H__
#define __UI_RECORDER_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_recorder_create(lv_obj_t *parent);
void ui_recorder_on_show(void);
void ui_recorder_on_hide(void);
void ui_recorder_destroy(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_RECORDER_H__ */
