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

/* ---------- 云输入法（IME）拼音流模式（G3） ----------
 * 键盘层统一管理：ui_kbd_show()/200ms 轮询按“中文输入开关(KV ime_cn) +
 * gw_available() + 当前目标非密码框”决定是否激活，页面无需各自调用 enable。
 * 仅在小写字母态（s_mode==0）生效；密码框/大写/符号态按原行为直通英文。
 * 失败分两类：429/超时/网络 → 1s 起翻倍退避（上限 8s）后恢复；401/404 等
 * 明确不可用 → 英文直通 + 状态行提示一次。
 * 线程：全部接口在 LVGL 线程调用。 */

/** 开启 IME 拼音流模式（键盘层用；会清除退避/fatal 并重置缓冲） */
void ui_kbd_ime_enable(void);
/** 关闭 IME 拼音流模式（清缓冲/候选/定时器，键盘恢复 216 高） */
void ui_kbd_ime_disable(void);
/** 查询 IME 模式是否开启 */
bool ui_kbd_ime_is_enabled(void);
/** 候选词点击回调（由 ui_ime 候选按钮触发，idx 为候选序号 0..8） */
void ui_ime_cand_pick(int idx);
/** 候选栏“下页”点击：请求 page+1（当前拼音且 more 时由 ui_ime 调用） */
void ui_kbd_ime_next_page(void);

/** IME 轮询：200ms 定时器调用，同步激活态并检查 gw_status 快照 */
void ui_kbd_ime_poll(void);

/* ---------- 键盘几何查询（页面让位用；IME 激活与否动态） ---------- */
/** 当前键盘总高：216（无候选栏）或 248（IME 激活含 32px 候选栏） */
int ui_kbd_height(void);
/** 当前键盘顶绝对 y：264 或 232（480 - ui_kbd_height） */
int ui_kbd_top_y(void);
/** 候选栏是否激活（IME 模式开） */
bool ui_kbd_ime_bar_active(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_KBD_H__ */
