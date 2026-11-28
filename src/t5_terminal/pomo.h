/**
 * @file pomo.h
 * @brief 番茄钟专注盒核心逻辑：25 分钟专注 / 5 分钟休息 / 4 轮长休 15 分钟
 *
 * 形态依据（FINAL_FORM.md）：无电池 USB 常亮 = 桌面专用专注设备，按键即开始；
 * 结束铃声"响到有人来按为止"。状态机跑在常驻工作线程，UI 只读快照。
 */

#ifndef __POMO_H__
#define __POMO_H__

#include "tal_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 节奏参数（分钟），v1 固定值，后续要做"可配置"再入 KV */
#define POMO_FOCUS_MIN   25
#define POMO_BREAK_MIN   5
#define POMO_LBREAK_MIN  15
#define POMO_ROUNDS      4   /* 每完成 4 轮进长休 */

#define POMO_STATS_PATH "/sdcard/t5_term/pomo_stats.json"

typedef enum {
    POMO_ST_IDLE = 0, /* 未开始 / 已结束 */
    POMO_ST_RUN,      /* 倒计时中（专注或休息） */
    POMO_ST_RING,     /* 阶段到点，响铃等确认；下一段已在背后就绪 */
} POMO_ST_E;

typedef enum {
    POMO_PHASE_FOCUS = 0,
    POMO_PHASE_BREAK,
    POMO_PHASE_LBREAK,
} POMO_PHASE_E;

/* UI 快照：pomo_status() 整体拷贝返回，不含指针 */
typedef struct {
    POMO_ST_E st;
    POMO_PHASE_E phase;
    uint8_t round;         /* 本周期已完成的专注轮数 0..4 */
    bool paused;
    uint32_t remain_s;     /* 当前段剩余秒 */
    uint32_t total_s;      /* 当前段总秒 */
    uint32_t today_ok;     /* 当日完成轮数 */
    uint32_t today_fail;   /* 当日放弃次数 */
    uint32_t week_ok;      /* 最近 7 天完成轮数合计 */
    bool stats_dirty;      /* 建议7：统计写盘失败未落盘（UI 状态行提示） */
    uint32_t bars[7];      /* 最近 7 天完成轮数，旧 -> 新，空天为 0 */
    char bars_lbl[7][6];   /* 柱标签 MMDD；时间未同步时为 boot 天序号，空天为 "" */
} POMO_STATUS_T;

/**
 * @brief 初始化：读统计 JSON、合成铃声 PCM、启动常驻线程（幂等）
 * @return OPRT_OK 成功；铃声内存分配失败不算致命（降级为静音+闪烁提示）
 */
int pomo_init(void);

/* 用户动作（LVGL 线程调用，只置请求标志，由工作线程落地） */
void pomo_start(void);        /* IDLE -> 开始一轮专注 */
void pomo_pause_resume(void); /* 运行中暂停/继续；RING 态无效 */
void pomo_giveup(void);       /* 放弃：专注中记 fail，回 IDLE */
void pomo_ack(void);          /* 铃声确认：停铃、进入/开始下一段 */

/**
 * 建议5：统计静默开关（自测探针专用）。置 true 后所有记账与写盘被跳过，
 * 探针（INTEGRATION §7）跑完真实统计数据不变；探针结束务必置回 false。
 * 只在 LVGL/自测线程调用，探针期间番茄钟不会有真实用户动作（v1 形态）。
 */
void pomo_stats_mute(bool mute);

/* UI 定时器里取快照 */
bool pomo_status(POMO_STATUS_T *out);

/* 息屏豁免查询（ui_power.c __exempt_active 集成点）：非 IDLE 都保持常亮 */
bool pomo_hold_screen(void);

/* 是否有会话在跑（含响铃待确认），供切页/自测参考 */
bool pomo_busy(void);

#ifdef __cplusplus
}
#endif

#endif /* __POMO_H__ */
