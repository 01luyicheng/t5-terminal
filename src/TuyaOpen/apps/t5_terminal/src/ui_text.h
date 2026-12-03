/**
 * @file ui_text.h
 * @brief 界面文案工具：状态/错误中文化、UTF-8 安全截断、启动字体自检
 */

#ifndef UI_TEXT_H
#define UI_TEXT_H

#include "lvgl.h"

/* 把底层英文状态串映射成中文（未知项原样返回，便于对照串口日志） */
const char *ui_text_net_state(const char *raw);
const char *ui_text_ssh_state(const char *raw);
const char *ui_text_vnc_state(const char *raw);

/* 把底层错误串（含具体原因）翻译成人话；说不清时返回"连接失败" */
const char *ui_text_err(const char *raw);

/**
 * @brief 按像素宽度截断字符串，超长时在字素边界截断并补"…"
 *
 * 只在完整 UTF-8 字符之间切，绝不会切出半个汉字。
 */
void ui_text_fit(char *dst, uint32_t cap, const char *src, const lv_font_t *font, int32_t max_w);

/**
 * @brief 启动自检：遍历界面所有标签逐字查字形，并验证中文截断
 *
 * 结果打到串口：FONT CHECK / FONT FIT 两行。
 */
void ui_text_selftest(void);

#endif /* UI_TEXT_H */
