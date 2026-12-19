/**
 * @file ui_theme.h
 * @brief UI 打磨波 1：全局设计令牌（纯 #define，无代码、无依赖）
 *
 * 来源：两份 UX 审查的"全局一致性修复包"——现状 3 套浅蓝（0x7dd3fc /
 * 0x38bdf8 / 0x93c5fd 等）、3 种危险色（0xdc2626 / 0xb91c1c / 0xef4444）、
 * 5 种圆角（4/5/6/8/12）并存，触控目标大量 <40px，无按下态/禁用态约定。
 * 本头文件是唯一权威取值表：波 1 只落地"基建 + 状态栏"，各应用页的
 * 逐页替换在波 2 按"改到哪页引到哪页"的节奏进行（不强制一次改全）。
 *
 * 使用方式：#include "ui_theme.h" 后把字面量换成语义宏；同一页面出现
 * 同语义取值必须引用同一宏，禁止新增字面量色值/圆角（新页面审查口径）。
 * 例外：列表行（34px）为既有密度约定，触控高度豁免；键盘键帽（ui_kbd
 * 40px，r10 起）已达到 UI_TOUCH_MIN，不再是豁免项，见 UI_TOUCH_MIN 注释。
 */

#ifndef __UI_THEME_H__
#define __UI_THEME_H__

/* ---------------- 色板（深色主题，审查 A 全局一致性修复包） ---------------- */

/* 背景/容器三级 */
#define UI_COL_BG        0x0b111a /* 屏幕底色（ui_app_create 现值收编） */
#define UI_COL_PANEL     0x111827 /* 面板：状态栏/输入框/列表条底 */
#define UI_COL_CARD      0x1e293b /* 卡片/格子/浮层面板底 */

/* 描边与文字三级 */
#define UI_COL_BORDER    0x334155 /* 描边/分隔线（card 上的边框同值） */
#define UI_COL_TEXT_HI   0xe5e7eb /* 一级文字：正文/数值（状态栏时钟现值） */
#define UI_COL_TEXT_MID  0x94a3b8 /* 二级文字：标签/说明 */
#define UI_COL_TEXT_LO   0x64748b /* 三级文字：占位/最弱提示 */

/* 语义色 */
#define UI_COL_PRIMARY   0x2563eb /* 主色：确定按钮/选中态/强调底（settings 保存现值） */
#define UI_COL_ACCENT    0x7dd3fc /* 浅蓝统一值：标题/链接/次强调（状态栏标题现值；
                                   * 波 2 把 0x38bdf8/0x93c5fd 等散值并到本值） */
#define UI_COL_OK        0x4ade80 /* 成功：在线/完成/TF 就绪（存储徽标现值） */
#define UI_COL_WARN      0xfbbf24 /* 警告：连接中/INT 回退/响铃类事件 */
#define UI_COL_ERR_TEXT  0xf87171 /* 错误文本：失败提示（只用于文字，不做按钮底） */
#define UI_COL_DANGER    0xdc2626 /* 危险按钮底色：重置密钥/删除类（0xb91c1c/0xef4444 并入） */
#define UI_COL_AMBER     0xb45309 /* 暖橙：暂停/忙碌/警示级操作（暂停·停止·忘记·弹出等注意钮） */
#define UI_COL_OK_DEEP   0x15803d /* 深绿：按钮底专用（"开启/运行中"态、止铃确认）；
                                   * 浅绿 UI_COL_OK 只用于文字——白字压浅绿对比度不足 */
#define UI_COL_BTN_TEXT  0xffffff /* 按钮白字：实底按钮上的文字色（统一取值防散值） */

/* 到点/响铃仪表对色（M3.2 仪表型迁移收编：kitchen/sleep 原字面量成对取值，
 * 只做闪烁/弹层的"警示对比"，语义上不是错误文本，不成对单用无意义） */
#define UI_COL_RING_FLASH 0xef4444 /* 到点警示闪烁亮红：段码 RING 闪相（厨房 3 路到点） */
#define UI_COL_RING_DIM   0x7f1d1d /* 到点警示闪烁暗红：段码 RING 灭相（与上成对） */
#define UI_COL_ALARM_BG   0x450a0a /* 闹钟响铃弹层满幅底：暗红（睡眠盒"起床啦"层） */
#define UI_COL_ALARM_TEXT 0xfca5a5 /* 闹钟响铃弹层大字：亮红（与底成对取值） */

/* 夜间暗色（床头场景：时钟页 DIM 态的压暗显示——半夜看时间不刺眼） */
#define UI_COL_NIGHT 0x9a3412 /* 暗琥珀（orange-800 暗阶）：DIM 态大字/日期/温度；
                                * 恢复色用既有 TEXT_HI/TEXT_LO，不成对单用 */

/* 画布底（media 相机预览画布首帧前的填充色：既有 0x0d1420 收编成令牌，
 * 取值与 UI_COL_KBD_BG 同值但语义独立——预览画布不是键盘域，登记为
 * 画布像素 buffer 唯一例外值，见设计文档 §6.2-B1） */
#define UI_COL_CANVAS 0x0d1420

/* 交互态 */
#define UI_COL_PRESSED   0x4b5f7d /* 按下态：所有可点对象 LV_STATE_PRESSED 统一底
                                   * （settings btn_new / ta 聚焦边沿用现值） */
