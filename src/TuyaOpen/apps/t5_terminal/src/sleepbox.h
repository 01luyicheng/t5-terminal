/**
 * @file sleepbox.h
 * @brief 床头睡眠盒数据层：程序合成白噪音（长时流式送播）+ 渐亮闹钟 + 睡前模式
 *
 * 线程模型（为什么是常驻线程而不是 lv_timer，与 kitchen.c 的取舍相反）：
 * - 白噪音是 4s 一块的循环流式送播：一块播完（audio_app 回 READY）到下一块
 *   送入的间隙 = 送播方感知延迟。常驻线程 100ms 一拍，间隙 ≈ 100~200ms，
 *   配合块头尾 24ms 淡入淡出听感连续；lv_timer 受 320x480 全屏渲染长帧拖累
 *   （一帧最坏 33ms+），间隙抖动明显，雨声会有"一喘一喘"的呼吸感。
 * - 渐亮闹钟的 1Hz 背光步进、睡前模式倒计时都要在息屏期间照常推进；
 *   线程与 LVGL 渲染无关，息屏后照跑。
 * - 线程铁律同 pomo.c：while(1) 永不 return（本 SDK 线程返回即僵尸），
 *   UI 只置 volatile 请求标志，状态用锁内快照（sleepbox_status）读。
 *
 * 音频通道：零句柄、零线程独占，全部经 audio_app_play_extern() 复用 audio_app
 * 的播放状态机（pomo/voice_memo 确立的基建，见 INTEGRATION.md 权威清单）。
 * 与录音/备忘录/番茄钟铃/厨房铃的互斥 = 提交前守卫（audio_app_rec_pending
 * 假设 API + PLAYING 拒绝），被占就本拍放弃、下一拍重试，绝不抢占。
 */

#ifndef __SLEEPBOX_H__
#define __SLEEPBOX_H__

#include "tal_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 白噪音 ---------- */

typedef enum {
    SLP_NOISE_RAIN = 0, /* 雨声：低通白噪底 + 随机雨滴脉冲 */
    SLP_NOISE_FAN,      /* 风扇声：带通噪声 + 叶片幅度调制 */
    SLP_NOISE_TYPE_N
} SLP_NOISE_TYPE_E;

/* 三档音量（软件缩放 PCM，提交前按档位增益重采样钳制） */
#define SLP_VOL_LEVELS 3

/* ---------- 状态 ---------- */

typedef enum {
    SLP_ST_IDLE = 0,      /* 无会话（闹钟仍可在后台使能） */
    SLP_ST_SLEEP,         /* 睡前模式：白噪音 + 倒计时 + 已请求息屏 */
    SLP_ST_ALARM_RAMP,    /* 渐亮期：闹钟前 10 分钟，背光 1Hz 阶梯爬升 */
    SLP_ST_ALARM_RING,    /* 响铃期：等任意触摸停止 */
} SLP_ST_E;

/* UI 快照（sleepbox_status() 锁内拷贝，不含指针） */
typedef struct {
    SLP_ST_E st;
    bool noise_on;            /* 白噪音正在流式送播 */
    bool noise_blocked;       /* 音频被录音/回放占用，噪音暂停等待中 */
    SLP_NOISE_TYPE_E noise_type;
    uint8_t vol;              /* 音量档 0..2 */
    uint32_t sleep_remain_s;  /* 睡前模式剩余秒（SLP_ST_SLEEP 有效） */
    bool alarm_en;            /* 闹钟使能（跨重启 tal_kv 持久化） */
    uint8_t alarm_h;          /* 闹钟时 0..23 */
    uint8_t alarm_m;          /* 闹钟分 0..59 */
    bool time_ok;             /* 系统时间已同步（未同步闹钟不生效） */
    uint32_t alarm_in_s;      /* 距响铃秒数（RAMP 中 <=600；未使能/未同步为 0） */
    bool snooze;              /* 贪睡渐亮中（响铃按"再睡"后重进的 RAMP，alarm_in_s=贪睡余秒） */
    bool sess_valid;          /* 最近一次睡前会话时长有效（停点结算过才 true） */
    uint32_t sess_min;        /* 睡前会话时长（分钟：白噪音起点到停点；诚实口径，
                               * 是"白噪音开了多久"不是生理睡眠——显示文案须照实） */
} SLP_STATUS_T;

