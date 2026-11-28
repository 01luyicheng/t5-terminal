/**
 * @file ui_power.h
 * @brief 息屏与背光管理：无操作 N 分钟变暗，再 N 分钟关背光
 *
 * 默认 N=5 分钟（KV `idle_min`，取值 0/1/3/5/10/30，0=关闭）。
 * 录音中 / VNC 会话中默认豁免，可用 KV `pwr_exempt` 关闭豁免。
 */
#ifndef __UI_POWER_H__
#define __UI_POWER_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UI_POWER_BRIGHT_FULL 100
#define UI_POWER_BRIGHT_DIM  15

typedef enum {
    UI_POWER_AWAKE = 0,
    UI_POWER_DIM,
    UI_POWER_OFF
} UI_POWER_STATE_E;

/**
 * @brief 初始化息屏模块：读 KV、注册物理键、建立状态
 *
 * 必须在 LVGL 显示创建之后、UI 主线程内调用。
 */
void ui_power_init(void);

/**
 * @brief 用户活动（触摸/软键盘）：立即恢复亮度并重置计时
 *
 * 只允许在 LVGL 线程（事件回调）中调用。
 */
void ui_power_activity(void);

/**
 * @brief 物理按键活动：线程安全，仅置位，由 1 s 定时器落地
 */
void ui_power_key_activity(void);

/**
 * @brief 1 s 心跳：推进状态机、处理抑制、周期日志
 */
void ui_power_tick(void);

uint32_t ui_power_idle_min(void);
void ui_power_set_idle_min(uint32_t minutes);

/**
 * @brief 页面级息屏覆盖（秒）：进页面时设置，离开传 0 恢复用户设置；不写 KV
 *
 * 与 ui_power_set_idle_min 的区别：本接口只改内存、不动 KV `idle_min`，
 * 页面停留期间复位/断电也不会污染用户的息屏配置。
 * 覆盖生效期间无视全局 idle_min（含 0=关闭）——覆盖时长由页面自行决定
 * （M2 时钟页桌面化：覆盖 60s，停留 1 分钟息屏）。
 * 重复调用以最后一次为准；0 立即恢复用户设置。
 */
void ui_power_set_page_idle_override(uint32_t seconds);

bool ui_power_exempt_enabled(void);
void ui_power_set_exempt_enabled(bool on);

UI_POWER_STATE_E ui_power_state(void);
uint8_t ui_power_brightness(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_POWER_H__ */
