/**
 * @file ui_notify.h
 * @brief 全局提示层：跨页事件区 + 响铃类事件亮屏弹回（UI 打磨波 1 基建）
 *
 * 解决的痛点（UX 审查"全局事件层缺失"，痛感 5 分）：
 *   厨房计时到点人不在厨房页 → 黑屏响铃 4 步才能止铃；番茄钟跨页失踪；
 *   睡眠盒闹钟只有旧版 sleepbox 专用钩子（v0.12 心跳硬编码）。
 * 本模块提供统一入口：业务方 post 事件，状态栏右侧事件区显示最近一条，
 * 响铃/闹钟类事件由 1s 心跳（LVGL 线程）自动亮屏并弹回对应应用页。
 *
 * 线程模型（模式对齐 weather_client/vnc_client 的"写侧代数号 + 读侧快照"）：
 *   - ui_notify_post()：任意线程可调（本波三个接入点分别跑在 LVGL 线程
 *     [kitchen lv_timer]、pomo 工作线程、sleepbox 工作线程）；锁内写队列 +
 *     代数号 +1，不做任何 LVGL 调用。
 *   - ui_notify_tick()：只允许 LVGL 线程（__ui_1s_cb）调用；对比代数号
 *     消费新事件 → 显示；RING/ALARM 类再触发 ui_power_activity()（亮屏，
 *     仅 LVGL 线程合法）与 ui_app_launch()（弹回，ensure_built 也在本线程）。
 *   - 互斥：MUTEX_HANDLE（tal_api），ui_notify_ui_create（开机 ui_app_create
 *     内、LVGL 线程）创建——三个接入点全部发生在对应页面 create 之后，即
 *     必然晚于 ui_app_create，锁先于所有 post 存在；post 侧锁为 NULL 时
 *     丢弃事件（防御，正常不触发）。
 *
 * 防重入：post 只在状态翻转沿调用（如 kitchen lane 置 KTC_ST_RING 的一瞬），
 * RING 持续期间禁止每拍 post；同类事件在队列内覆盖旧文本（防抖），
 * 队列满丢最旧。事件显示 10s 后自动淡出，期间新事件覆盖显示。
 */

#ifndef __UI_NOTIFY_H__
#define __UI_NOTIFY_H__

#include <stdint.h>

#include "lvgl.h" /* lv_obj_t（事件区挂状态栏；项目头文件同款，见 ui_app.h） */

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 事件类型 ---------------- */

typedef enum {
    UI_NOTIFY_RING = 0,  /* 倒计时到点（厨房计时/番茄钟段完成）：亮屏 + 弹回 */
    UI_NOTIFY_ALARM,     /* 闹钟类（睡眠盒）：亮屏 + 弹回（语义同 RING，
                          * 独立枚举便于波 2 区分来源/文案） */
    UI_NOTIFY_DONE,      /* 完成类（下载完成等，波 2 接入）：只显示事件区 */
    UI_NOTIFY_ERROR,     /* 错误类：只显示事件区 */
    UI_NOTIFY_INFO,      /* 一般提示：只显示事件区 */
    /* v0.13 ECS 服务网关事件：事件区短提示 + arg 携带 gw_result_t 类别，
     * 供订阅页（备忘录/键盘）判断该消费哪类结果并取快照（数据经 gw_*_snapshot
     * 取，事件只传 id/整型，防悬垂）。app_id 恒 -1（网关事件不弹回页面）。 */
    UI_NOTIFY_GW_DONE,   /* 网关任务完成：arg=gw_result_t */
    UI_NOTIFY_GW_ERROR,  /* 网关任务失败：arg=err_code */
} ui_notify_type_t;

/* 事件文本上限（字节，UTF-8）：事件区可视宽 68px ≈ 4 个 16px 汉字，
 * 超长由 DOT 截断；此处给足余量供较长短文案（如“云端输入法不可用，请检查
 * 服务网关” 48B）完整存入，避免 snprintf 在 UTF-8 字符中间截断产生坏码 */
#define UI_NOTIFY_TEXT_MAX 64

/* 事件区显示时长（ms）：超时自动淡出 */
#define UI_NOTIFY_SHOW_MS 10000

/**
 * @brief 发布一条全局事件（任意线程可调，LVGL 线程外安全）
 *
 * 同类型未过期事件覆盖旧文本（防抖，如多路厨房计时同时到点只留一条）；
 * 否则入队（4 槽环形，满丢最旧）。text 为 UTF-8 短文案（建议 <=4 个汉字，
 * 事件区可视宽有限）；app_id 为弹回目标应用（ui_app_id_t），<0 表示不弹回。
 * 只在状态翻转沿调用，禁止 RING 持续期间每拍 post。
 * @return 0 已入队/覆盖；-1 参数错或锁未就绪（防御路径）
 */
int ui_notify_post(ui_notify_type_t type, const char *text, int app_id);

/**
 * @brief 建事件区 UI（挂状态栏，LVGL 线程，ui_app_create 内调用一次）
 *
 * 事件区位于状态栏右侧存储徽标左侧：图标（montserrat_16，LV_SYMBOL_*）
 * + 短文本（lv_font_cjk_16），初始隐藏。对象层级与状态栏时钟同级，
 * 属全局基建（screen 级状态栏子对象），不触 M1"按需页弹层挂自身 page"
 * 的规矩（该规矩约束的是按需应用页）。
 */
void ui_notify_ui_create(lv_obj_t *status_bar);

/**
 * @brief 1s 心跳消费（LVGL 线程，__ui_1s_cb 调用）
 *
 * 代数号变化 → 锁内快照队列 → 取最新事件显示（图标/文本/语义色）；
 * RING/ALARM 类同时 ui_power_activity() 亮屏 + ui_app_launch(app_id)
 * 弹回（每条事件只执行一次，显示期不被拽回）。显示满 UI_NOTIFY_SHOW_MS
 * 后淡出隐藏。无新事件且未显示时为轻量 no-op。
 */
void ui_notify_tick(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_NOTIFY_H__ */