/**
 * @brief 初始化：读 KV 配置、合成闹钟铃 PCM、分配噪音 chunk 缓冲、启动常驻
 *        线程、注册息屏豁免（幂等；在 LVGL 线程调用，ui_sleep_create 里调）
 * @return OPRT_OK 成功；线程/内存失败返回错误码（UI 仍可显示，噪音/闹钟不可用）
 */
int sleepbox_init(void);

/**
 * @brief 显式停白噪音（停止钩子；页面销毁**不得**调用——声音属数据层）
 *
 * 整改 P1-1（复查 36）：ui_sleep_destroy 曾调用本接口，导致离开睡眠页白噪音
 * 立刻停、睡前倒计时却继续走。现在页面拆解只回收 UI，白噪音跨页续播；停止
 * 只由三个显式停点触发：用户点"白噪音 关"/"结束"（sleepbox_noise_stop /
 * sleepbox_sleep_end）、睡前倒计时自然到点、闹钟到点（__goto_ring 抢占）——
 * 均经线程侧 __noise_halt() → arb_release(ARB_SRC_NOISE) 精确释放本声源。
 * 本接口保留为"整体卸载/自检"的显式停止钩子，当前 UI 无调用点。
 *
 * 实现只置 s_req_noise_stop 请求标志，线程下一拍消化（PLAYING 才 stop_play，
 * 不跨线程直碰 audio_app）。
 * 噪音 chunk 128KB **不 free**（审查修复，文档与实际一致）：线程铁律永不
 * 退出，chunk 生命周期归属本模块（进程级）——跨线程 free 常驻线程在用的
 * 缓冲正是竞态源，收益（128KB / 空闲 5.86MB）不抵风险；init 分配失败则
 * 永久无噪音（日志已打），不存在"free 后再 malloc"的窗口。闹钟铃 32KB
 * 同理常驻（闹钟是"无人值守"功能，页面销毁后必须还能响）。真要整体卸载
 * 须先加线程退出标志 + 等待再 free，v1 不做（INTEGRATION §4.3）。
 */
void sleepbox_deinit_audio(void);

/* ---------- 白噪音（LVGL 线程调用，只置请求标志） ---------- */

/** 开始白噪音（不进睡前模式、不熄屏）；音频被占用时置 noise_blocked 慢慢重试 */
void sleepbox_noise_start(SLP_NOISE_TYPE_E type);
void sleepbox_noise_stop(void);
void sleepbox_set_noise_type(SLP_NOISE_TYPE_E type);
void sleepbox_set_vol(uint8_t level); /* 0..2，越界忽略；下一块生效（<=4s） */

/* ---------- 短音优先（wave3b 真机修复 §1/§5） ---------- */

/**
 * @brief 白噪音是否正在音频通道上出声（s_noise_out 且 PLAYING）
 *
 * kitchen/pomo 铃与备忘录回放提交前的"让路 or 抢停"判据：PLAYING 的
 * 若是 sleepbox 的 4s 噪音块（占空比 ~97% 的无缝续播），被动让路 =
 * 铃永远抢不上，调用方应先 sleepbox_noise_yield() + audio_app_stop_play()
 * 再提交自己的铃；PLAYING 若是别人的播放（备忘录/媒体），照旧让路。
 */
bool sleepbox_noise_playing(void);

/**
 * @brief 外部让路：白噪音停止且本次会话不再自动续播（铃优先于背景声）
 *
 * 与 sleepbox_noise_stop 的差别：只置"断续播"请求标志（线程下一拍消化，
 * 置 s_noise_wanted=false），**不调 audio_app_stop_play**——调用方已同步
 * stop_play 并紧接着提交铃/回放，线程侧再 stop 会掐掉刚提交的短音。
 * 噪音块间隙插队的铃也覆盖：提交短音前无条件调用本接口即可（未开噪音
 * 时空操作），铃播完后噪音不自动恢复。LVGL/工作线程均可调用。
 */
