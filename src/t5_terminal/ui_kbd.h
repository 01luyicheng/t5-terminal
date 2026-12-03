/**
 * @file ui_kbd.h
 * @brief 自绘软键盘：5 行 x 3 布局（小写 / 大写 / 符号）
 */

#ifndef __UI_KBD_H__
#define __UI_KBD_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UI_KBD_KEY_CHAR = 0, /* ch 为单字符字符串 */
    UI_KBD_KEY_SHIFT,
    UI_KBD_KEY_SYMBOLS,
    UI_KBD_KEY_LETTERS,
    UI_KBD_KEY_DEL,
    UI_KBD_KEY_SPACE,
    UI_KBD_KEY_ENTER,
    UI_KBD_KEY_HIDE,
} UI_KBD_KEY_T;

/* 原始回调：按键已映射为字节（ENTER->'\r'，DEL->0x7F，SPACE->' '，其余为字符本身） */
typedef void (*UI_KBD_RAW_CB)(uint8_t ch);

void ui_kbd_create(void);
void ui_kbd_show(void);
void ui_kbd_hide(void);
bool ui_kbd_is_visible(void);

/* 绑定目标文本框并显示键盘；ta 为 NULL 时视为解绑（直接返回，
 * 不再回退任何页面文本框——悬垂防御，审查一般项 3 的文档更正） */
void ui_kbd_bind(lv_obj_t *ta);
lv_obj_t *ui_kbd_active_ta(void);

/**
 * @brief 解绑并隐藏键盘：清 textarea 绑定（s_ta=NULL）、raw 回调与其属主
 *
 * M1 无调用点（页面切换的键盘显隐逻辑保持原样）；M2 按需应用退出时调用，
 * 防止输入框/回调悬垂到已销毁对象。
 */
void ui_kbd_unbind(void);

/**
 * @brief 切换原始回调模式
 * @param cb 非 NULL 时按键只回调、不写 textarea；传 NULL 恢复 textarea 模式
 */
void ui_kbd_set_raw_cb(UI_KBD_RAW_CB cb);

/**
 * @brief 记录 raw 回调的归属页面容器（按需应用防悬垂用）
 *
 * 按需应用 on_show 里 set_raw_cb 后以自身 page 容器调用本接口；
 * on_hide 里传 NULL 清除。RESIDENT 页（TERM/VNC）不必调用——它们不销毁。
 */
void ui_kbd_raw_cb_set_owner(lv_obj_t *page);

/**
 * @brief 查询 raw 回调是否归属于指定页面容器（销毁路径的清理判定）
 */
bool ui_kbd_raw_owner_in(const lv_obj_t *page);

/* 执行一次按键动作（自测也走这里） */
void ui_kbd_action(UI_KBD_KEY_T key, const char *ch);

/* ---------- 云输入法（IME）拼音流模式（G3，默认关闭，页面显式开启） ----------
 * 仅在小写字母态（s_mode==0）生效；大写/符号态按原行为。
 * 降级：IME 失败 1 次（1.5s 超时/token 错/网关不可达）→ 本会话自动直通英文；
 * 恢复由下次 gw_available() 成功或用户重新开启 IME 触发。
 * 线程：全部接口在 LVGL 线程调用（创建/开启在页面 on_show，关闭在 on_hide）。 */

/** 开启 IME 拼音流模式（页面显式调用，默认关闭） */
void ui_kbd_ime_enable(void);
/** 关闭 IME 拼音流模式（页面 on_hide 调用，清缓冲/候选/定时器） */
void ui_kbd_ime_disable(void);
/** 查询 IME 模式是否开启 */
bool ui_kbd_ime_is_enabled(void);
/** 候选词点击回调（由 ui_ime 候选按钮触发，idx 为候选序号 0..8） */
void ui_ime_cand_pick(int idx);

/** IME 轮询：检查 gw_status 快照，有候选则刷新候选栏（由页面 timer 调用） */
void ui_kbd_ime_poll(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_KBD_H__ */
