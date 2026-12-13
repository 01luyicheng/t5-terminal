/**
 * @file ui_font.h
 * @brief 界面两级字号：16px 正文 + 24px 标题，均为 Noto Sans SC 点阵（2bpp，全在 Flash）
 *
 * 正文/控件文字用 UI_FONT_BODY，标签栏/页标题/分组名用 UI_FONT_TITLE。
 * - lv_font_cjk_16：GB2312 常用字 + ASCII，约 263KB，生成方式见 spec.md §9.9
 * - lv_font_cjk_24：只收界面词表（源码字符串里出现过的字），约 130KB；
 *   新增界面文案后运行 `python3 tools/gen_font_cjk_24.py` 重新生成
 *
 * 新写界面文字前先确认两种字体里都有这个字（开机日志 FONT CHECK 会按每个标签
 * 实际使用的字体逐字检查，缺字报 missing）。
 */

#ifndef UI_FONT_H
#define UI_FONT_H

#include "lvgl.h"

LV_FONT_DECLARE(lv_font_cjk_16)
LV_FONT_DECLARE(lv_font_cjk_24)

#define UI_FONT_BODY  (&lv_font_cjk_16)
#define UI_FONT_TITLE (&lv_font_cjk_24)

#endif /* UI_FONT_H */