void sleepbox_noise_yield(void);

/* ---------- 睡前模式 ---------- */

/**
 * @brief 一键开始睡眠：白噪音 + 倒计时 minutes 分钟 + 请求 ui_power 手动息屏
 *
 * 到点自动停噪音并保持息屏（request_off），触摸唤醒走系统正常逻辑；
 * 睡前模式中若闹钟到点，闹钟优先（停噪音、响铃）。
 */
void sleepbox_sleep_start(uint32_t minutes); /* 30/60/90，越界按 30 */
/** 触摸唤醒后"继续睡"：保持剩余时间不变，重新息屏 */
void sleepbox_sleep_continue(void);
/** 结束睡前模式：停噪音，回 IDLE（屏幕亮度交还 ui_power 状态机） */
void sleepbox_sleep_end(void);

/* ---------- 闹钟 ---------- */

/**
 * @brief 设置闹钟并持久化（tal_kv：slp_alarm_en/h/m，跨重启保留）
 * @param h  0..23，越界按 0
 * @param m  0..59，越界按 0
 * @param en true=开启（开启才参与调度）
 */
void sleepbox_set_alarm(uint8_t h, uint8_t m, bool en);

/** 任意触摸停止响铃：停铃、回 IDLE（渐亮结束，亮度交还状态机） */
void sleepbox_alarm_stop(void);

/**
 * @brief 贪睡（床头闭环）：停当前铃声，5 分钟后重新渐亮+响铃
 *
 * 仅 RING 态受理（其余时刻置标志无效）；次数不限，贪睡中到点照常响铃，
 * 届时可再贪睡或停止。实现 = 从 RING 退出重进 RAMP：响铃目标临时改写为
 * now+300s（diff 回 300 内走既有渐亮入口），亮度从 0 重新爬；白噪音不再
 * 自动恢复（保持安静到下次渐亮）。LVGL 线程调用，只置请求标志。
 */
void sleepbox_alarm_snooze(void);

/* ---------- 查询 ---------- */

/** UI 500ms timer 取快照；false=参数错误或未 init */
bool sleepbox_status(SLP_STATUS_T *out);

/** 息屏豁免回调（ui_power_exempt_register 用，wave2b 注册表 API）：
 *  响铃期返回 true（active 豁免：tick __wake 拉满亮度、挡 DIM/OFF——响铃
 *  必须叫醒人），其余 false */
bool sleepbox_power_busy(void);

/** 息屏 hold 豁免回调（ui_power_exempt_register_hold 用，wave3b 扩展）：
 *  渐亮期返回 true（hold：tick 只冻结空闲计时，不 __wake 不写亮度，亮度
 *  控制权在渐亮步进——否则豁免分支每拍 __wake 直拉 100%，渐亮被击穿），
 *  其余 false */
bool sleepbox_power_hold(void);

/**
 * @brief 响铃待停止只读查询（sleepbox.c 的 RING 态判定直读枚举，锁外单值
 *        读——读侧只见旧态/新态二值，无撕裂）：
 *        - ui_app.c 1s 心跳可选钩子用：任何页面自动弹回睡眠页；
 *        - soak_app_tick 轮切让路也用（v0.12 审查一般项）：响铃期 soak 切页
 *          会被心跳拽回、每秒拉锯抖动，RING 期跳过本轮轮切。
 *        审查报告曾建议另名 sleepbox_ring_active()，与本接口判定同一 RING
 *        态，复用既有接口、不新增重复 API（T5_SOAK_ENABLE=0 时 soak 为空
 *        实现不引用本符号，sleepbox.c 始终编译，两形态链接均成立）。
 */
bool sleepbox_alarm_ring_active(void);

#ifdef __cplusplus
}
#endif

#endif /* __SLEEPBOX_H__ */
