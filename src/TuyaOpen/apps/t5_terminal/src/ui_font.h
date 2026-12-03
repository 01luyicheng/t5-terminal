/**
 * @file ui_font.h
 * @brief 16px 中文点阵字体（GB2312 一级 3790 字 + ASCII，2bpp）
 *
 * 字模是常量数组，全部留在 Flash（约 263 KB），不占 RAM。
 * 生成命令见 spec.md §9.9。
 */

#ifndef UI_FONT_H
#define UI_FONT_H

#include "lvgl.h"

LV_FONT_DECLARE(lv_font_cjk_16)

#endif /* UI_FONT_H */
