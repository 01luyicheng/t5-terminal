/**
 * @file ui_note.h
 * @brief 玄关语音留言机页：留言模式（超大按钮）/ 收听模式（最新留言大按钮）
 *        / 留言列表 三视图
 *
 * M1 注册表接入形态（见 INTEGRATION.md §7）：ON_DEMAND 应用，
 * ui_note_create/on_show/on_hide/destroy 四件套齐全。
 *
 * 两模式说明：
 * - 留言模式（默认，每次 on_show 回到本视图）：全屏超大按钮"按一下留言"
 *   （240x150，满足 ≥200x120 规格），按下开始录音、再按结束落盘，录满 10s
 *   自动停自动落盘（假边沿守卫照 ui_memo）；页面同时显示时钟与"有新留言"
 *   红点提示——进门的家人第一眼即知有留言。默认页刻意干净少元素：5 分钟
 *   无操作后 ui_power 的 DIM(15%)/OFF 息屏链路直接把它变成"低亮度、大字、
 *   少元素"的玄关形态，触摸即回，本页不另做轮播（判断见 INTEGRATION.md §8）。
 * - 收听模式：最新一条留言的大按钮"点按收听"+ 时间显示，按下即播、再按停；
 *   底部小入口进留言列表（复用 ui_memo 的行交互风格：行点击即播 + 行内删
 *   + 按名删除确认弹窗）。
 */

#ifndef __UI_NOTE_H__
#define __UI_NOTE_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_note_create(lv_obj_t *parent);
void ui_note_on_show(void);
void ui_note_on_hide(void);
void ui_note_destroy(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_NOTE_H__ */
