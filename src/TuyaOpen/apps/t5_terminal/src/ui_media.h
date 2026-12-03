/**
 * @file ui_media.h
 * @brief P3 MEDIA 页：相机预览 + 录音/回放/保存 + 拍照
 */

#ifndef __UI_MEDIA_H__
#define __UI_MEDIA_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_media_create(lv_obj_t *parent);
void ui_media_on_show(void);
void ui_media_on_hide(void);

/* 自测用：把最新一帧转进 canvas 缓冲，返回 0 表示成功取到帧 */
int ui_media_probe(uint32_t *fps, uint32_t *first_ms, uint32_t *conv_ms, uint32_t *seq);

#ifdef __cplusplus
}
#endif

#endif /* __UI_MEDIA_H__ */
