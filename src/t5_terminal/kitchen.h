/**
 * @file kitchen.h
 * @brief 厨房多路计时器数据层：3 路并行命名计时 + 响铃排队 + 常用时长记忆
 *
 * 线程模型（与 sleepbox.c 相反，这里刻意不用线程）：
 * - 厨房计时只要秒级精度，响铃是"3 声/组、5s 间隔"的慢节奏，LVGL 1s 定时器
 *   完全够用；kitchen 全模块（tick + UI 事件回调）都在 LVGL 线程，零锁。
 * - 计时状态与响铃都在本文件的数据层，页面只是显示（UI timer 250ms 拉快照）
 *   ——页面切走/销毁计时照走（kitchen_init 的模块级 lv_timer 不属于页面，
 *   ui_kitchen_destroy 不删它，这是"做饭去了计时不能停"的关键）。
 * - 跨分钟/小时正确性：每路记到点时刻 end_ms（毫秒时间戳），剩余 =
 *   ceil((end_ms-now)/1000)，不用"每秒减一"累加，timer 抖动不会漂移。
 *
 * 与番茄钟（pomo.c）的关系：各自独立状态机、互不知晓；共享的只有响铃基建
 * （audio_app_play_extern + audio_app 状态机守卫）。两铃同时想响时在 audio
 * 层天然互斥（一方 PLAYING 另一方本拍放弃、下拍重试），详见 SELF_REVIEW §排队。
 */

#ifndef __KITCHEN_H__
#define __KITCHEN_H__

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define KTC_TIMER_MAX 3  /* 并行路数（320 宽 3 列布局定死） */
#define KTC_NAME_MAX  16 /* 名字字节上限：UTF-8 5 汉字（15B）+ NUL（安全截断）；
                          * 与 ui_kitchen textarea 5 汉字上限一致（审查修复统一） */
#define KTC_RECENT_N  3  /* 每路常用时长记忆条数 */

#define KTC_MAX_MIN   99 /* 设定上限（MM:SS 两位分钟显示的边界） */

typedef enum {
    KTC_ST_IDLE = 0,
    KTC_ST_RUN,  /* 倒计时中 */
    KTC_ST_RING, /* 到点：闪红 + 响铃，等"知道了" */
} KTC_ST_E;

/* UI 快照（kitchen_status() 拷贝返回，不含指针） */
typedef struct {
    KTC_ST_E st;
    uint32_t set_s;    /* 设定总秒（IDLE 态显示设定值） */
    uint32_t remain_s; /* 剩余秒（RUN 有效；RING 恒 0） */
    char name[KTC_NAME_MAX]; /* 空 = 未命名 */
} KTC_TIMER_T;

/**
 * @brief 初始化（幂等，LVGL 线程调用；ui_kitchen_create 里调）：
 *        读 KV 常用时长、合成铃 PCM、建模块级 1s lv_timer
 */
void kitchen_init(void);

/**
 * @brief 卸载模块级 timer 与铃缓冲（幂等，再次 kitchen_init 可完整重建：
 *        KV 记忆重载、铃重合成）。两个调用点：
 *        - 整体卸载（v1 无独立调用点）；
 *        - ui_kitchen_destroy 在**无活动计时/响铃**时回收（有活动会话则
 *          timer 按"模块级跨页 timer 豁免"条款残留，INTEGRATION §4.3——
 *          残留前提是回调零 LVGL 访问，__tick_cb 只碰数据层）
 */
void kitchen_deinit(void);

/**
 * @brief 某路常用时长（最近 KTC_RECENT_N 次分钟值，新的在前；跨重启 KV 记忆）
 * @param out   UI 分配数组
 * @param out_n 实际条数 0..3
 * @return 0 成功；<0 参数错
 */
int kitchen_recent(int idx, uint32_t out[KTC_RECENT_N], int *out_n);

/**
 * @brief 启动一路计时（IDLE 才有效；时长记入该路常用记忆并落 KV）
 * @param minutes 1..99，越界钳制
 * @param name    可 NULL/空串（未命名）
 */
void kitchen_start(int idx, uint32_t minutes, const char *name);

/** 取消一路（RUN/RING 有效；UI 侧已做二次确认，这里直接执行） */
void kitchen_cancel(int idx);

/** 该路"知道了"：停止该路铃并出队；若它是当前响铃头，下一路立即开始响 */
void kitchen_ack(int idx);

/** 快照：3 路整体拷贝 */
bool kitchen_status(KTC_TIMER_T out[KTC_TIMER_MAX]);

/** RING 路数（0..3），供页面/自测探针 */
int kitchen_ring_count(void);

/** 是否有计时或响铃（切页/自测参考） */
bool kitchen_busy(void);

/** 常用时长记账静默（v0.12：自测探针 P9d 专用，pomo_stats_mute 同款）：
 *  true 期间 kitchen_start 不记账不写 KV（ktc_h0..2），探针跑计时零污染；
 *  探针结束务必置 false（真实计时正常记账） */
void kitchen_stats_mute(bool mute);

#ifdef __cplusplus
}
#endif

#endif /* __KITCHEN_H__ */