#define UI_COL_DISABLED  0x475569 /* 禁用态：不可点按钮底 + 弹窗"取消"按钮底 */

/* 标签栏四色（M3.4 总审收编，设计文档 §4.2"标签栏"条目）：__app_switch_to
 * 里的字面量成宏，取值为既有语义令牌的别名（§4.2：激活=PRIMARY 底白字、
 * 未激活=CARD 底 TEXT_MID），只改 ui_app.c 一处，不改既有取值 */
#define UI_COL_TAB_BG     UI_COL_CARD     /* 未激活 tab 底 */
#define UI_COL_TAB_FG     UI_COL_TEXT_MID /* 未激活 tab 字（tab 容器+标签同色） */
#define UI_COL_TAB_ACT_BG UI_COL_PRIMARY  /* 激活 tab 底 */
#define UI_COL_TAB_ACT_FG UI_COL_BTN_TEXT /* 激活 tab 字（tab 容器+标签同色） */

/* 键盘键域三色（M3.4 总审收编：ui_kbd 独立视觉体系——键帽配色是键盘自有
 * 层级（键域比页面深一档/功能键比普通键亮一档），不映射页面语义令牌，
 * 原字面量原样收编成域宏防散值；键帽 40px（r10 起）已达到 UI_TOUCH_MIN，
 * 不再是触控豁免项，见 UI_TOUCH_MIN 注释） */
#define UI_COL_KBD_BG     0x0d1420 /* 键盘容器底：比 UI_COL_BG 更深一档（下沉感） */
#define UI_COL_KBD_KEY    0x2a3546 /* 普通键帽底 */
#define UI_COL_KBD_KEY_FN 0x3a4a63 /* 功能键帽底（DEL/SHIFT/ABC·123/收起） */

/* ---------------- 间距与形状 ---------------- */

/* 页面统一用这一组值：左右留白 12，同组控件间距 8，区块之间 12。不要再在各页
 * 各写一套 6/8/10/12。 */
#define UI_PAD_PAGE      12   /* 页边距（状态栏/页面左右留白基准） */
#define UI_PAD_BLOCK     12   /* 区块间垂直间距 */
#define UI_GAP           8    /* 同组控件之间的间距 */
#define UI_RADIUS        8    /* 通用圆角（按钮/输入框/列表条/卡片；5/4/6 等散值并入） */
#define UI_RADIUS_MODAL  8    /* 弹窗面板圆角 */
#define UI_ROW_H         34   /* 列表行高（备忘/文件/会话类列表统一；触控豁免值） */

/* 应用格子（启动器 3 列）：宽 = (320 - 2*页边距 - 2*列距) / 3 = 92 */
#define UI_CELL_W        92
#define UI_CELL_H        88
#define UI_CELL_GAP      10

/* ---------------- 触控目标 ----------------
 * 交互目标（按钮/格子/可点行）最小 40x40；键盘键帽（r10 起为 40px，已达
 * 标准，不再是例外）；列表行（UI_ROW_H 34px，行宽通常全宽）为已批准例外。
 * 波 2 逐页清点 <40 的点击对象时按此口径整改（加内边距/扩热区），本头
 * 只立标准不强制。 */
#define UI_TOUCH_MIN     40

/* ---------------- 弹窗规范（黑 60% 遮罩 + 300px 面板 + 标准按钮） ----------------
 * 遮罩透明度 60%（0~255 计 153）：不引 LVGL 头，取 LV_OPA_60 的数值。
 * 面板宽 300（页宽 320 - 2*10）；"确定"主色 / "取消"禁用灰，按钮
 * 72x40 起（触控达标）。波 2 改造各页弹窗时引用，本波不动存量弹窗。 */
#define UI_COL_MODAL_SCRIM   0x000000 /* 遮罩色：黑（M3.4 总审收编 settings 危险确认
                                       * scrim 字面量；遮罩浓度见下行 OPA） */
#define UI_MODAL_SCRIM_OPA   153  /* 黑 60% 遮罩（= LV_OPA_60） */
#define UI_MODAL_PANEL_W     300
#define UI_MODAL_BTN_W       72
#define UI_MODAL_BTN_H       40
#define UI_COL_MODAL_CANCEL  UI_COL_DISABLED /* 取消按钮底 = 禁用灰 */

/* ---------------- 文案规范（写给波 2，无代码约束） ----------------
 * 1) 冒号一律全角"："（现状"认证:密码"等半角混用，波 2 顺手统一；
 *    注意 lv_font_cjk_16 字表含全角冒号，半角改全角前先查字形）；
 * 2) 分隔符用"·"（字表已含，如"A·B"），不用"/"以外的花式符号；
 * 3) 错误提示 = 原因 + 下一步，如"保存失败：存储写入出错，请重试"；
 *    禁止只报错误码或只说"失败"；
 * 4) 新增任何中文文案前，必须先对照 lv_font_cjk_16 字表核对字形
 *    （方法：grep lv_font_cjk_16.c 头部 --symbols 参数，逐字确认，
 *    同 wip_weather SELF_REVIEW §7 的做法）。
 */

#endif /* __UI_THEME_H__ */
