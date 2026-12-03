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

/* ---------------- 动态息屏豁免注册表（v0.10：wip_wave2b §3 权威版） ----------------
 * fn 返回 true 表示"当前业务占用中"，ui_power_tick 把空闲计时清零（同
 * 录音/VNC 的 __exempt_active 既有豁免，命中即保持 AWAKE 100% 亮度）。
 * fn 必须轻量、非阻塞、幂等（每秒被 tick 调一次）。
 * 只允许在 LVGL 线程（或持 lv_vendor_disp_lock 的互斥上下文，如开机建页/
 * 自测 P8）调用 register/unregister；tick 遍历在 LVGL 线程，同锁互斥，无锁。
 * 惯用式样是"常驻注册 + 回调分态"（如番茄钟的 pomo_hold_screen 仅非 IDLE
 * 返回 true），而非动态注册/注销。 */
typedef bool (*ui_power_exempt_fn_t)(void);

/* @return 0 成功；-1 参数错/表满/已注册 */
int ui_power_exempt_register(ui_power_exempt_fn_t fn);
/* @return 0 成功；-1 未注册 */
int ui_power_exempt_unregister(ui_power_exempt_fn_t fn);

/* ---------------- hold 型豁免（v0.12 wave3b INTEGRATION §3.1 扩展） ----------------
 * fn 为 true 期间 ui_power_tick 只清空闲计时并跳过 DIM/OFF 推进，**不 __wake、
 * 不写亮度**（亮度控制权在注册者，如睡眠盒渐亮闹钟的 1Hz 步进）——共用 active
 * 注册表时豁免分支每拍 __wake 直拉 100%，渐亮会被击穿。
 * 独立第二张表（与 active 表容量相同、同线程约束：仅 LVGL 线程或持
 * lv_vendor_disp_lock 的互斥上下文调用 register/unregister；tick 遍历无锁）。
 * 优先级语义：hold 命中 → 完全冻结（tick 在 __wake 之前 return）；仅 active
 * 命中 → 现状行为（__wake 拉满）；都未命中 → 正常 DIM/OFF 推进。 */
/* @return 0 成功；-1 参数错/表满/已注册 */
int ui_power_exempt_register_hold(ui_power_exempt_fn_t fn);
/* @return 0 成功；-1 未注册 */
int ui_power_exempt_unregister_hold(ui_power_exempt_fn_t fn);

/* 手动息屏（睡眠盒睡前模式开始/到点自动停用）：立即 OFF 并保持，触摸/按键
 * 正常唤醒。线程规矩：设计上允许从睡眠盒工作线程调用（1Hz 沿触发），与
 * ui_power 1s tick 并发写 s_state/PWM 的窗口毫秒级、下一拍收敛（无锁，
 * wave3b INTEGRATION §3 / SELF_REVIEW §6） */
void ui_power_request_off(void);

/* 外部亮度步进（闹钟渐亮 1Hz 用）：直写亮度并同步 s_bright 缓存；不改状态机
 * state，state 的推进由 hold 豁免挡住。线程规矩同 ui_power_request_off */
void ui_power_set_bright_ext(uint8_t v);

/* 状态机当前态对应的名义亮度：AWAKE=100 / DIM=15 / OFF=0。
 * hold 豁免退出时注册者用它把亮度交还状态机（读缓存，线程安全） */
uint8_t ui_power_state_bright(void);

UI_POWER_STATE_E ui_power_state(void);
uint8_t ui_power_brightness(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_POWER_H__ */
